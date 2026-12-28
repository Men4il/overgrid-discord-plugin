#include "ui/bubble_window.hpp"
#include "capture/source_enum.hpp"
#include "capture/uia_screenshare.hpp"
#include "core/utf8.hpp"
#include "discord/oauth_pkce.hpp"

#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace ogd {

static constexpr UINT_PTR kAnimTimerId         = 101;
static constexpr UINT_PTR kTopmostGuardTimerId = 102;
static constexpr UINT     kMsgStateChanged     = WM_APP + 42;
static constexpr UINT     kMsgOutsideClick     = WM_APP + 43;
static constexpr UINT     kMsgEnsureTopmost    = WM_APP + 44;

static BubbleWindow* g_active_bubble = nullptr;

static double monotonic_sec() {
    static const double inv_freq = [] {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? (1.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * inv_freq;
}

static float ease_out_quint(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv * inv * inv;
}

BubbleWindow::BubbleWindow(const OvergridHostApi* api, DiscordHub& hub)
    : api_(api), hub_(hub) {}

BubbleWindow::~BubbleWindow() {
    shutdown();
}

static HMODULE self_dll_module() {
    HMODULE hm = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&self_dll_module),
        &hm);
    return hm ? hm : GetModuleHandleW(nullptr);
}

static const wchar_t* kBubbleWndClass = L"OvergridDiscordBubbleWnd";

void BubbleWindow::init() {
    if (hwnd_ && IsWindow(hwnd_)) return;
    hwnd_ = nullptr;
    if (!cursor_arrow_) cursor_arrow_ = LoadCursorW(nullptr, IDC_ARROW);
    if (!cursor_hand_)  cursor_hand_  = LoadCursorW(nullptr, IDC_HAND);
    if (!cursor_ibeam_) cursor_ibeam_ = LoadCursorW(nullptr, IDC_IBEAM);
    HINSTANCE hinst = self_dll_module();
    UnregisterClassW(kBubbleWndClass, hinst);
    UnregisterClassW(kBubbleWndClass, GetModuleHandleW(nullptr));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wnd_proc_static;
    wc.hInstance = hinst;
    wc.hCursor = cursor_arrow_;
    wc.lpszClassName = kBubbleWndClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kBubbleWndClass, L"",
        WS_POPUP,
        0, 0, 10, 10,
        nullptr, nullptr, hinst, this);
}

void BubbleWindow::shutdown() {
    visible_ = false;
    closing_ = false;
    remove_outside_hook();
    stop_anim_timer();
    stop_topmost_guard();
    release_gpu_resources();
    if (hwnd_) {
        if (IsWindow(hwnd_)) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    UnregisterClassW(kBubbleWndClass, self_dll_module());
    if (g_active_bubble == this) g_active_bubble = nullptr;
}

LRESULT CALLBACK BubbleWindow::mouse_hook_proc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && g_active_bubble && g_active_bubble->hwnd_ && g_active_bubble->visible_ && !g_active_bubble->closing_) {
        auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
        if (wp == WM_MOUSEMOVE) {
            // Zero-syscall fast path: if cursor is over the bubble while our window is NOT receiving
            // WM_MOUSEMOVE (occluded by a transparent topmost DockBar/overlay window), lift immediately!
            if (!g_active_bubble->mouse_tracked_.load(std::memory_order_relaxed) &&
                PtInRect(&g_active_bubble->window_rect_px_, ms->pt)) {
                if (!g_active_bubble->topmost_msg_pending_.exchange(true, std::memory_order_acq_rel)) {
                    PostMessageW(g_active_bubble->hwnd_, kMsgEnsureTopmost, 1, 0);
                }
            }
        } else if (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN || wp == WM_MBUTTONDOWN || wp == WM_LBUTTONUP) {
            if (PtInRect(&g_active_bubble->window_rect_px_, ms->pt)) {
                // If user clicks our bubble while it's occluded by a transparent host window, restore topmost immediately
                if (!g_active_bubble->mouse_tracked_.load(std::memory_order_relaxed)) {
                    if (!g_active_bubble->topmost_msg_pending_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(g_active_bubble->hwnd_, kMsgEnsureTopmost, 1, 0);
                    }
                }
            } else {
                // Allow clicking the tile button itself (e.g. Mute/Deafen or toggle) without closing;
                // also re-assert topmost after the click lands on the host board window!
                if (PtInRect(&g_active_bubble->anchor_.tile_screen_px, ms->pt)) {
                    if (!g_active_bubble->topmost_msg_pending_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(g_active_bubble->hwnd_, kMsgEnsureTopmost, 0, 0);
                    }
                } else if (wp != WM_LBUTTONUP) {
                    PostMessageW(g_active_bubble->hwnd_, kMsgOutsideClick, 0, 0);
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK BubbleWindow::call_wnd_ret_proc(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && g_active_bubble && g_active_bubble->hwnd_ &&
        g_active_bubble->visible_ && !g_active_bubble->closing_ && !g_active_bubble->in_zorder_fix_) {
        auto* cwr = reinterpret_cast<const CWPRETSTRUCT*>(lp);
        if (cwr && cwr->hwnd && cwr->hwnd != g_active_bubble->hwnd_) {
            bool check = false;
            if (cwr->message == WM_WINDOWPOSCHANGED) {
                auto* pos = reinterpret_cast<const WINDOWPOS*>(cwr->lParam);
                if (pos && (!(pos->flags & SWP_NOZORDER) || (pos->flags & SWP_SHOWWINDOW))) {
                    check = true;
                }
            } else if (cwr->message == WM_SHOWWINDOW && cwr->wParam == TRUE) {
                check = true;
            }
            if (check && g_active_bubble->is_window_above_and_overlapping(cwr->hwnd)) {
                g_active_bubble->in_zorder_fix_ = true;
                g_active_bubble->ensure_topmost_now();
                g_active_bubble->in_zorder_fix_ = false;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void BubbleWindow::install_outside_hook() {
    g_active_bubble = this;
    if (!mouse_hook_) {
        mouse_hook_ = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc, self_dll_module(), 0);
    }
    if (!wnd_hook_) {
        wnd_hook_ = SetWindowsHookExW(WH_CALLWNDPROCRET, call_wnd_ret_proc, nullptr, GetCurrentThreadId());
    }
}

void BubbleWindow::remove_outside_hook() {
    if (wnd_hook_) {
        UnhookWindowsHookEx(wnd_hook_);
        wnd_hook_ = nullptr;
    }
    if (mouse_hook_) {
        UnhookWindowsHookEx(mouse_hook_);
        mouse_hook_ = nullptr;
    }
    if (g_active_bubble == this) g_active_bubble = nullptr;
}

void BubbleWindow::invalidate_anchor_tile() const {
    if (!api_) return;
    if (!anchor_.tile_id.empty() && api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->invalidate_tile) {
        api_->invalidate_tile(api_->host_handle, anchor_.tile_id.c_str());
    } else if (api_->request_redraw) {
        api_->request_redraw(api_->host_handle);
    }
}

bool BubbleWindow::is_window_above_and_overlapping(HWND other) const {
    if (!hwnd_ || !other || other == hwnd_ || !visible_ || closing_) return false;
    if (!IsWindowVisible(other)) return false;
    RECT wr{};
    if (!GetWindowRect(other, &wr)) return false;
    RECT inter{};
    if (!IntersectRect(&inter, &window_rect_px_, &wr)) return false;
    for (HWND w = GetWindow(hwnd_, GW_HWNDPREV); w != nullptr; w = GetWindow(w, GW_HWNDPREV)) {
        if (w == other) return true;
    }
    return false;
}

bool BubbleWindow::is_occluded_by_host() const {
    if (!hwnd_ || !visible_ || closing_) return false;
    DWORD self_pid = GetCurrentProcessId();
    RECT rc{};
    if (!GetWindowRect(hwnd_, &rc)) return false;

    for (HWND w = GetWindow(hwnd_, GW_HWNDPREV); w != nullptr; w = GetWindow(w, GW_HWNDPREV)) {
        if (!IsWindowVisible(w)) continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid != self_pid) continue;
        RECT wr{};
        if (!GetWindowRect(w, &wr)) continue;
        RECT inter{};
        if (IntersectRect(&inter, &rc, &wr)) {
            return true;
        }
    }
    return false;
}

void BubbleWindow::ensure_topmost_now() {
    if (!hwnd_ || !visible_ || closing_) return;
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void BubbleWindow::bring_to_front(bool defer) {
    if (!hwnd_ || !visible_ || closing_) return;
    ensure_topmost_now();
    if (defer && !topmost_msg_pending_.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(hwnd_, kMsgEnsureTopmost, 0, 0);
    }
}

void BubbleWindow::start_topmost_guard(DWORD duration_ms) {
    if (!hwnd_ || !visible_ || closing_) return;
    double target = monotonic_sec() + static_cast<double>(duration_ms) * 0.001;
    if (target > guard_until_sec_) guard_until_sec_ = target;
    if (is_occluded_by_host()) {
        ensure_topmost_now();
    }
    if (!guard_timer_running_) {
        SetTimer(hwnd_, kTopmostGuardTimerId, 8, nullptr);
        guard_timer_running_ = true;
    }
}

void BubbleWindow::stop_topmost_guard() {
    if (hwnd_ && guard_timer_running_) {
        KillTimer(hwnd_, kTopmostGuardTimerId);
        guard_timer_running_ = false;
    }
    guard_until_sec_ = 0.0;
}

bool BubbleWindow::ensure_gpu_resources() {
    if (d2d_ctx_ && dcomp_device_ && dwrite_) return true;

    // 1. Try Overgrid v4 shared GPU context first (zero extra D3D11/DComp device memory!)
    if (api_ && api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->get_shared_gpu_context) {
        OvergridGpuContextV4 gctx{};
        gctx.struct_size = sizeof(gctx);
        if (api_->get_shared_gpu_context(api_->host_handle, &gctx)) {
            if (gctx.d3d11_device) {
                auto* raw = static_cast<ID3D11Device*>(gctx.d3d11_device);
                raw->QueryInterface(IID_PPV_ARGS(&d3d_device_));
                raw->QueryInterface(IID_PPV_ARGS(&dxgi_device_));
                own_d3d_ = false;
            }
            if (gctx.dcomp_device) {
                static_cast<IUnknown*>(gctx.dcomp_device)->QueryInterface(IID_PPV_ARGS(&dcomp_device_));
            }
            if (gctx.dwrite_factory) {
                static_cast<IUnknown*>(gctx.dwrite_factory)->QueryInterface(IID_PPV_ARGS(&dwrite_));
            }
        }
    }

    // 2. Fallback standalone D3D11 / DComp / DWrite if host didn't expose them
    if (!d3d_device_) {
        D3D_FEATURE_LEVEL fl{};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                     nullptr, 0, D3D11_SDK_VERSION, &d3d_device_, &fl, nullptr))) {
            return false;
        }
        d3d_device_.As(&dxgi_device_);
        own_d3d_ = true;
    }
    if (!dxgi_device_) return false;

    if (!d2d_factory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                     reinterpret_cast<void**>(d2d_factory_.GetAddressOf())))) {
            return false;
        }
    }
    if (!star_geo_ && d2d_factory_) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(d2d_factory_->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                constexpr float inner_r = 0.44f;
                constexpr float pi = 3.14159265f;
                for (int i = 0; i < 10; ++i) {
                    float r = (i % 2 == 0) ? 1.0f : inner_r;
                    float a = -pi * 0.5f + i * (pi / 5.0f);
                    D2D1_POINT_2F pt = D2D1::Point2F(std::cos(a) * r, std::sin(a) * r);
                    if (i == 0) sink->BeginFigure(pt, D2D1_FIGURE_BEGIN_FILLED);
                    else sink->AddLine(pt);
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (SUCCEEDED(sink->Close())) {
                    star_geo_ = std::move(geo);
                }
            }
        }
    }
    if (!d2d_device_) {
        if (FAILED(d2d_factory_->CreateDevice(dxgi_device_.Get(), &d2d_device_))) return false;
    }
    if (!d2d_ctx_) {
        if (FAILED(d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_ctx_))) return false;
        d2d_ctx_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &brush_);
    }
    if (!dcomp_device_) {
        if (FAILED(DCompositionCreateDevice(dxgi_device_.Get(), IID_PPV_ARGS(&dcomp_device_)))) return false;
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) {
            return false;
        }
    }
    if (!dcomp_target_ && hwnd_) {
        if (FAILED(dcomp_device_->CreateTargetForHwnd(hwnd_, TRUE, &dcomp_target_))) return false;
        if (FAILED(dcomp_device_->CreateVisual(&dcomp_visual_))) return false;
        dcomp_target_->SetRoot(dcomp_visual_.Get());
    }
    return true;
}

void BubbleWindow::release_gpu_resources() {
    bmp_cache_.clear();
    tf_cache_.clear();
    star_geo_.Reset();
    target_bmp_.Reset();
    swapchain_.Reset();
    brush_.Reset();
    d2d_ctx_.Reset();
    d2d_device_.Reset();
    dcomp_visual_.Reset();
    dcomp_target_.Reset();
    dcomp_device_.Reset();
    dxgi_device_.Reset();
    d3d_device_.Reset();
    dwrite_.Reset();
    px_w_ = 0;
    px_h_ = 0;
}

bool BubbleWindow::resize_swapchain(int px_w, int px_h) {
    if (px_w < 2) px_w = 2;
    if (px_h < 2) px_h = 2;
    if (!ensure_gpu_resources()) return false;

    if (swapchain_ && px_w_ == px_w && px_h_ == px_h && target_bmp_) {
        return true;
    }

    target_bmp_.Reset();
    d2d_ctx_->SetTarget(nullptr);

    if (!swapchain_) {
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory2;
        if (FAILED(dxgi_device_->GetAdapter(&adapter))) return false;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2)))) return false;

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = static_cast<UINT>(px_w);
        sd.Height = static_cast<UINT>(px_h);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(factory2->CreateSwapChainForComposition(dxgi_device_.Get(), &sd, nullptr, &swapchain_))) {
            return false;
        }
        dcomp_visual_->SetContent(swapchain_.Get());
    } else {
        if (FAILED(swapchain_->ResizeBuffers(2, static_cast<UINT>(px_w), static_cast<UINT>(px_h),
                                             DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
            release_gpu_resources();
            return false;
        }
    }

    ComPtr<IDXGISurface> surf;
    if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&surf)))) return false;

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f * anchor_.dpi_scale,
        96.0f * anchor_.dpi_scale);

    if (FAILED(d2d_ctx_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &target_bmp_))) return false;
    d2d_ctx_->SetTarget(target_bmp_.Get());
    d2d_ctx_->SetDpi(96.0f * anchor_.dpi_scale, 96.0f * anchor_.dpi_scale);
    px_w_ = px_w;
    px_h_ = px_h;
    return true;
}

void BubbleWindow::compute_bubble_size(float& out_w_dip, float& out_h_dip) const {
    auto snap = hub_.snapshot();
    switch (kind_) {
        case BubbleKind::Members: {
            out_w_dip = 304.0f;
            float rows = static_cast<float>(std::clamp<size_t>(snap->members.size(), 1, 6));
            out_h_dip = std::clamp(52.0f + rows * 52.0f + 12.0f, 118.0f, 380.0f);
            break;
        }
        case BubbleKind::Channels: {
            out_w_dip = 404.0f;
            out_h_dip = 356.0f;
            break;
        }
        case BubbleKind::ScreenShare: {
            out_w_dip = 336.0f;
            float base_h = 358.0f;
            if (snap->streaming) base_h += 42.0f;
            if (ss_show_keybind_setup_ && !snap->bridge_connected) base_h += 82.0f;
            out_h_dip = base_h;
            break;
        }
        case BubbleKind::Volume: {
            out_w_dip = 286.0f;
            out_h_dip = (snap->rpc_connected || snap->bridge_connected) ? 210.0f : 114.0f;
            break;
        }
        case BubbleKind::Ping: {
            out_w_dip = 286.0f;
            out_h_dip = 218.0f;
            break;
        }
        case BubbleKind::Auth: {
            out_w_dip = 376.0f;
            float base_h = 288.0f;
            if (snap->oauth_logged_in || snap->bridge_connected) base_h += 42.0f;
            if (!auth_validation_err_.empty()) base_h += 20.0f;
            out_h_dip = base_h;
            break;
        }
        default:
            out_w_dip = 260.0f;
            out_h_dip = 160.0f;
            break;
    }
}

void BubbleWindow::position_window(float w_dip, float h_dip) {
    width_dip_ = w_dip;
    height_dip_ = h_dip;
    float s = std::max(0.75f, anchor_.dpi_scale);
    int w_px = static_cast<int>(std::round(w_dip * s));
    int h_px = static_cast<int>(std::round(h_dip * s));
    int gap_px = static_cast<int>(std::round(8.0f * s));

    POINT center{
        (anchor_.tile_screen_px.left + anchor_.tile_screen_px.right) / 2,
        (anchor_.tile_screen_px.top + anchor_.tile_screen_px.bottom) / 2
    };
    HMONITOR hmon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (GetMonitorInfoW(hmon, &mi)) work = mi.rcWork;

    int x = 0;
    int y = 0;
    if (anchor_.center_on_screen) {
        open_above_ = false;
        x = work.left + (work.right - work.left - w_px) / 2;
        y = work.top + (work.bottom - work.top - h_px) / 2;
    } else {
        x = center.x - w_px / 2;
        int y_below = anchor_.tile_screen_px.bottom + gap_px;
        int y_above = anchor_.tile_screen_px.top - gap_px - h_px;

        y = y_below;
        open_above_ = false;
        if (y_below + h_px > work.bottom - gap_px && y_above >= work.top + gap_px) {
            y = y_above;
            open_above_ = true;
        }
    }

    x = std::clamp(x, static_cast<int>(work.left) + gap_px, static_cast<int>(work.right) - w_px - gap_px);
    y = std::clamp(y, static_cast<int>(work.top) + gap_px, static_cast<int>(work.bottom) - h_px - gap_px);

    window_rect_px_ = { x, y, x + w_px, y + h_px };
    UINT swp_flags = SWP_SHOWWINDOW | (kind_ == BubbleKind::Auth ? 0u : SWP_NOACTIVATE);
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w_px, h_px, swp_flags);
    resize_swapchain(w_px, h_px);
}

void BubbleWindow::refresh_capture_sources() {
    capture_sources_ = SourceEnumerator::enumerate_all();
    ++capture_gen_;
    ss_settings_ = hub_.config().get().stream_defaults;
    hub_.request_bridge_sources();
}

void BubbleWindow::rebuild_merged_sources(const DiscordSnapshot& snap) {
    if (merged_snap_rev_ == snap.revision &&
        merged_capture_gen_ == capture_gen_ &&
        merged_for_apps_ == ss_show_apps_) {
        return;
    }
    merged_snap_rev_ = snap.revision;
    merged_capture_gen_ = capture_gen_;
    merged_for_apps_ = ss_show_apps_;

    merged_sources_.clear();
    merged_sources_.reserve(capture_sources_.size() + snap.bridge_sources.size());

    std::vector<const CaptureSource*> bridge_mons;
    std::vector<const CaptureSource*> bridge_wins;
    for (const auto& bs : snap.bridge_sources) {
        if (bs.is_monitor) bridge_mons.push_back(&bs);
        else bridge_wins.push_back(&bs);
    }
    std::vector<bool> bridge_win_used(bridge_wins.size(), false);
    size_t mon_bridge_idx = 0;

    for (const auto& src : capture_sources_) {
        if (src.is_monitor == ss_show_apps_) continue;
        CaptureSource item = src;
        if (snap.bridge_connected && !snap.bridge_sources.empty()) {
            if (item.is_monitor) {
                if (mon_bridge_idx < bridge_mons.size()) {
                    item.id = bridge_mons[mon_bridge_idx]->id;
                }
                ++mon_bridge_idx;
            } else {
                std::string hwnd_prefix = item.hwnd ? ("window:" + std::to_string(item.hwnd) + ":") : "";
                std::string low_title = to_lower_ascii(item.title);
                for (size_t bi = 0; bi < bridge_wins.size(); ++bi) {
                    const auto* bs = bridge_wins[bi];
                    bool match = (bs->id == item.id) ||
                                 (!hwnd_prefix.empty() && bs->id.starts_with(hwnd_prefix)) ||
                                 (!low_title.empty() && to_lower_ascii(bs->title).find(low_title.substr(0, std::min<size_t>(18, low_title.size()))) != std::string::npos);
                    if (match) {
                        item.id = bs->id;
                        bridge_win_used[bi] = true;
                        break;
                    }
                }
            }
        }
        merged_sources_.push_back(std::move(item));
    }

    if (snap.bridge_connected && ss_show_apps_) {
        for (size_t bi = 0; bi < bridge_wins.size(); ++bi) {
            if (!bridge_win_used[bi]) {
                merged_sources_.push_back(*bridge_wins[bi]);
            }
        }
    }
}

void BubbleWindow::set_activatable(bool activatable) {
    if (!hwnd_) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    LONG_PTR next = activatable ? (ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE))
                                : (ex | static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
    if (next != ex) {
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, next);
    }
}

void BubbleWindow::init_auth_form() {
    auto cfg = hub_.config().get();
    auth_client_id_ = cfg.rpc_client_id;
    auth_caret_ = auth_client_id_.size();
    auth_input_focused_ = true;
    auth_select_all_ = false;
    auth_rpc_scopes_ = cfg.request_rpc_scopes;
    auth_copied_until_sec_ = 0.0;
    auth_caret_blink_t0_ = monotonic_sec();
    auth_validation_err_.clear();
    auth_text_scroll_x_ = 0.0f;
}

void BubbleWindow::open_auth(const BubbleAnchor& anchor, const UiPalette& palette) {
    init();
    if (!hwnd_) return;

    kind_ = BubbleKind::Auth;
    anchor_ = anchor;
    pal_ = palette;
    has_palette_ = true;
    scroll_y_ = 0.0f;
    guild_scroll_y_ = 0.0f;
    drag_kind_ = DragKind::None;
    mouse_tracked_.store(false, std::memory_order_relaxed);
    last_hover_ = {};
    last_rendered_peak_ = -1.0f;
    closing_ = false;
    init_auth_form();
    set_activatable(true);

    float w_dip = 376.0f, h_dip = 290.0f;
    compute_bubble_size(w_dip, h_dip);
    position_window(w_dip, h_dip);

    if (!visible_) {
        anim_t_ = 0.0f;
    }
    visible_ = true;
    last_tick_sec_ = monotonic_sec();
    install_outside_hook();
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    render();
    start_anim_timer();
}

void BubbleWindow::open_auth_centered() {
    BubbleAnchor a{};
    a.center_on_screen = true;
    a.dpi_scale = 1.0f;
    if (api_ && api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->get_host_env) {
        OvergridHostEnvV4 env{};
        env.struct_size = sizeof(env);
        if (api_->get_host_env(api_->host_handle, &env)) {
            if (env.dpi_scale > 0.2f) a.dpi_scale = env.dpi_scale;
            if (env.monitor_width > 0 && env.monitor_height > 0) {
                int cx = env.monitor_left + env.monitor_width / 2;
                int cy = env.monitor_top + env.monitor_height / 2;
                a.tile_screen_px = { cx, cy, cx, cy };
            }
        }
    }
    if (a.tile_screen_px.left == 0 && a.tile_screen_px.right == 0) {
        POINT cur{};
        GetCursorPos(&cur);
        a.tile_screen_px = { cur.x, cur.y, cur.x, cur.y };
    }
    open_auth(a, has_palette_ ? pal_ : UiPalette{});
}

void BubbleWindow::toggle(BubbleKind kind, const BubbleAnchor& anchor, const UiPalette& palette) {
    init();
    if (!hwnd_) return;

    if (visible_ && !closing_ && kind_ == kind) {
        hide(false);
        return;
    }

    if (kind == BubbleKind::Auth) {
        open_auth(anchor, palette);
        return;
    }

    kind_ = kind;
    anchor_ = anchor;
    pal_ = palette;
    has_palette_ = true;
    scroll_y_ = 0.0f;
    guild_scroll_y_ = 0.0f;
    drag_kind_ = DragKind::None;
    mouse_tracked_.store(false, std::memory_order_relaxed);
    last_hover_ = {};
    last_rendered_peak_ = -1.0f;
    closing_ = false;
    auth_input_focused_ = false;
    auth_select_all_ = false;
    set_activatable(false);

    if (kind == BubbleKind::ScreenShare) {
        refresh_capture_sources();
    } else if (kind == BubbleKind::Channels) {
        auto s = hub_.snapshot();
        if (!s->selected_guild_id.empty()) {
            hub_.request_guild_channels(s->selected_guild_id);
        }
    }

    float w_dip = 300.0f, h_dip = 260.0f;
    compute_bubble_size(w_dip, h_dip);
    position_window(w_dip, h_dip);

    if (!visible_) {
        anim_t_ = 0.0f;
    }
    visible_ = true;
    last_tick_sec_ = monotonic_sec();
    install_outside_hook();
    render();
    start_anim_timer();
}

void BubbleWindow::hide(bool immediate) {
    if (!visible_ || !hwnd_) return;
    drag_kind_ = DragKind::None;
    auth_input_focused_ = false;
    auth_select_all_ = false;
    set_activatable(false);
    mouse_tracked_.store(false, std::memory_order_relaxed);
    hover_x_ = -10000.0f;
    hover_y_ = -10000.0f;
    last_hover_ = {};
    stop_topmost_guard();
    remove_outside_hook();
    if (immediate) {
        closing_ = false;
        visible_ = false;
        kind_ = BubbleKind::None;
        stop_anim_timer();
        ShowWindow(hwnd_, SW_HIDE);
        invalidate_anchor_tile();
        return;
    }
    closing_ = true;
    last_tick_sec_ = monotonic_sec();
    start_anim_timer();
    invalidate_anchor_tile();
}

void BubbleWindow::notify_state_changed() {
    if (hwnd_ && visible_) {
        if (!state_msg_pending_.exchange(true, std::memory_order_acq_rel)) {
            PostMessageW(hwnd_, kMsgStateChanged, 0, 0);
        }
    }
}

void BubbleWindow::on_gpu_device_lost() {
    release_gpu_resources();
}

void BubbleWindow::on_gpu_device_restored() {
    if (visible_ && hwnd_) {
        render();
    }
}

void BubbleWindow::set_timer_interval(UINT ms) {
    if (!hwnd_) return;
    if (timer_interval_ms_ == ms) return;
    SetTimer(hwnd_, kAnimTimerId, ms, nullptr);
    timer_interval_ms_ = ms;
}

void BubbleWindow::start_anim_timer() {
    set_timer_interval(8); // ~125Hz only while open/close animation is running
}

void BubbleWindow::stop_anim_timer() {
    if (hwnd_ && timer_interval_ms_ != 0) {
        KillTimer(hwnd_, kAnimTimerId);
        timer_interval_ms_ = 0;
    }
}

void BubbleWindow::on_timer() {
    double now = monotonic_sec();
    float dt = static_cast<float>(std::clamp(now - last_tick_sec_, 0.001, 0.05));
    last_tick_sec_ = now;

    bool animating = false;
    if (closing_) {
        anim_t_ -= dt * 7.5f;
        if (anim_t_ <= 0.0f) {
            anim_t_ = 0.0f;
            visible_ = false;
            closing_ = false;
            kind_ = BubbleKind::None;
            stop_anim_timer();
            ShowWindow(hwnd_, SW_HIDE);
            invalidate_anchor_tile();
            return;
        }
        animating = true;
    } else if (anim_t_ < 1.0f) {
        anim_t_ = std::min(1.0f, anim_t_ + dt * 6.5f);
        animating = (anim_t_ < 1.0f);
    }

    if (animating) {
        set_timer_interval(8);
        render();
        return;
    }

    // Live audio peak meter when Volume bubble is open (30Hz polling; skip GPU render when peak is unchanged!)
    if (visible_ && !closing_ && kind_ == BubbleKind::Volume) {
        set_timer_interval(33);
        float pk = hub_.wasapi().query_peak_now();
        if (std::fabs(pk - last_rendered_peak_) > 0.008f || (last_rendered_peak_ > 0.005f && pk <= 0.005f)) {
            render();
        }
        return;
    }

    // Light 2Hz caret blink / copy-confirmation timeout when Auth card is open
    if (visible_ && !closing_ && kind_ == BubbleKind::Auth) {
        bool need_timer = false;
        if (auth_copied_until_sec_ > 0.0) {
            if (now >= auth_copied_until_sec_) {
                auth_copied_until_sec_ = 0.0;
                render();
            } else {
                need_timer = true;
            }
        }
        if (auth_input_focused_) {
            set_timer_interval(500);
            render();
            return;
        }
        if (need_timer) {
            set_timer_interval(250);
            return;
        }
    }

    // Final frame at anim_t_ == 1.0f, then stop timer -> 0.0% CPU at idle!
    render();
    stop_anim_timer();
}

BubbleWindow::CachedD2DBitmap* BubbleWindow::get_or_upload_bitmap(ID2D1DeviceContext* dc, uint64_t key, const uint8_t* bgra, int bw, int bh) {
    if (!dc || !key || !bgra || bw <= 0 || bh <= 0) return nullptr;
    auto it = bmp_cache_.find(key);
    if (it != bmp_cache_.end()) return &it->second;

    if (bmp_cache_.size() > 96) bmp_cache_.clear();
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    CachedD2DBitmap entry;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(bw), static_cast<UINT32>(bh)),
                                bgra, static_cast<UINT32>(bw * 4), &props, &entry.bmp))) {
        return nullptr;
    }
    D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    dc->CreateBitmapBrush(entry.bmp.Get(), &bbp, nullptr, &entry.brush);
    auto [ins_it, _] = bmp_cache_.emplace(key, std::move(entry));
    return &ins_it->second;
}

void BubbleWindow::draw_text(ID2D1DeviceContext* dc, const std::string& utf8, const D2D1_RECT_F& rc,
                             float size, bool bold, bool mono, uint32_t argb,
                             DWRITE_TEXT_ALIGNMENT align_h, DWRITE_PARAGRAPH_ALIGNMENT align_v) {
    if (!dc || !dwrite_ || utf8.empty()) return;
    uint32_t fkey = (static_cast<uint32_t>(size * 10.0f) << 4) | (bold ? 1u : 0u) | (mono ? 2u : 0u);
    ComPtr<IDWriteTextFormat> tf;
    auto it = tf_cache_.find(fkey);
    if (it != tf_cache_.end()) {
        tf = it->second;
    } else {
        dwrite_->CreateTextFormat(
            mono ? L"Cascadia Mono" : L"Segoe UI",
            nullptr,
            bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            size,
            L"",
            &tf);
        if (tf) {
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            ComPtr<IDWriteInlineObject> ellipsis;
            dwrite_->CreateEllipsisTrimmingSign(tf.Get(), &ellipsis);
            tf->SetTrimming(&trim, ellipsis.Get());
            tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            tf_cache_[fkey] = tf;
        }
    }
    if (!tf) return;
    tf->SetTextAlignment(align_h);
    tf->SetParagraphAlignment(align_v);

    std::wstring ws = utf8_to_wide(utf8);
    brush_->SetColor(argb_to_d2d(argb));
    dc->DrawTextW(ws.c_str(), static_cast<UINT32>(ws.size()), tf.Get(), rc, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void BubbleWindow::draw_slider(ID2D1DeviceContext* dc, float x, float y, float w, float h,
                               float norm_0_1, uint32_t fill_col, float peak_0_1) {
    norm_0_1 = std::clamp(norm_0_1, 0.0f, 1.0f);
    float track_h = 5.0f;
    float ty = y + (h - track_h) * 0.5f;

    brush_->SetColor(argb_to_d2d(0xFF2D313D));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, ty, x + w, ty + track_h), 2.5f, 2.5f), brush_.Get());

    if (peak_0_1 > 0.01f) {
        float pw = w * std::clamp(peak_0_1, 0.0f, 1.0f);
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.green, 0x55)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, ty, x + pw, ty + track_h), 2.5f, 2.5f), brush_.Get());
    }

    float fw = std::max(4.0f, w * norm_0_1);
    brush_->SetColor(argb_to_d2d(fill_col));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, ty, x + fw, ty + track_h), 2.5f, 2.5f), brush_.Get());

    float kx = x + w * norm_0_1;
    float ky = y + h * 0.5f;
    brush_->SetColor(argb_to_d2d(0xFFFFFFFF));
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky), 6.0f, 6.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(fill_col));
    dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky), 6.0f, 6.0f), brush_.Get(), 1.5f);
}

BubbleWindow::HoverHit BubbleWindow::hit_test_hover(float x, float y) const {
    HoverHit h{};
    for (int i = 0; i < static_cast<int>(sliders_.size()); ++i) {
        if (sliders_[static_cast<size_t>(i)].track.contains(x, y)) {
            h.slider_idx = i;
            break;
        }
    }
    for (int i = 0; i < static_cast<int>(actions_.size()); ++i) {
        if (actions_[static_cast<size_t>(i)].rect.contains(x, y)) {
            h.action_idx = i;
            break;
        }
    }
    for (int i = 0; i < static_cast<int>(hover_rects_.size()); ++i) {
        if (hover_rects_[static_cast<size_t>(i)].contains(x, y)) {
            h.extra_idx = i;
            break;
        }
    }
    return h;
}

void BubbleWindow::render() {
    if (!hwnd_ || !visible_) return;
    if (!ensure_gpu_resources()) return;
    float s = std::max(0.75f, anchor_.dpi_scale);
    if (!resize_swapchain(static_cast<int>(std::round(width_dip_ * s)),
                          static_cast<int>(std::round(height_dip_ * s)))) {
        return;
    }

    actions_.clear();
    sliders_.clear();
    hover_rects_.clear();
    auth_input_rect_ = {};

    auto snap = hub_.snapshot();
    ID2D1DeviceContext* dc = d2d_ctx_.Get();
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));

    float ease = ease_out_quint(anim_t_);
    float scale = 0.94f + 0.06f * ease;
    float slide = (1.0f - ease) * (open_above_ ? 8.0f : -8.0f);
    D2D1::Matrix3x2F mat =
        D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(width_dip_ * 0.5f, open_above_ ? height_dip_ : 0.0f)) *
        D2D1::Matrix3x2F::Translation(0.0f, slide);
    dc->SetTransform(mat);

    // Outer glass bubble card
    const float pad = 1.0f;
    const float rad = 14.0f;
    D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
        D2D1::RectF(pad, pad, width_dip_ - pad, height_dip_ - pad), rad, rad);

    uint8_t bg_alpha = static_cast<uint8_t>(std::round(238.0f * ease));
    brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_surface, bg_alpha)));
    dc->FillRoundedRectangle(bg_rr, brush_.Get());

    // Subtle crisp glass border
    uint8_t brd_alpha = static_cast<uint8_t>(std::round(64.0f * ease));
    brush_->SetColor(argb_to_d2d(with_alpha(0x00FFFFFF, brd_alpha)));
    dc->DrawRoundedRectangle(bg_rr, brush_.Get(), 1.0f);

    if (ease > 0.15f) {
        switch (kind_) {
            case BubbleKind::Members:     render_members(dc, *snap, width_dip_, height_dip_); break;
            case BubbleKind::Channels:    render_channels(dc, *snap, width_dip_, height_dip_, mat); break;
            case BubbleKind::ScreenShare: render_screenshare(dc, *snap, width_dip_, height_dip_); break;
            case BubbleKind::Volume:      render_volume(dc, *snap, width_dip_, height_dip_); break;
            case BubbleKind::Ping:        render_ping(dc, *snap, width_dip_, height_dip_); break;
            case BubbleKind::Auth:        render_auth(dc, *snap, width_dip_, height_dip_); break;
            default: break;
        }
    }

    last_hover_ = hit_test_hover(hover_x_, hover_y_);

    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    HRESULT hr = dc->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        release_gpu_resources();
        return;
    }

    swapchain_->Present(0, 0);
    dcomp_device_->Commit();
}

void BubbleWindow::render_members(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    // Header
    std::string hdr = snap.in_voice
        ? ("Участники · " + std::to_string(snap.members.size()))
        : "Участники канала";
    draw_text(dc, hdr, D2D1::RectF(14, 10, w - 50, 32), 13.0f, true, false, pal_.text_primary);

    if (snap.in_voice) {
        draw_text(dc, snap.channel_name, D2D1::RectF(14, 28, w - 14, 44), 10.5f, false, false, pal_.text_secondary);
    }

    float list_top = 48.0f;
    float list_h = h - list_top - 10.0f;
    dc->PushAxisAlignedClip(D2D1::RectF(8, list_top, w - 8, h - 8), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (snap.members.empty()) {
        std::string empty_msg = snap.in_voice ? "Нет данных об участниках" : "Подключитесь к голосовому каналу";
        draw_text(dc, empty_msg, D2D1::RectF(14, list_top + 12, w - 14, list_top + 48), 12.0f, false, false,
                  pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else {
        float row_h = 50.0f;
        float content_h = static_cast<float>(snap.members.size()) * row_h;
        max_scroll_y_ = std::max(0.0f, content_h - list_h);
        scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

        float y = list_top - scroll_y_;
        for (const auto& m : snap.members) {
            if (y + row_h < list_top - 4 || y > h) {
                y += row_h;
                continue;
            }
            HitRect row_rc{ 10, y + 2, w - 20, row_h - 4 };
            hover_rects_.push_back(row_rc);
            bool hov = row_rc.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(hov ? pal_.bg_hover : pal_.bg_elevated));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(row_rc.x, row_rc.y, row_rc.x + row_rc.w, row_rc.y + row_rc.h), 9, 9), brush_.Get());

            // Avatar circle (hardware-antialiased ID2D1BitmapBrush — avoids expensive PushLayer per avatar!)
            float av_cx = row_rc.x + 22.0f;
            float av_cy = row_rc.y + row_rc.h * 0.5f;
            float av_r = 14.0f;

            auto av_bmp = hub_.avatars().get_or_fetch(m.avatar_url);
            if (av_bmp) {
                if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, av_bmp->cache_key, av_bmp->bgra.data(), av_bmp->width, av_bmp->height)) {
                    if (cached->brush) {
                        float sx = (av_r * 2.0f) / static_cast<float>(av_bmp->width);
                        float sy = (av_r * 2.0f) / static_cast<float>(av_bmp->height);
                        cached->brush->SetTransform(
                            D2D1::Matrix3x2F::Scale(sx, sy) *
                            D2D1::Matrix3x2F::Translation(av_cx - av_r, av_cy - av_r));
                        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r, av_r), cached->brush.Get());
                    } else if (cached->bmp) {
                        dc->DrawBitmap(cached->bmp.Get(), D2D1::RectF(av_cx - av_r, av_cy - av_r, av_cx + av_r, av_cy + av_r));
                    }
                }
            } else {
                brush_->SetColor(argb_to_d2d(pal_.accent));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r, av_r), brush_.Get());
                std::string init = utf8_first_char(m.display_name);
                draw_text(dc, init, D2D1::RectF(av_cx - av_r, av_cy - av_r, av_cx + av_r, av_cy + av_r),
                          12.0f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            // Speaking ring
            if (m.speaking) {
                brush_->SetColor(argb_to_d2d(pal_.green));
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r + 2.0f, av_r + 2.0f), brush_.Get(), 2.2f);
            }

            // Name & status tags
            float text_x = row_rc.x + 44.0f;
            std::string name_line = m.display_name + (m.is_self ? " (Вы)" : "");
            draw_text(dc, name_line, D2D1::RectF(text_x, row_rc.y + 4, row_rc.x + row_rc.w - 48, row_rc.y + 21),
                      12.0f, true, false, m.local_mute ? pal_.text_muted : pal_.text_primary);

            std::string badges;
            if (m.streaming) badges += "LIVE ";
            if (m.self_deaf || m.server_deaf) badges += "DEAF ";
            else if (m.self_mute || m.server_mute) badges += "MUTE ";
            if (!badges.empty()) {
                draw_text(dc, badges, D2D1::RectF(row_rc.x + row_rc.w - 58, row_rc.y + 5, row_rc.x + row_rc.w - 8, row_rc.y + 19),
                          9.5f, true, true, m.streaming ? pal_.accent : pal_.red, DWRITE_TEXT_ALIGNMENT_TRAILING);
            }

            // Per-user local mute toggle + volume slider (for other users)
            if (!m.is_self) {
                float disp_vol = (drag_kind_ == DragKind::MemberVol && drag_user_id_ == m.user_id)
                                 ? drag_value_ : m.local_volume;
                HitRect mute_btn{ text_x, row_rc.y + 24, 34, 16 };
                bool mhov = mute_btn.contains(hover_x_, hover_y_);
                brush_->SetColor(argb_to_d2d(m.local_mute ? pal_.red_soft : (mhov ? 0x30FFFFFF : 0x18FFFFFF)));
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(mute_btn.x, mute_btn.y, mute_btn.x + mute_btn.w, mute_btn.y + mute_btn.h), 4, 4), brush_.Get());
                draw_text(dc, m.local_mute ? "OFF" : (std::to_string(static_cast<int>(std::round(disp_vol))) + "%"),
                          D2D1::RectF(mute_btn.x, mute_btn.y, mute_btn.x + mute_btn.w, mute_btn.y + mute_btn.h),
                          9.0f, true, true, m.local_mute ? pal_.red : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);

                std::string uid = m.user_id;
                float cur_vol = disp_vol;
                bool cur_lm = m.local_mute;
                actions_.push_back({ mute_btn, [this, uid, cur_vol, cur_lm] {
                    hub_.set_member_volume(uid, cur_vol, !cur_lm);
                }});

                HitRect trk{ text_x + 42, row_rc.y + 24, row_rc.w - 94, 16 };
                draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_vol / 200.0f,
                            m.local_mute ? pal_.text_muted : pal_.accent);
                sliders_.push_back({ DragKind::MemberVol, uid, trk, 0.0f, 200.0f });
            } else {
                draw_text(dc, m.self_deaf ? "Звук отключён" : (m.self_mute ? "Микрофон выкл." : "В голосе"),
                          D2D1::RectF(text_x, row_rc.y + 24, row_rc.x + row_rc.w - 10, row_rc.y + 40),
                          10.5f, false, false, pal_.text_secondary);
            }

            y += row_h;
        }
    }

    dc->PopAxisAlignedClip();
}

void BubbleWindow::render_channels(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h, const D2D1::Matrix3x2F& base_mat) {
    draw_text(dc, "Голосовые каналы", D2D1::RectF(14, 10, w - 110, 32), 13.0f, true, false, pal_.text_primary);

    // Quick Disconnect button in header if in voice
    if (snap.in_voice) {
        HitRect disc{ w - 104, 10, 92, 24 };
        bool hov = disc.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(hov ? pal_.red : pal_.red_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(disc.x, disc.y, disc.x + disc.w, disc.y + disc.h), 7, 7), brush_.Get());
        draw_text(dc, "Отключиться", D2D1::RectF(disc.x, disc.y, disc.x + disc.w, disc.y + disc.h),
                  10.5f, true, false, hov ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ disc, [this] {
            hub_.disconnect_voice();
            hide(false);
        }});
    }

    if (!snap.rpc_connected && !snap.bridge_connected) {
        std::string msg = snap.oauth_logged_in
            ? (!snap.error_text.empty() ? ("Discord IPC: " + snap.error_text)
                                        : "Нет подключения к локальному Discord.\nУбедитесь, что Discord запущен и выданы права RPC.")
            : "Войдите в аккаунт Discord,\nчтобы управлять голосовыми каналами.";
        draw_text(dc, msg,
                  D2D1::RectF(16, 66, w - 16, 146), 11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        HitRect setup_btn{ 64, 160, w - 128, 32 };
        bool hov = setup_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(hov ? pal_.accent : pal_.accent_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(setup_btn.x, setup_btn.y, setup_btn.x + setup_btn.w, setup_btn.y + setup_btn.h), 8, 8), brush_.Get());
        draw_text(dc, snap.oauth_logged_in ? "Авторизация Discord..." : "Войти через Discord...",
                  D2D1::RectF(setup_btn.x, setup_btn.y, setup_btn.x + setup_btn.w, setup_btn.y + setup_btn.h),
                  12.0f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ setup_btn, [this] {
            open_auth(anchor_, pal_);
        }});
        return;
    }

    // Two-column Discord layout: Left = ALL servers (favorites pinned top, scrollable), Right = voice channels (server order + live user count)
    const float top = 42.0f;
    const float body_h = h - top - 10.0f;
    const float left_x = 10.0f;
    const float left_w = 162.0f;
    const float right_x = left_x + left_w + 8.0f;
    const float right_w = w - right_x - 10.0f;

    // Subtle divider between server list and channels
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawLine(D2D1::Point2F(right_x - 4.0f, top + 2.0f), D2D1::Point2F(right_x - 4.0f, h - 12.0f), brush_.Get(), 1.0f);

    const GuildInfo* active_guild = nullptr;
    for (const auto& g : snap.guilds) {
        if (g.id == snap.selected_guild_id) { active_guild = &g; break; }
    }
    if (!active_guild && !snap.guilds.empty()) active_guild = &snap.guilds.front();

    // Helper: crisp cached 5-point vector star for Favorite toggle (0 per-frame geometry allocations!)
    auto draw_star = [&](float cx, float cy, float outer_r, bool filled, uint32_t col) {
        if (!star_geo_) return;
        D2D1::Matrix3x2F smat =
            D2D1::Matrix3x2F::Scale(outer_r, outer_r) *
            D2D1::Matrix3x2F::Translation(cx, cy) *
            base_mat;
        dc->SetTransform(smat);
        brush_->SetColor(argb_to_d2d(col));
        if (filled) dc->FillGeometry(star_geo_.Get(), brush_.Get());
        else dc->DrawGeometry(star_geo_.Get(), brush_.Get(), 1.15f / outer_r);
        dc->SetTransform(base_mat);
    };

    // Count favorites to place a subtle separator between favorites and regular servers
    size_t fav_count = 0;
    for (const auto& g : snap.guilds) {
        if (g.is_favorite) ++fav_count;
    }
    bool has_fav_divider = (fav_count > 0 && fav_count < snap.guilds.size());

    // Left column: Scrollable server list
    dc->PushAxisAlignedClip(D2D1::RectF(left_x, top, left_x + left_w, h - 10.0f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    {
        float g_row_h = 32.0f;
        float g_content_h = static_cast<float>(snap.guilds.size()) * g_row_h + (has_fav_divider ? 9.0f : 0.0f);
        max_guild_scroll_y_ = std::max(0.0f, g_content_h - body_h);
        guild_scroll_y_ = std::clamp(guild_scroll_y_, 0.0f, max_guild_scroll_y_);

        float gy = top - guild_scroll_y_;
        for (size_t idx = 0; idx < snap.guilds.size(); ++idx) {
            if (has_fav_divider && idx == fav_count) {
                float dy = gy + 4.0f;
                if (dy >= top && dy <= h - 10.0f) {
                    brush_->SetColor(argb_to_d2d(pal_.border_strong));
                    dc->DrawLine(D2D1::Point2F(left_x + 6.0f, dy), D2D1::Point2F(left_x + left_w - 8.0f, dy), brush_.Get(), 1.0f);
                }
                gy += 9.0f;
            }
            const auto& g = snap.guilds[idx];
            if (gy + g_row_h < top - 4.0f || gy > h) { gy += g_row_h; continue; }

            bool selected = (active_guild && g.id == active_guild->id);
            bool in_this_guild = (snap.in_voice && snap.guild_id == g.id);
            HitRect gr{ left_x, gy + 1.5f, left_w - 2.0f, g_row_h - 3.0f };
            HitRect star_rc{ gr.x + gr.w - 24.0f, gr.y + 2.0f, 22.0f, gr.h - 4.0f };
            bool hov = gr.contains(hover_x_, hover_y_);
            bool star_hov = star_rc.contains(hover_x_, hover_y_);

            brush_->SetColor(argb_to_d2d(selected ? pal_.accent : (hov ? pal_.bg_hover : pal_.bg_elevated)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(gr.x, gr.y, gr.x + gr.w, gr.y + gr.h), 7, 7), brush_.Get());

            if (in_this_guild) {
                brush_->SetColor(argb_to_d2d(selected ? 0xFFFFFFFF : pal_.green));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gr.x + 8.0f, gr.y + gr.h * 0.5f), 3.0f, 3.0f), brush_.Get());
            }

            float tx = gr.x + (in_this_guild ? 16.0f : 8.0f);
            bool show_star = g.is_favorite || hov;
            float right_pad = show_star ? 25.0f : 6.0f;
            draw_text(dc, g.name, D2D1::RectF(tx, gr.y, gr.x + gr.w - right_pad, gr.y + gr.h),
                      11.0f, selected, false, selected ? 0xFFFFFFFF : pal_.text_primary);

            if (show_star) {
                if (star_hov) {
                    brush_->SetColor(argb_to_d2d(0x28FFFFFF));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(star_rc.x, star_rc.y, star_rc.x + star_rc.w, star_rc.y + star_rc.h), 5, 5), brush_.Get());
                }
                uint32_t scol = g.is_favorite ? pal_.amber : (selected ? 0xCCFFFFFF : pal_.text_secondary);
                draw_star(star_rc.x + star_rc.w * 0.5f, star_rc.y + star_rc.h * 0.5f, 5.8f, g.is_favorite, scol);
            }

            std::string gid = g.id;
            // Register star hitbox BEFORE row hitbox so clicking star toggles favorite cleanly!
            actions_.push_back({ star_rc, [this, gid] {
                hub_.toggle_favorite_guild(gid);
            }});
            actions_.push_back({ gr, [this, gid] {
                scroll_y_ = 0.0f;
                hub_.request_guild_channels(gid);
            }});
            gy += g_row_h;
        }
    }
    dc->PopAxisAlignedClip();

    // Right column: Scrollable voice channels list
    dc->PushAxisAlignedClip(D2D1::RectF(right_x, top, right_x + right_w, h - 10.0f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (!active_guild) {
        draw_text(dc, "Нет доступных серверов", D2D1::RectF(right_x + 4, top + 20, right_x + right_w - 4, top + 52),
                  11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else if (!active_guild->channels_loaded && active_guild->voice_channels.empty()) {
        draw_text(dc, "Загрузка каналов...", D2D1::RectF(right_x + 4, top + 20, right_x + right_w - 4, top + 52),
                  11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else if (active_guild->voice_channels.empty()) {
        draw_text(dc, "Нет голосовых каналов", D2D1::RectF(right_x + 4, top + 20, right_x + right_w - 4, top + 52),
                  11.5f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else {
        float row_h = 34.0f;
        float content_h = static_cast<float>(active_guild->voice_channels.size()) * row_h;
        max_scroll_y_ = std::max(0.0f, content_h - body_h);
        scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

        float y = top - scroll_y_;
        for (const auto& ch : active_guild->voice_channels) {
            if (y + row_h < top - 4.0f || y > h) {
                y += row_h;
                continue;
            }
            bool current = (snap.in_voice && snap.channel_id == ch.id);
            HitRect rc{ right_x, y + 1.5f, right_w - 2.0f, row_h - 3.0f };
            bool hov = rc.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(current ? pal_.green_soft : (hov ? pal_.bg_hover : pal_.bg_elevated)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.x, rc.y, rc.x + rc.w, rc.y + rc.h), 7, 7), brush_.Get());

            if (current) {
                brush_->SetColor(argb_to_d2d(pal_.green));
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.x + 2, rc.y + 6, rc.x + 5, rc.y + rc.h - 6), 1.5f, 1.5f), brush_.Get());
            }

            // Live participant count pill badge (always shown: active green, full amber/red, or subtle 0)
            std::string cnt = std::to_string(ch.user_count);
            if (ch.user_limit > 0) cnt += "/" + std::to_string(ch.user_limit);
            float badge_w = (ch.user_limit > 0 || ch.user_count >= 10) ? 44.0f : 32.0f;
            D2D1_RECT_F badge_rc = D2D1::RectF(rc.x + rc.w - badge_w - 6.0f, rc.y + 5.5f, rc.x + rc.w - 6.0f, rc.y + rc.h - 5.5f);

            bool is_full = (ch.user_limit > 0 && ch.user_count >= ch.user_limit);
            bool has_users = (ch.user_count > 0);
            uint32_t badge_bg  = is_full ? pal_.amber_soft : (has_users ? pal_.green_soft : 0x16FFFFFF);
            uint32_t badge_txt = is_full ? pal_.amber      : (has_users ? pal_.green      : pal_.text_muted);

            brush_->SetColor(argb_to_d2d(badge_bg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(badge_rc, 5.5f, 5.5f), brush_.Get());
            if (has_users) {
                // Crisp active-presence dot inside the pill
                brush_->SetColor(argb_to_d2d(badge_txt));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(badge_rc.left + 7.0f, (badge_rc.top + badge_rc.bottom) * 0.5f), 2.4f, 2.4f), brush_.Get());
                draw_text(dc, cnt, D2D1::RectF(badge_rc.left + 11.0f, badge_rc.top, badge_rc.right - 3.0f, badge_rc.bottom),
                          9.8f, true, true, badge_txt, DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                draw_text(dc, cnt, badge_rc, 9.8f, false, true, badge_txt, DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            draw_text(dc, ch.name, D2D1::RectF(rc.x + 11.0f, rc.y, badge_rc.left - 6.0f, rc.y + rc.h),
                      11.5f, current, false, current ? pal_.green : pal_.text_primary);

            std::string cid = ch.id;
            actions_.push_back({ rc, [this, cid, current] {
                if (!current) hub_.select_voice_channel(cid);
                hide(false);
            }});
            y += row_h;
        }
    }

    dc->PopAxisAlignedClip();
}

void BubbleWindow::render_screenshare(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    draw_text(dc, "Демонстрация", D2D1::RectF(14, 10, 148, 32), 13.0f, true, false, pal_.text_primary);

    // Active transport mode badge (clickable on vanilla Discord to toggle 1-click F19 setup)
    std::string kb_lbl = UiaScreenShare::format_keybind(snap.stream_keybind_vk, snap.stream_keybind_mods);
    std::string mode_lbl = snap.bridge_connected ? "BRIDGE"
                         : (snap.stream_keybind_enabled ? ("HOTKEY " + kb_lbl) : "DISCORD UI");
    uint32_t mode_col = snap.bridge_connected ? pal_.green
                      : (snap.stream_keybind_enabled ? pal_.accent : pal_.amber);
    HitRect mode_rc{ w - 166, 10, 92, 22 };
    bool mhov = !snap.bridge_connected && mode_rc.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(with_alpha(mode_col, mhov ? 0x48 : 0x2C)));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(mode_rc.x, mode_rc.y, mode_rc.x + mode_rc.w, mode_rc.y + mode_rc.h), 6, 6), brush_.Get());
    draw_text(dc, mode_lbl, D2D1::RectF(mode_rc.x, mode_rc.y, mode_rc.x + mode_rc.w, mode_rc.y + mode_rc.h),
              9.5f, true, true, mode_col, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!snap.bridge_connected) {
        actions_.push_back({ mode_rc, [this] {
            ss_show_keybind_setup_ = !ss_show_keybind_setup_;
            float nw = width_dip_, nh = height_dip_;
            compute_bubble_size(nw, nh);
            position_window(nw, nh);
            render();
        }});
    }

    // Refresh button
    HitRect ref{ w - 68, 10, 56, 22 };
    bool rhov = ref.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(rhov ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ref.x, ref.y, ref.x + ref.w, ref.y + ref.h), 6, 6), brush_.Get());
    draw_text(dc, "Обнов.", D2D1::RectF(ref.x, ref.y, ref.x + ref.w, ref.y + ref.h),
              10.0f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ ref, [this] {
        refresh_capture_sources();
        render();
    }});

    float top = 40.0f;

    // Active stream banner (1-click stop)
    if (snap.streaming) {
        HitRect stop_rc{ 12, top, w - 24, 34 };
        bool shov = stop_rc.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(shov ? pal_.red : pal_.red_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(stop_rc.x, stop_rc.y, stop_rc.x + stop_rc.w, stop_rc.y + stop_rc.h), 8, 8), brush_.Get());
        draw_text(dc, "● Остановить текущую демонстрацию",
                  D2D1::RectF(stop_rc.x + 10, stop_rc.y, stop_rc.x + stop_rc.w - 10, stop_rc.y + stop_rc.h),
                  12.0f, true, false, shov ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
        bool immediate_hide = !snap.bridge_connected;
        actions_.push_back({ stop_rc, [this, immediate_hide] {
            hide(immediate_hide);
            hub_.stop_screen_share();
        }});
        top += 42.0f;
    }

    // Top 1-Click Quick Action Strip (adapts to Bridge / Keybind / Vanilla Discord)
    {
        if (snap.bridge_connected) {
            std::string qlbl = snap.last_stream_source_title.empty()
                ? "⚡ Быстрый старт: Экран 1"
                : ("⚡ Повторить: " + snap.last_stream_source_title);
            HitRect qbtn{ 12, top, w - 24, 32 };
            bool qhov = qbtn.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(qhov ? pal_.accent : pal_.accent_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(qbtn.x, qbtn.y, qbtn.x + qbtn.w, qbtn.y + qbtn.h), 8, 8), brush_.Get());
            draw_text(dc, qlbl, D2D1::RectF(qbtn.x + 10, qbtn.y, qbtn.x + qbtn.w - 10, qbtn.y + qbtn.h),
                      11.5f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ qbtn, [this] {
                hide(false);
                hub_.quick_toggle_screen_share();
            }});
        } else if (snap.stream_keybind_enabled) {
            float left_w = (w - 30.0f) * 0.62f;
            float right_w = (w - 30.0f) - left_w;
            HitRect qbtn{ 12, top, left_w, 32 };
            HitRect pbtn{ 18 + left_w, top, right_w, 32 };
            bool qhov = qbtn.contains(hover_x_, hover_y_);
            bool phov = pbtn.contains(hover_x_, hover_y_);

            brush_->SetColor(argb_to_d2d(qhov ? pal_.accent : pal_.accent_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(qbtn.x, qbtn.y, qbtn.x + qbtn.w, qbtn.y + qbtn.h), 8, 8), brush_.Get());
            draw_text(dc, "⚡ Стримить игру (" + kb_lbl + ")",
                      D2D1::RectF(qbtn.x + 6, qbtn.y, qbtn.x + qbtn.w - 6, qbtn.y + qbtn.h),
                      11.0f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ qbtn, [this] {
                hide(true);
                hub_.quick_toggle_screen_share();
            }});

            brush_->SetColor(argb_to_d2d(phov ? pal_.bg_hover : pal_.bg_elevated));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pbtn.x, pbtn.y, pbtn.x + pbtn.w, pbtn.y + pbtn.h), 8, 8), brush_.Get());
            draw_text(dc, "Пикер Discord",
                      D2D1::RectF(pbtn.x + 4, pbtn.y, pbtn.x + pbtn.w - 4, pbtn.y + pbtn.h),
                      10.5f, false, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ pbtn, [this] {
                hide(true);
                hub_.open_discord_stream_picker();
            }});
        } else {
            float left_w = (w - 30.0f) * 0.64f;
            float right_w = (w - 30.0f) - left_w;
            HitRect pbtn{ 12, top, left_w, 32 };
            HitRect kbtn{ 18 + left_w, top, right_w, 32 };
            bool phov = pbtn.contains(hover_x_, hover_y_);
            bool khov = kbtn.contains(hover_x_, hover_y_);

            brush_->SetColor(argb_to_d2d(phov ? pal_.accent : pal_.accent_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pbtn.x, pbtn.y, pbtn.x + pbtn.w, pbtn.y + pbtn.h), 8, 8), brush_.Get());
            draw_text(dc, "⚡ Выбор экрана Discord",
                      D2D1::RectF(pbtn.x + 6, pbtn.y, pbtn.x + pbtn.w - 6, pbtn.y + pbtn.h),
                      11.0f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ pbtn, [this] {
                hide(true);
                hub_.open_discord_stream_picker();
            }});

            brush_->SetColor(argb_to_d2d(ss_show_keybind_setup_ ? pal_.amber_soft : (khov ? pal_.bg_hover : pal_.bg_elevated)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(kbtn.x, kbtn.y, kbtn.x + kbtn.w, kbtn.y + kbtn.h), 8, 8), brush_.Get());
            draw_text(dc, "1-клик (" + kb_lbl + ")",
                      D2D1::RectF(kbtn.x + 4, kbtn.y, kbtn.x + kbtn.w - 4, kbtn.y + kbtn.h),
                      10.5f, true, false, ss_show_keybind_setup_ ? pal_.amber : pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ kbtn, [this] {
                ss_show_keybind_setup_ = !ss_show_keybind_setup_;
                float nw = width_dip_, nh = height_dip_;
                compute_bubble_size(nw, nh);
                position_window(nw, nh);
                render();
            }});
        }
        top += 40.0f;
    }

    // Inline 5-second F19 Keybind Setup Drawer (for 0-focus 1-click Go Live on vanilla Discord!)
    if (ss_show_keybind_setup_ && !snap.bridge_connected) {
        D2D1_RECT_F box = D2D1::RectF(12, top, w - 12, top + 74.0f);
        brush_->SetColor(argb_to_d2d(pal_.bg_elevated));
        dc->FillRoundedRectangle(D2D1::RoundedRect(box, 8, 8), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 8, 8), brush_.Get(), 1.0f);

        draw_text(dc, "В Discord: Настройки → Горячие клавиши → «Переключить трансляцию»",
                  D2D1::RectF(box.left + 8, box.top + 5, box.right - 8, box.top + 22),
                  9.8f, false, false, pal_.text_secondary);
        draw_text(dc, "Нажмите «Записать клавишу» в Discord, затем кнопку ниже:",
                  D2D1::RectF(box.left + 8, box.top + 21, box.right - 8, box.top + 36),
                  9.8f, false, false, pal_.text_muted);

        float by = box.top + 41.0f;
        HitRect send_btn{ box.left + 8, by, (box.right - box.left) - 134.0f, 25.0f };
        HitRect key_btn{ send_btn.x + send_btn.w + 6.0f, by, 52.0f, 25.0f };
        HitRect tog_btn{ key_btn.x + key_btn.w + 6.0f, by, 54.0f, 25.0f };

        bool busy = (snap.keybind_bind_countdown > 0);
        std::string slbl = busy
            ? ("Отправка " + kb_lbl + " через " + std::to_string(snap.keybind_bind_countdown) + "с...")
            : ("Отправить " + kb_lbl + " (3с)");
        bool shov = send_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(busy ? pal_.amber_soft : (shov ? pal_.accent : pal_.accent_soft)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(send_btn.x, send_btn.y, send_btn.x + send_btn.w, send_btn.y + send_btn.h), 6, 6), brush_.Get());
        draw_text(dc, slbl, D2D1::RectF(send_btn.x + 4, send_btn.y, send_btn.x + send_btn.w - 4, send_btn.y + send_btn.h),
                  10.0f, true, false, busy ? pal_.amber : 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ send_btn, [this] {
            hub_.start_keybind_bind_helper();
        }});

        bool khov = key_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(khov ? pal_.bg_hover : pal_.bg_surface));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(key_btn.x, key_btn.y, key_btn.x + key_btn.w, key_btn.y + key_btn.h), 6, 6), brush_.Get());
        draw_text(dc, kb_lbl, D2D1::RectF(key_btn.x, key_btn.y, key_btn.x + key_btn.w, key_btn.y + key_btn.h),
                  10.0f, true, true, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
        uint32_t cur_vk = snap.stream_keybind_vk;
        bool cur_en = snap.stream_keybind_enabled;
        actions_.push_back({ key_btn, [this, cur_vk, cur_en] {
            uint32_t next_vk = VK_F19;
            if (cur_vk == VK_F19) next_vk = VK_F20;
            else if (cur_vk == VK_F20) next_vk = VK_F21;
            else if (cur_vk == VK_F21) next_vk = VK_F22;
            hub_.set_stream_keybind(cur_en, next_vk, 0);
        }});

        bool thov = tog_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(cur_en ? pal_.green_soft : (thov ? pal_.bg_hover : pal_.bg_surface)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tog_btn.x, tog_btn.y, tog_btn.x + tog_btn.w, tog_btn.y + tog_btn.h), 6, 6), brush_.Get());
        draw_text(dc, cur_en ? "Вкл" : "Выкл", D2D1::RectF(tog_btn.x, tog_btn.y, tog_btn.x + tog_btn.w, tog_btn.y + tog_btn.h),
                  10.0f, true, false, cur_en ? pal_.green : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ tog_btn, [this, cur_vk, cur_en] {
            hub_.set_stream_keybind(!cur_en, cur_vk ? cur_vk : static_cast<uint32_t>(VK_F19), 0);
        }});

        top += 82.0f;
    }

    // Tabs: Экраны | Приложения
    float tab_w = (w - 30.0f) * 0.5f;
    HitRect tab_mon{ 12, top, tab_w, 26 };
    HitRect tab_app{ 18 + tab_w, top, tab_w, 26 };

    brush_->SetColor(argb_to_d2d(!ss_show_apps_ ? pal_.accent : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tab_mon.x, tab_mon.y, tab_mon.x + tab_mon.w, tab_mon.y + tab_mon.h), 7, 7), brush_.Get());
    draw_text(dc, "Экраны", D2D1::RectF(tab_mon.x, tab_mon.y, tab_mon.x + tab_mon.w, tab_mon.y + tab_mon.h),
              11.5f, !ss_show_apps_, false, !ss_show_apps_ ? 0xFFFFFFFF : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ tab_mon, [this] { ss_show_apps_ = false; scroll_y_ = 0; render(); }});

    brush_->SetColor(argb_to_d2d(ss_show_apps_ ? pal_.accent : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tab_app.x, tab_app.y, tab_app.x + tab_app.w, tab_app.y + tab_app.h), 7, 7), brush_.Get());
    draw_text(dc, "Приложения", D2D1::RectF(tab_app.x, tab_app.y, tab_app.x + tab_app.w, tab_app.y + tab_app.h),
              11.5f, ss_show_apps_, false, ss_show_apps_ ? 0xFFFFFFFF : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ tab_app, [this] { ss_show_apps_ = true; scroll_y_ = 0; render(); }});

    top += 34.0f;
    float footer_h = 38.0f;
    float list_h = h - top - footer_h - 6.0f;

    dc->PushAxisAlignedClip(D2D1::RectF(8, top, w - 8, h - footer_h - 4), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // Use cached merged source list (rebuilt only when capture sources, snapshot rev, or tab changes!)
    rebuild_merged_sources(snap);

    float row_h = 42.0f;
    float content_h = static_cast<float>(merged_sources_.size()) * row_h;
    max_scroll_y_ = std::max(0.0f, content_h - list_h);
    scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

    float y = top - scroll_y_;
    bool immediate_hide = !snap.bridge_connected;
    for (size_t idx = 0; idx < merged_sources_.size(); ++idx) {
        if (y + row_h < top - 4 || y > h - footer_h) {
            y += row_h;
            continue;
        }
        const CaptureSource& src = merged_sources_[idx];
        bool is_live_src = snap.streaming && !snap.streaming_source_id.empty() && (snap.streaming_source_id == src.id);
        HitRect rc{ 10, y + 2, w - 20, row_h - 4 };
        bool hov = rc.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(is_live_src ? pal_.green_soft : (hov ? pal_.bg_hover : pal_.bg_elevated)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.x, rc.y, rc.x + rc.w, rc.y + rc.h), 8, 8), brush_.Get());

        // Icon
        float ix = rc.x + 10;
        float iy = rc.y + 7;
        if (!src.icon_bgra.empty() && src.icon_w > 0) {
            if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, src.icon_cache_key, src.icon_bgra.data(), src.icon_w, src.icon_h)) {
                if (cached->bmp) {
                    dc->DrawBitmap(cached->bmp.Get(), D2D1::RectF(ix, iy, ix + 24, iy + 24));
                }
            }
        } else {
            brush_->SetColor(argb_to_d2d(is_live_src ? pal_.green_soft : pal_.accent_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ix, iy, ix + 24, iy + 24), 6, 6), brush_.Get());
            draw_text(dc, src.is_monitor ? "M" : "A", D2D1::RectF(ix, iy, ix + 24, iy + 24),
                      11.0f, true, true, is_live_src ? pal_.green : pal_.accent, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        float title_right = is_live_src ? (rc.x + rc.w - 48) : (rc.x + rc.w - 10);
        draw_text(dc, src.title, D2D1::RectF(ix + 32, rc.y + 3, title_right, rc.y + 20),
                  11.5f, true, false, is_live_src ? pal_.green : pal_.text_primary);
        draw_text(dc, src.subtitle, D2D1::RectF(ix + 32, rc.y + 19, title_right, rc.y + 34),
                  10.0f, false, false, pal_.text_secondary);

        if (is_live_src) {
            draw_text(dc, "LIVE", D2D1::RectF(rc.x + rc.w - 46, rc.y + 9, rc.x + rc.w - 8, rc.y + 29),
                      9.5f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }

        actions_.push_back({ rc, [this, idx, immediate_hide] {
            if (idx < merged_sources_.size()) {
                CaptureSource chosen = merged_sources_[idx];
                hide(immediate_hide);
                hub_.start_screen_share(chosen, ss_settings_);
            }
        }});
        y += row_h;
    }

    dc->PopAxisAlignedClip();

    // Footer quality strip (Resolution / FPS / Audio)
    float fy = h - footer_h + 4.0f;
    auto draw_pill = [&](float x, float pw, const std::string& lbl, bool active, std::function<void()> fn) {
        HitRect r{ x, fy, pw, 26 };
        bool hov = r.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(active ? pal_.accent_soft : (hov ? pal_.bg_hover : pal_.bg_elevated)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), 6, 6), brush_.Get());
        draw_text(dc, lbl, D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h),
                  10.5f, active, true, active ? pal_.text_primary : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ r, std::move(fn) });
    };

    std::string res_lbl = (ss_settings_.resolution == 0) ? "Исх." : (std::to_string(ss_settings_.resolution) + "p");
    draw_pill(12, 82, res_lbl, true, [this] {
        if (ss_settings_.resolution == 720) ss_settings_.resolution = 1080;
        else if (ss_settings_.resolution == 1080) ss_settings_.resolution = 0;
        else ss_settings_.resolution = 720;
        render();
    });
    draw_pill(100, 82, std::to_string(ss_settings_.fps) + " FPS", true, [this] {
        ss_settings_.fps = (ss_settings_.fps == 30) ? 60 : 30;
        render();
    });
    draw_pill(188, w - 200, ss_settings_.include_audio ? "Звук: Вкл" : "Звук: Выкл", ss_settings_.include_audio, [this] {
        ss_settings_.include_audio = !ss_settings_.include_audio;
        render();
    });
}

void BubbleWindow::render_volume(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    draw_text(dc, "Громкость Discord", D2D1::RectF(14, 10, w - 14, 32), 13.0f, true, false, pal_.text_primary);

    float y = 42.0f;

    // 1. WASAPI Discord Master Volume
    {
        float disp_wasapi = (drag_kind_ == DragKind::WasapiVol) ? drag_value_ : snap.wasapi_volume;
        float live_peak = hub_.wasapi().peak();
        last_rendered_peak_ = live_peak;
        int pct = static_cast<int>(std::round(disp_wasapi * 100.0f));
        draw_text(dc, "Приложение (WASAPI)", D2D1::RectF(14, y, w - 80, y + 18), 11.5f, false, false, pal_.text_secondary);
        HitRect mute_tag{ w - 66, y, 52, 18 };
        bool mhov = mute_tag.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(snap.wasapi_muted ? pal_.red_soft : (mhov ? pal_.bg_hover : pal_.bg_elevated)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(mute_tag.x, mute_tag.y, mute_tag.x + mute_tag.w, mute_tag.y + mute_tag.h), 5, 5), brush_.Get());
        draw_text(dc, snap.wasapi_muted ? "MUTE" : (std::to_string(pct) + "%"),
                  D2D1::RectF(mute_tag.x, mute_tag.y, mute_tag.x + mute_tag.w, mute_tag.y + mute_tag.h),
                  10.5f, true, true, snap.wasapi_muted ? pal_.red : pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ mute_tag, [this] { hub_.toggle_wasapi_mute(); }});

        HitRect trk{ 14, y + 22, w - 28, 22 };
        draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_wasapi,
                    snap.wasapi_muted ? pal_.red : pal_.green, live_peak);
        sliders_.push_back({ DragKind::WasapiVol, {}, trk, 0.0f, 1.0f });
        y += 56.0f;
    }

    if (snap.rpc_connected || snap.bridge_connected) {
        // 2. Discord Voice Output Volume (0..200%)
        {
            float disp_out = (drag_kind_ == DragKind::OutputVol) ? drag_value_ : snap.output_volume;
            int pct = static_cast<int>(std::round(disp_out));
            draw_text(dc, "Выход голоса", D2D1::RectF(14, y, w - 70, y + 18), 11.5f, false, false, pal_.text_secondary);
            draw_text(dc, std::to_string(pct) + "%", D2D1::RectF(w - 66, y, w - 14, y + 18),
                      11.0f, true, true, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_TRAILING);
            HitRect trk{ 14, y + 22, w - 28, 22 };
            draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_out / 200.0f, pal_.accent);
            sliders_.push_back({ DragKind::OutputVol, {}, trk, 0.0f, 200.0f });
            y += 52.0f;
        }
        // 3. Discord Microphone Input Volume (0..100%)
        {
            float disp_in = (drag_kind_ == DragKind::InputVol) ? drag_value_ : snap.input_volume;
            int pct = static_cast<int>(std::round(disp_in));
            draw_text(dc, "Микрофон", D2D1::RectF(14, y, w - 70, y + 18), 11.5f, false, false, pal_.text_secondary);
            draw_text(dc, std::to_string(pct) + "%", D2D1::RectF(w - 66, y, w - 14, y + 18),
                      11.0f, true, true, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_TRAILING);
            HitRect trk{ 14, y + 22, w - 28, 22 };
            draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_in / 100.0f,
                        snap.self_mute ? pal_.red : pal_.accent);
            sliders_.push_back({ DragKind::InputVol, {}, trk, 0.0f, 100.0f });
        }
    }
    (void)h;
}

void BubbleWindow::render_ping(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    draw_text(dc, "Соединение и пинг", D2D1::RectF(14, 10, w - 95, 32), 13.0f, true, false, pal_.text_primary);

    // Transport badge
    std::string tr_lbl = (snap.transport == TransportKind::LocalBridge) ? "BRIDGE"
                       : (snap.transport == TransportKind::LocalRpc)    ? "RPC"
                       : (snap.transport == TransportKind::WasapiOnly)  ? "WASAPI" : "OFFLINE";
    uint32_t tr_col = (snap.transport == TransportKind::LocalBridge || snap.transport == TransportKind::LocalRpc)
                      ? pal_.green : pal_.amber;
    brush_->SetColor(argb_to_d2d(with_alpha(tr_col, 0x30)));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(w - 84, 11, w - 12, 30), 6, 6), brush_.Get());
    draw_text(dc, tr_lbl, D2D1::RectF(w - 84, 11, w - 12, 30), 10.0f, true, true, tr_col, DWRITE_TEXT_ALIGNMENT_CENTER);

    // Big ping readout
    int p_ms = snap.ping.last_ping > 0 ? snap.ping.last_ping : snap.ping.average_ping;
    uint32_t p_col = ping_color(pal_, p_ms);
    std::string big_txt = p_ms > 0 ? (std::to_string(p_ms) + " ms") : "-- ms";
    draw_text(dc, big_txt, D2D1::RectF(14, 38, 130, 74), 24.0f, true, true, p_col);

    std::string avg_txt = "Средний: " + (snap.ping.average_ping > 0 ? (std::to_string(snap.ping.average_ping) + " ms") : "--");
    draw_text(dc, avg_txt, D2D1::RectF(132, 42, w - 14, 58), 11.0f, false, true, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
    std::string host_txt = snap.ping.hostname.empty() ? snap.status_text : snap.ping.hostname;
    draw_text(dc, host_txt, D2D1::RectF(132, 58, w - 14, 74), 10.0f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // Sparkline chart box
    D2D1_RECT_F chart = D2D1::RectF(14, 82, w - 14, 152);
    brush_->SetColor(argb_to_d2d(pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(chart, 8, 8), brush_.Get());

    if (snap.ping.history.size() >= 2) {
        int max_p = 80;
        for (int v : snap.ping.history) max_p = std::max(max_p, v + 20);
        float inner_x = chart.left + 8.0f;
        float inner_w = (chart.right - chart.left) - 16.0f;
        float inner_y = chart.top + 10.0f;
        float inner_h = (chart.bottom - chart.top) - 20.0f;

        size_t n = snap.ping.history.size();
        brush_->SetColor(argb_to_d2d(p_col));
        for (size_t i = 0; i + 1 < n; ++i) {
            float x0 = inner_x + inner_w * (static_cast<float>(i) / static_cast<float>(n - 1));
            float x1 = inner_x + inner_w * (static_cast<float>(i + 1) / static_cast<float>(n - 1));
            float y0 = inner_y + inner_h * (1.0f - std::clamp(static_cast<float>(snap.ping.history[i]) / max_p, 0.0f, 1.0f));
            float y1 = inner_y + inner_h * (1.0f - std::clamp(static_cast<float>(snap.ping.history[i + 1]) / max_p, 0.0f, 1.0f));
            dc->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush_.Get(), 2.0f);
        }
    } else {
        std::string note = !snap.error_text.empty() ? snap.error_text
                         : (snap.in_voice ? "Ожидание телеметрии RTC..." : "Нет активного голосового подключения");
        draw_text(dc, note, chart, 11.0f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Bottom action buttons: Авторизация Discord | Обновить
    float by = h - 42.0f;
    HitRect btn_rpc{ 14, by, (w - 36) * 0.58f, 30 };
    bool h1 = btn_rpc.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(h1 ? pal_.accent : pal_.accent_soft));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(btn_rpc.x, btn_rpc.y, btn_rpc.x + btn_rpc.w, btn_rpc.y + btn_rpc.h), 8, 8), brush_.Get());
    draw_text(dc, snap.oauth_logged_in ? "Аккаунт Discord..." : "Войти в Discord...",
              D2D1::RectF(btn_rpc.x, btn_rpc.y, btn_rpc.x + btn_rpc.w, btn_rpc.y + btn_rpc.h),
              11.5f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ btn_rpc, [this] {
        open_auth(anchor_, pal_);
    }});

    HitRect btn_reauth{ btn_rpc.x + btn_rpc.w + 8, by, w - 14 - (btn_rpc.x + btn_rpc.w + 8), 30 };
    bool h2 = btn_reauth.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(h2 ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(btn_reauth.x, btn_reauth.y, btn_reauth.x + btn_reauth.w, btn_reauth.y + btn_reauth.h), 8, 8), brush_.Get());
    draw_text(dc, "Обновить", D2D1::RectF(btn_reauth.x, btn_reauth.y, btn_reauth.x + btn_reauth.w, btn_reauth.y + btn_reauth.h),
              11.0f, false, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ btn_reauth, [this] {
        hub_.trigger_rpc_authorize();
    }});
}

void BubbleWindow::auth_copy_clipboard(const std::string& utf8) const {
    if (utf8.empty()) return;
    std::wstring ws = utf8_to_wide(utf8);
    if (!OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    size_t bytes = (ws.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* dst = GlobalLock(mem);
        if (dst) {
            memcpy(dst, ws.c_str(), bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
    }
    CloseClipboard();
}

void BubbleWindow::auth_paste_clipboard() {
    if (!OpenClipboard(hwnd_)) return;
    std::wstring pasted;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(h));
        if (ptr) {
            pasted = ptr;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();

    std::string clean;
    clean.reserve(pasted.size());
    for (wchar_t ch : pasted) {
        if (ch >= 0x21 && ch <= 0x7E) {
            clean.push_back(static_cast<char>(ch));
        }
    }
    if (clean.empty()) return;

    if (auth_select_all_) {
        auth_client_id_.clear();
        auth_caret_ = 0;
        auth_select_all_ = false;
    }
    auth_caret_ = std::min(auth_caret_, auth_client_id_.size());
    size_t room = (auth_client_id_.size() < 64) ? (64 - auth_client_id_.size()) : 0;
    if (room > 0) {
        if (clean.size() > room) clean.resize(room);
        auth_client_id_.insert(auth_caret_, clean);
        auth_caret_ += clean.size();
    }
    auth_input_focused_ = true;
    auth_caret_blink_t0_ = monotonic_sec();
    if (!auth_validation_err_.empty()) {
        auth_validation_err_.clear();
        float nw = width_dip_, nh = height_dip_;
        compute_bubble_size(nw, nh);
        position_window(nw, nh);
    }
    set_timer_interval(500);
    render();
}

void BubbleWindow::submit_auth_login() {
    std::string cid;
    cid.reserve(auth_client_id_.size());
    for (char c : auth_client_id_) {
        if (static_cast<unsigned char>(c) >= 0x21 && static_cast<unsigned char>(c) <= 0x7E) {
            cid.push_back(c);
        }
    }
    if (cid.empty()) {
        auth_validation_err_ = "Введите Client ID приложения Discord";
        auth_input_focused_ = true;
        auth_caret_blink_t0_ = monotonic_sec();
        float nw = width_dip_, nh = height_dip_;
        compute_bubble_size(nw, nh);
        position_window(nw, nh);
        set_timer_interval(500);
        render();
        return;
    }
    auth_validation_err_.clear();
    hub_.start_discord_login(cid, auth_rpc_scopes_);
    hide(false);
}

float BubbleWindow::measure_auth_text_x(size_t char_index) const {
    if (!dwrite_ || auth_client_id_.empty() || char_index == 0) return 0.0f;
    std::wstring ws = utf8_to_wide(auth_client_id_);
    UINT32 pos = static_cast<UINT32>(std::min<size_t>(char_index, ws.size()));

    ComPtr<IDWriteTextFormat> tf;
    if (FAILED(dwrite_->CreateTextFormat(L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         12.0f, L"", &tf)) || !tf) {
        return static_cast<float>(pos) * 7.2f;
    }
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()), tf.Get(),
                                         4000.0f, 24.0f, &layout)) || !layout) {
        return static_cast<float>(pos) * 7.2f;
    }
    FLOAT x = 0.0f, y = 0.0f;
    DWRITE_HIT_TEST_METRICS hm{};
    if (pos == ws.size()) {
        if (SUCCEEDED(layout->HitTestTextPosition(pos - 1, TRUE, &x, &y, &hm))) return x;
    } else {
        if (SUCCEEDED(layout->HitTestTextPosition(pos, FALSE, &x, &y, &hm))) return x;
    }
    return static_cast<float>(pos) * 7.2f;
}

size_t BubbleWindow::hit_test_auth_caret(float rel_x) const {
    if (!dwrite_ || auth_client_id_.empty() || rel_x <= 0.0f) return 0;
    std::wstring ws = utf8_to_wide(auth_client_id_);
    ComPtr<IDWriteTextFormat> tf;
    if (FAILED(dwrite_->CreateTextFormat(L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         12.0f, L"", &tf)) || !tf) {
        return ws.size();
    }
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()), tf.Get(),
                                         4000.0f, 24.0f, &layout)) || !layout) {
        return ws.size();
    }
    BOOL is_trailing = FALSE;
    BOOL is_inside = FALSE;
    DWRITE_HIT_TEST_METRICS hm{};
    if (SUCCEEDED(layout->HitTestPoint(rel_x, 8.0f, &is_trailing, &is_inside, &hm))) {
        size_t idx = static_cast<size_t>(hm.textPosition) + (is_trailing ? 1u : 0u);
        return std::min(idx, auth_client_id_.size());
    }
    return auth_client_id_.size();
}

bool BubbleWindow::handle_auth_keydown(WPARAM vk) {
    if (vk == VK_ESCAPE) {
        hide(false);
        return true;
    }
    if (vk == VK_RETURN) {
        submit_auth_login();
        return true;
    }

    bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    if ((ctrl && vk == 'V') || (shift && vk == VK_INSERT)) {
        auth_paste_clipboard();
        return true;
    }
    if (!auth_input_focused_) return false;

    if (ctrl && vk == 'A') {
        auth_select_all_ = !auth_client_id_.empty();
        auth_caret_ = auth_client_id_.size();
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    if (ctrl && vk == 'C') {
        if (!auth_client_id_.empty()) auth_copy_clipboard(auth_client_id_);
        return true;
    }
    if (ctrl && vk == 'X') {
        if (!auth_client_id_.empty()) {
            auth_copy_clipboard(auth_client_id_);
            auth_client_id_.clear();
            auth_caret_ = 0;
            auth_select_all_ = false;
            auth_caret_blink_t0_ = monotonic_sec();
            render();
        }
        return true;
    }
    if (vk == VK_BACK) {
        if (auth_select_all_) {
            auth_client_id_.clear();
            auth_caret_ = 0;
            auth_select_all_ = false;
        } else if (auth_caret_ > 0 && auth_caret_ <= auth_client_id_.size()) {
            auth_client_id_.erase(auth_caret_ - 1, 1);
            --auth_caret_;
        }
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    if (vk == VK_DELETE) {
        if (auth_select_all_) {
            auth_client_id_.clear();
            auth_caret_ = 0;
            auth_select_all_ = false;
        } else if (auth_caret_ < auth_client_id_.size()) {
            auth_client_id_.erase(auth_caret_, 1);
        }
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    if (vk == VK_LEFT) {
        if (auth_select_all_) {
            auth_caret_ = 0;
            auth_select_all_ = false;
        } else if (auth_caret_ > 0) {
            --auth_caret_;
        }
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    if (vk == VK_RIGHT) {
        if (auth_select_all_) {
            auth_caret_ = auth_client_id_.size();
            auth_select_all_ = false;
        } else if (auth_caret_ < auth_client_id_.size()) {
            ++auth_caret_;
        }
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    if (vk == VK_HOME) {
        auth_caret_ = 0;
        auth_select_all_ = false;
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    if (vk == VK_END) {
        auth_caret_ = auth_client_id_.size();
        auth_select_all_ = false;
        auth_caret_blink_t0_ = monotonic_sec();
        render();
        return true;
    }
    return false;
}

bool BubbleWindow::handle_auth_char(wchar_t ch) {
    if (!auth_input_focused_) return false;
    if (ch < 0x20 || ch == 0x7F) return false;
    if (ch < 0x21 || ch > 0x7E) return true; // Ignore spaces / non-ASCII for Client ID

    if (auth_select_all_) {
        auth_client_id_.clear();
        auth_caret_ = 0;
        auth_select_all_ = false;
    }
    auth_caret_ = std::min(auth_caret_, auth_client_id_.size());
    if (auth_client_id_.size() < 64) {
        auth_client_id_.insert(auth_caret_, 1, static_cast<char>(ch));
        ++auth_caret_;
    }
    auth_caret_blink_t0_ = monotonic_sec();
    if (!auth_validation_err_.empty()) {
        auth_validation_err_.clear();
        float nw = width_dip_, nh = height_dip_;
        compute_bubble_size(nw, nh);
        position_window(nw, nh);
    }
    set_timer_interval(500);
    render();
    return true;
}

void BubbleWindow::update_cursor_for_hover() {
    if (kind_ == BubbleKind::Auth && auth_input_rect_.contains(hover_x_, hover_y_)) {
        SetCursor(cursor_ibeam_ ? cursor_ibeam_ : cursor_arrow_);
        return;
    }
    bool hand = (last_hover_.slider_idx >= 0) ||
                (last_hover_.action_idx >= 0 &&
                 last_hover_.action_idx < static_cast<int>(actions_.size()) &&
                 actions_[static_cast<size_t>(last_hover_.action_idx)].hand_cursor);
    SetCursor(hand ? cursor_hand_ : cursor_arrow_);
}

void BubbleWindow::render_auth(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    // Header: Title + OAuth2 PKCE pill + Close button
    draw_text(dc, "Авторизация Discord", D2D1::RectF(14, 10, w - 122, 32), 13.5f, true, false, pal_.text_primary);

    brush_->SetColor(argb_to_d2d(pal_.accent_soft));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(w - 118, 12, w - 42, 30), 6, 6), brush_.Get());
    draw_text(dc, "OAuth2 PKCE", D2D1::RectF(w - 118, 12, w - 42, 30), 9.5f, true, true, pal_.accent, DWRITE_TEXT_ALIGNMENT_CENTER);

    HitRect close_btn{ w - 34, 10, 22, 22 };
    bool chov = close_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(chov ? pal_.red_soft : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(close_btn.x, close_btn.y, close_btn.x + close_btn.w, close_btn.y + close_btn.h), 6, 6), brush_.Get());
    draw_text(dc, "✕", D2D1::RectF(close_btn.x, close_btn.y, close_btn.x + close_btn.w, close_btn.y + close_btn.h),
              10.5f, true, false, chov ? pal_.red : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ close_btn, [this] { hide(false); } });

    float y = 40.0f;

    // Optional logged-in / bridge active status card
    if (snap.oauth_logged_in || snap.bridge_connected) {
        D2D1_RECT_F card = D2D1::RectF(14, y, w - 14, y + 34.0f);
        brush_->SetColor(argb_to_d2d(pal_.bg_elevated));
        dc->FillRoundedRectangle(D2D1::RoundedRect(card, 8, 8), brush_.Get());
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.green, 0x66)));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 8, 8), brush_.Get(), 1.0f);

        brush_->SetColor(argb_to_d2d(pal_.green));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(card.left + 12.0f, (card.top + card.bottom) * 0.5f), 4.0f, 4.0f), brush_.Get());

        std::string who;
        if (snap.bridge_connected) {
            who = snap.self_username.empty() ? "Vencord Bridge активен" : ("@" + snap.self_username + " · Bridge");
        } else {
            who = snap.self_username.empty() ? "Вход выполнен" : ("Аккаунт: @" + snap.self_username);
        }
        float text_right = snap.oauth_logged_in ? (card.right - 76.0f) : (card.right - 10.0f);
        draw_text(dc, who, D2D1::RectF(card.left + 22.0f, card.top, text_right, card.bottom),
                  11.5f, true, false, pal_.text_primary);

        if (snap.oauth_logged_in) {
            HitRect out_btn{ card.right - 68.0f, card.top + 5.0f, 62.0f, 24.0f };
            bool ohov = out_btn.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(ohov ? pal_.red : pal_.red_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(out_btn.x, out_btn.y, out_btn.x + out_btn.w, out_btn.y + out_btn.h), 6, 6), brush_.Get());
            draw_text(dc, "Выйти", D2D1::RectF(out_btn.x, out_btn.y, out_btn.x + out_btn.w, out_btn.y + out_btn.h),
                      10.5f, true, false, ohov ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ out_btn, [this] {
                hub_.logout_discord();
                hide(false);
            }});
        }
        y += 42.0f;
    }

    // Short 2-line instruction
    draw_text(dc, "Укажите Client ID (OAuth2 → Public Client) без Client Secret.\nНажмите «Войти через Discord» — браузер выполнит вход в 1 клик.",
              D2D1::RectF(14, y, w - 14, y + 32.0f), 10.5f, false, false, pal_.text_secondary,
              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    y += 38.0f;

    // Client ID label + input box + 1-click Paste button
    draw_text(dc, "Client ID приложения Discord", D2D1::RectF(14, y, w - 14, y + 16.0f),
              10.5f, true, false, pal_.text_secondary);
    y += 19.0f;

    const float paste_w = 78.0f;
    const float field_h = 32.0f;
    auth_input_rect_ = { 14.0f, y, w - 28.0f - paste_w - 6.0f, field_h };
    hover_rects_.push_back(auth_input_rect_);

    bool in_hov = auth_input_rect_.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(auth_input_rect_.x, auth_input_rect_.y, auth_input_rect_.x + auth_input_rect_.w, auth_input_rect_.y + auth_input_rect_.h),
        8, 8), brush_.Get());

    uint32_t in_brd = !auth_validation_err_.empty() ? pal_.red
                    : (auth_input_focused_ ? pal_.accent : (in_hov ? pal_.border_strong : pal_.border));
    brush_->SetColor(argb_to_d2d(in_brd));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(auth_input_rect_.x + 0.5f, auth_input_rect_.y + 0.5f,
                    auth_input_rect_.x + auth_input_rect_.w - 0.5f, auth_input_rect_.y + auth_input_rect_.h - 0.5f),
        8, 8), brush_.Get(), auth_input_focused_ ? 1.5f : 1.0f);

    // Text / placeholder / selection / caret inside Client ID input
    const float pad_x = 9.0f;
    auth_text_origin_x_ = auth_input_rect_.x + pad_x;
    float visible_w = std::max(10.0f, auth_input_rect_.w - pad_x * 2.0f);
    float caret_rel_x = measure_auth_text_x(auth_caret_);
    if (caret_rel_x - auth_text_scroll_x_ > visible_w - 2.0f) {
        auth_text_scroll_x_ = caret_rel_x - (visible_w - 2.0f);
    } else if (caret_rel_x < auth_text_scroll_x_) {
        auth_text_scroll_x_ = caret_rel_x;
    }
    if (auth_client_id_.empty()) auth_text_scroll_x_ = 0.0f;

    dc->PushAxisAlignedClip(D2D1::RectF(auth_input_rect_.x + 4.0f, auth_input_rect_.y + 2.0f,
                                        auth_input_rect_.x + auth_input_rect_.w - 4.0f, auth_input_rect_.y + auth_input_rect_.h - 2.0f),
                            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (auth_client_id_.empty()) {
        draw_text(dc, "Например: 1234567890123456789",
                  D2D1::RectF(auth_text_origin_x_, auth_input_rect_.y, auth_input_rect_.x + auth_input_rect_.w - pad_x, auth_input_rect_.y + field_h),
                  11.0f, false, true, pal_.text_muted);
    } else {
        if (auth_select_all_) {
            float full_w = measure_auth_text_x(auth_client_id_.size());
            float sx0 = auth_text_origin_x_ - auth_text_scroll_x_;
            brush_->SetColor(argb_to_d2d(with_alpha(pal_.accent, 0x66)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(sx0 - 1.0f, auth_input_rect_.y + 6.0f, sx0 + full_w + 1.0f, auth_input_rect_.y + field_h - 6.0f),
                3, 3), brush_.Get());
        }
        draw_text(dc, auth_client_id_,
                  D2D1::RectF(auth_text_origin_x_ - auth_text_scroll_x_, auth_input_rect_.y,
                              auth_text_origin_x_ - auth_text_scroll_x_ + 2000.0f, auth_input_rect_.y + field_h),
                  12.0f, false, true, pal_.text_primary);
    }

    if (auth_input_focused_) {
        double elapsed = monotonic_sec() - auth_caret_blink_t0_;
        bool caret_on = (static_cast<int>(elapsed * 2.0) % 2) == 0;
        if (caret_on) {
            float cx = auth_text_origin_x_ + caret_rel_x - auth_text_scroll_x_;
            brush_->SetColor(argb_to_d2d(pal_.accent));
            dc->DrawLine(D2D1::Point2F(cx, auth_input_rect_.y + 7.0f),
                         D2D1::Point2F(cx, auth_input_rect_.y + field_h - 7.0f), brush_.Get(), 1.6f);
        }
    }
    dc->PopAxisAlignedClip();

    // 1-click Paste button next to Client ID box
    HitRect paste_btn{ auth_input_rect_.x + auth_input_rect_.w + 6.0f, y, paste_w, field_h };
    bool phov = paste_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(phov ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(paste_btn.x, paste_btn.y, paste_btn.x + paste_btn.w, paste_btn.y + paste_btn.h), 8, 8), brush_.Get());
    brush_->SetColor(argb_to_d2d(phov ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(paste_btn.x + 0.5f, paste_btn.y + 0.5f, paste_btn.x + paste_btn.w - 0.5f, paste_btn.y + paste_btn.h - 0.5f), 8, 8), brush_.Get(), 1.0f);
    draw_text(dc, "Вставить", D2D1::RectF(paste_btn.x, paste_btn.y, paste_btn.x + paste_btn.w, paste_btn.y + paste_btn.h),
              11.0f, true, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ paste_btn, [this] {
        auth_select_all_ = !auth_client_id_.empty();
        auth_paste_clipboard();
    }});
    y += field_h + 12.0f;

    // Redirect URI row + Copy button
    draw_text(dc, "Redirect URI (добавьте в OAuth2 → Redirects)", D2D1::RectF(14, y, w - 14, y + 16.0f),
              10.5f, true, false, pal_.text_secondary);
    y += 19.0f;

    const float copy_w = 104.0f;
    const float uri_h = 28.0f;
    D2D1_RECT_F uri_rc = D2D1::RectF(14.0f, y, w - 14.0f - copy_w - 6.0f, y + uri_h);
    brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_elevated, 0xCC)));
    dc->FillRoundedRectangle(D2D1::RoundedRect(uri_rc, 7, 7), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(uri_rc, 7, 7), brush_.Get(), 1.0f);
    draw_text(dc, OAuthPkceClient::kRedirectUri,
              D2D1::RectF(uri_rc.left + 8.0f, uri_rc.top, uri_rc.right - 6.0f, uri_rc.bottom),
              10.5f, false, true, pal_.text_secondary);

    bool copied_now = (auth_copied_until_sec_ > monotonic_sec());
    HitRect copy_btn{ uri_rc.right + 6.0f, y, copy_w, uri_h };
    bool cpy_hov = copy_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(copied_now ? pal_.green_soft : (cpy_hov ? pal_.bg_hover : pal_.bg_elevated)));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(copy_btn.x, copy_btn.y, copy_btn.x + copy_btn.w, copy_btn.y + copy_btn.h), 7, 7), brush_.Get());
    brush_->SetColor(argb_to_d2d(copied_now ? pal_.green : (cpy_hov ? pal_.border_strong : pal_.border)));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(copy_btn.x + 0.5f, copy_btn.y + 0.5f, copy_btn.x + copy_btn.w - 0.5f, copy_btn.y + copy_btn.h - 0.5f), 7, 7), brush_.Get(), 1.0f);
    draw_text(dc, copied_now ? "Скопировано ✓" : "Копировать",
              D2D1::RectF(copy_btn.x, copy_btn.y, copy_btn.x + copy_btn.w, copy_btn.y + copy_btn.h),
              10.5f, true, false, copied_now ? pal_.green : pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ copy_btn, [this] {
        auth_copy_clipboard(OAuthPkceClient::kRedirectUri);
        auth_copied_until_sec_ = monotonic_sec() + 2.0;
        set_timer_interval(250);
        render();
    }});
    y += uri_h + 12.0f;

    // Checkbox: Request RPC voice scopes
    HitRect chk_row{ 14.0f, y, w - 28.0f, 24.0f };
    bool chk_hov = chk_row.contains(hover_x_, hover_y_);
    if (chk_hov) {
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_hover, 0x90)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(chk_row.x - 4.0f, chk_row.y, chk_row.x + chk_row.w + 4.0f, chk_row.y + chk_row.h), 6, 6), brush_.Get());
    }
    D2D1_RECT_F box = D2D1::RectF(chk_row.x, chk_row.y + 4.0f, chk_row.x + 16.0f, chk_row.y + 20.0f);
    brush_->SetColor(argb_to_d2d(auth_rpc_scopes_ ? pal_.accent : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(box, 4, 4), brush_.Get());
    brush_->SetColor(argb_to_d2d(auth_rpc_scopes_ ? pal_.accent : pal_.border_strong));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 4, 4), brush_.Get(), 1.1f);
    if (auth_rpc_scopes_) {
        brush_->SetColor(argb_to_d2d(0xFFFFFFFF));
        dc->DrawLine(D2D1::Point2F(box.left + 3.5f, box.top + 8.3f), D2D1::Point2F(box.left + 6.8f, box.top + 11.6f), brush_.Get(), 1.8f);
        dc->DrawLine(D2D1::Point2F(box.left + 6.8f, box.top + 11.6f), D2D1::Point2F(box.left + 12.6f, box.top + 4.8f), brush_.Get(), 1.8f);
    }
    draw_text(dc, "Запросить права управления голосом (RPC)",
              D2D1::RectF(chk_row.x + 24.0f, chk_row.y, chk_row.x + chk_row.w, chk_row.y + chk_row.h),
              11.0f, false, false, pal_.text_primary);
    actions_.push_back({ chk_row, [this] {
        auth_rpc_scopes_ = !auth_rpc_scopes_;
        render();
    }});
    y += 28.0f;

    // Inline validation error (if any)
    if (!auth_validation_err_.empty()) {
        draw_text(dc, auth_validation_err_, D2D1::RectF(14, y, w - 14, y + 18.0f),
                  10.5f, true, false, pal_.red);
    }

    // Bottom buttons: Developer Portal | Войти через Discord
    float by = h - 44.0f;
    HitRect portal_btn{ 14.0f, by, 146.0f, 32.0f };
    bool bh1 = portal_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(bh1 ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(portal_btn.x, portal_btn.y, portal_btn.x + portal_btn.w, portal_btn.y + portal_btn.h), 8, 8), brush_.Get());
    brush_->SetColor(argb_to_d2d(bh1 ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(portal_btn.x + 0.5f, portal_btn.y + 0.5f, portal_btn.x + portal_btn.w - 0.5f, portal_btn.y + portal_btn.h - 0.5f), 8, 8), brush_.Get(), 1.0f);
    draw_text(dc, "Developer Portal ↗", D2D1::RectF(portal_btn.x, portal_btn.y, portal_btn.x + portal_btn.w, portal_btn.y + portal_btn.h),
              11.0f, false, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ portal_btn, [] {
        ShellExecuteW(nullptr, L"open", L"https://discord.com/developers/applications", nullptr, nullptr, SW_SHOWNORMAL);
    }});

    HitRect login_btn{ portal_btn.x + portal_btn.w + 8.0f, by, w - 14.0f - (portal_btn.x + portal_btn.w + 8.0f), 32.0f };
    bool bh2 = login_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(bh2 ? pal_.accent : with_alpha(pal_.accent, 0xDD)));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(login_btn.x, login_btn.y, login_btn.x + login_btn.w, login_btn.y + login_btn.h), 8, 8), brush_.Get());
    draw_text(dc, "Войти через Discord", D2D1::RectF(login_btn.x, login_btn.y, login_btn.x + login_btn.w, login_btn.y + login_btn.h),
              11.5f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ login_btn, [this] {
        submit_auth_login();
    }});
}

void BubbleWindow::apply_drag_at(float dip_x, bool force_send) {
    if (drag_kind_ == DragKind::None || drag_track_.w <= 1.0f) return;
    float t = std::clamp((dip_x - drag_track_.x) / drag_track_.w, 0.0f, 1.0f);
    float val = drag_min_ + t * (drag_max_ - drag_min_);
    drag_value_ = val;

    double now = monotonic_sec();
    bool should_send = force_send || (drag_kind_ == DragKind::WasapiVol) || ((now - last_drag_send_sec_) >= 0.030);
    if (should_send) {
        last_drag_send_sec_ = now;
        switch (drag_kind_) {
            case DragKind::WasapiVol:
                hub_.set_wasapi_volume(val);
                break;
            case DragKind::OutputVol:
                hub_.set_output_volume(val);
                break;
            case DragKind::InputVol:
                hub_.set_input_volume(val);
                break;
            case DragKind::MemberVol:
                hub_.set_member_volume(drag_user_id_, val, false);
                break;
            default:
                break;
        }
    }
    render();
}

LRESULT CALLBACK BubbleWindow::wnd_proc_static(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* self = reinterpret_cast<BubbleWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->wnd_proc(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT BubbleWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    float s = std::max(0.75f, anchor_.dpi_scale);
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return (kind_ == BubbleKind::Auth) ? MA_ACTIVATE : MA_NOACTIVATE;

        case WM_WINDOWPOSCHANGING: {
            if (visible_ && !closing_) {
                auto* wp_pos = reinterpret_cast<WINDOWPOS*>(lp);
                if (wp_pos && !(wp_pos->flags & SWP_NOZORDER)) {
                    wp_pos->hwndInsertAfter = HWND_TOPMOST;
                }
            }
            break;
        }

        case WM_TIMER:
            if (wp == kAnimTimerId) {
                on_timer();
                return 0;
            }
            if (wp == kTopmostGuardTimerId) {
                if (!visible_ || closing_ || monotonic_sec() >= guard_until_sec_) {
                    stop_topmost_guard();
                    return 0;
                }
                if (is_occluded_by_host()) {
                    ensure_topmost_now();
                }
                return 0;
            }
            break;

        case kMsgEnsureTopmost:
            topmost_msg_pending_.store(false, std::memory_order_release);
            if (wp == 1) {
                if (is_occluded_by_host()) {
                    ensure_topmost_now();
                    start_topmost_guard(450);
                }
            } else {
                ensure_topmost_now();
            }
            return 0;

        case kMsgStateChanged:
            state_msg_pending_.store(false, std::memory_order_release);
            if (visible_) {
                float nw = width_dip_, nh = height_dip_;
                compute_bubble_size(nw, nh);
                if (std::fabs(nw - width_dip_) > 1.0f || std::fabs(nh - height_dip_) > 1.0f) {
                    position_window(nw, nh);
                } else {
                    ensure_topmost_now();
                }
                render();
            }
            return 0;

        case kMsgOutsideClick:
            hide(false);
            return 0;

        case WM_MOUSEMOVE: {
            hover_x_ = static_cast<float>(GET_X_LPARAM(lp)) / s;
            hover_y_ = static_cast<float>(GET_Y_LPARAM(lp)) / s;
            if (drag_kind_ != DragKind::None) {
                apply_drag_at(hover_x_, false);
            } else {
                if (!mouse_tracked_.load(std::memory_order_relaxed)) {
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                    if (TrackMouseEvent(&tme)) mouse_tracked_.store(true, std::memory_order_relaxed);
                }
                HoverHit cur = hit_test_hover(hover_x_, hover_y_);
                if (cur != last_hover_) {
                    render();
                }
                update_cursor_for_hover();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            mouse_tracked_.store(false, std::memory_order_relaxed);
            // If WM_MOUSELEAVE fired while cursor is STILL inside our bubble rect and an Overgrid window
            // popped in front of us (e.g. DockBar appearing in hidden mode), lift immediately!
            POINT cur_pt{};
            if (visible_ && !closing_ && GetCursorPos(&cur_pt) &&
                PtInRect(&window_rect_px_, cur_pt) && is_occluded_by_host()) {
                ensure_topmost_now();
                start_topmost_guard(450);
                return 0;
            }
            hover_x_ = -10000.0f;
            hover_y_ = -10000.0f;
            if (drag_kind_ == DragKind::None && last_hover_ != HoverHit{}) {
                render();
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            float mx = static_cast<float>(GET_X_LPARAM(lp)) / s;
            float my = static_cast<float>(GET_Y_LPARAM(lp)) / s;
            if (kind_ == BubbleKind::Auth && auth_input_rect_.contains(mx, my)) {
                SetFocus(hwnd);
                auth_input_focused_ = true;
                auth_select_all_ = !auth_client_id_.empty();
                auth_caret_ = auth_client_id_.size();
                auth_caret_blink_t0_ = monotonic_sec();
                set_timer_interval(500);
                render();
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            float mx = static_cast<float>(GET_X_LPARAM(lp)) / s;
            float my = static_cast<float>(GET_Y_LPARAM(lp)) / s;

            if (kind_ == BubbleKind::Auth && auth_input_rect_.contains(mx, my)) {
                SetFocus(hwnd);
                auth_input_focused_ = true;
                auth_select_all_ = false;
                auth_caret_ = hit_test_auth_caret(mx - auth_text_origin_x_ + auth_text_scroll_x_);
                auth_caret_blink_t0_ = monotonic_sec();
                set_timer_interval(500);
                render();
                return 0;
            }

            // Check sliders first
            for (const auto& sl : sliders_) {
                if (sl.track.contains(mx, my)) {
                    drag_kind_ = sl.kind;
                    drag_user_id_ = sl.user_id;
                    drag_track_ = sl.track;
                    drag_min_ = sl.min_v;
                    drag_max_ = sl.max_v;
                    SetCapture(hwnd);
                    apply_drag_at(mx, true);
                    return 0;
                }
            }
            // Check clickable items (copy std::function before invoking because callbacks may call render() and clear actions_!)
            for (const auto& act : actions_) {
                if (act.rect.contains(mx, my)) {
                    auto fn = act.on_click;
                    if (fn) fn();
                    return 0;
                }
            }
            if (kind_ == BubbleKind::Auth && auth_input_focused_) {
                auth_input_focused_ = false;
                auth_select_all_ = false;
                render();
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (drag_kind_ != DragKind::None) {
                float mx = static_cast<float>(GET_X_LPARAM(lp)) / s;
                apply_drag_at(mx, true);
                drag_kind_ = DragKind::None;
                ReleaseCapture();
            }
            return 0;

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (kind_ == BubbleKind::Volume) {
                hub_.adjust_master_volume(delta > 0 ? 0.05f : -0.05f);
            } else if (kind_ == BubbleKind::Channels && hover_x_ < 176.0f && max_guild_scroll_y_ > 0.0f) {
                guild_scroll_y_ = std::clamp(guild_scroll_y_ - (delta / 120.0f) * 34.0f, 0.0f, max_guild_scroll_y_);
                render();
            } else if (max_scroll_y_ > 0.0f) {
                scroll_y_ = std::clamp(scroll_y_ - (delta / 120.0f) * 34.0f, 0.0f, max_scroll_y_);
                render();
            }
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT) {
                update_cursor_for_hover();
                return TRUE;
            }
            break;
        }

        case WM_KEYDOWN:
            if (kind_ == BubbleKind::Auth && handle_auth_keydown(wp)) {
                return 0;
            }
            if (wp == VK_ESCAPE) {
                hide(false);
                return 0;
            }
            break;

        case WM_CHAR:
            if (kind_ == BubbleKind::Auth && handle_auth_char(static_cast<wchar_t>(wp))) {
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace ogd
