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

namespace {

std::string make_guild_monogram(const std::string& name) {
    auto upper_ascii = [](char c) -> char {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    };
    auto read_utf8_cp = [](std::string_view sv, size_t pos, size_t& out_len) -> std::string {
        if (pos >= sv.size()) { out_len = 0; return {}; }
        unsigned char b0 = static_cast<unsigned char>(sv[pos]);
        size_t len = 1;
        if ((b0 & 0xE0) == 0xC0) len = 2;
        else if ((b0 & 0xF0) == 0xE0) len = 3;
        else if ((b0 & 0xF8) == 0xF0) len = 4;
        if (pos + len > sv.size()) len = sv.size() - pos;
        out_len = len;
        std::string ch(sv.substr(pos, len));
        if (len == 1 && ch[0] >= 'a' && ch[0] <= 'z') {
            ch[0] = static_cast<char>(ch[0] - 'a' + 'A');
        }
        return ch;
    };

    // Trim leading spaces
    size_t i = 0;
    while (i < name.size() && name[i] == ' ') ++i;
    if (i >= name.size()) return "?";

    size_t len1 = 0;
    std::string c1 = read_utf8_cp(name, i, len1);

    // Look for a second word
    size_t j = i + len1;
    while (j < name.size() && name[j] != ' ') ++j;
    while (j < name.size() && name[j] == ' ') ++j;
    if (j < name.size()) {
        size_t len2 = 0;
        std::string c2 = read_utf8_cp(name, j, len2);
        return c1 + c2;
    }

    // Single word: if first 2 bytes are ASCII alphanumeric, return 2 uppercase chars
    if (len1 == 1 && i + 1 < name.size()) {
        unsigned char b1 = static_cast<unsigned char>(name[i + 1]);
        if ((b1 >= 'A' && b1 <= 'Z') || (b1 >= 'a' && b1 <= 'z') || (b1 >= '0' && b1 <= '9')) {
            std::string res = c1;
            res.push_back(upper_ascii(name[i + 1]));
            return res;
        }
    }
    return c1;
}

void d2d_draw_mic(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col, bool muted) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    float sw = std::max(1.2f, sz * 0.11f);

    // Capsule body
    float cap_w = sz * 0.30f;
    float cap_top = cy - sz * 0.40f;
    float cap_bot = cy + sz * 0.06f;
    float cap_r = cap_w * 0.5f;
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx - cap_r, cap_top, cx + cap_r, cap_bot), cap_r, cap_r),
        br);

    // U-shaped cradle arc
    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    if (fac) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(fac->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                float ar = sz * 0.28f;
                float ay = cy - sz * 0.06f;
                sink->BeginFigure(D2D1::Point2F(cx - ar, ay), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + ar, ay),
                    D2D1::SizeF(ar, ar),
                    0.0f,
                    D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                    D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                if (SUCCEEDED(sink->Close())) {
                    dc->DrawGeometry(geo.Get(), br, sw);
                }
            }
        }
    }

    // Stem + base
    float stem_top = cy + sz * 0.22f;
    float base_y = cy + sz * 0.38f;
    dc->DrawLine(D2D1::Point2F(cx, stem_top), D2D1::Point2F(cx, base_y), br, sw);
    dc->DrawLine(D2D1::Point2F(cx - sz * 0.17f, base_y), D2D1::Point2F(cx + sz * 0.17f, base_y), br, sw);

    if (muted) {
        dc->DrawLine(D2D1::Point2F(cx - sz * 0.38f, cy - sz * 0.34f),
                     D2D1::Point2F(cx + sz * 0.38f, cy + sz * 0.36f), br, std::max(1.4f, sz * 0.13f));
    }
}

void d2d_draw_headphones(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col, bool deafened) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    float sw = std::max(1.3f, sz * 0.12f);

    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    if (fac) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(fac->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                float ar = sz * 0.34f;
                float ay = cy + sz * 0.04f;
                sink->BeginFigure(D2D1::Point2F(cx - ar, ay), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + ar, ay),
                    D2D1::SizeF(ar, ar),
                    0.0f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE,
                    D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                if (SUCCEEDED(sink->Close())) {
                    dc->DrawGeometry(geo.Get(), br, sw);
                }
            }
        }
    }

    // Left & right earcups
    float cup_w = sz * 0.19f;
    float cup_top = cy - sz * 0.02f;
    float cup_bot = cy + sz * 0.34f;
    float cup_r = sz * 0.08f;
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx - sz * 0.40f, cup_top, cx - sz * 0.40f + cup_w, cup_bot), cup_r, cup_r),
        br);
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx + sz * 0.40f - cup_w, cup_top, cx + sz * 0.40f, cup_bot), cup_r, cup_r),
        br);

    if (deafened) {
        dc->DrawLine(D2D1::Point2F(cx - sz * 0.38f, cy - sz * 0.34f),
                     D2D1::Point2F(cx + sz * 0.38f, cy + sz * 0.36f), br, std::max(1.4f, sz * 0.13f));
    }
}

void d2d_draw_speaker_cone(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz) {
    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    if (!fac) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(fac->CreatePathGeometry(&geo)) || !geo) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink)) || !sink) return;

    float x0 = cx - sz * 0.40f;
    float x1 = cx - sz * 0.18f;
    float x2 = cx + sz * 0.04f;
    sink->BeginFigure(D2D1::Point2F(x0, cy - sz * 0.14f), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(x1, cy - sz * 0.14f));
    sink->AddLine(D2D1::Point2F(x2, cy - sz * 0.33f));
    sink->AddLine(D2D1::Point2F(x2, cy + sz * 0.33f));
    sink->AddLine(D2D1::Point2F(x1, cy + sz * 0.14f));
    sink->AddLine(D2D1::Point2F(x0, cy + sz * 0.14f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (SUCCEEDED(sink->Close())) {
        dc->FillGeometry(geo.Get(), br);
    }
}

void d2d_draw_sound_waves(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, int count) {
    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    if (!fac) return;
    float sw = std::max(1.1f, sz * 0.10f);
    for (int i = 0; i < count; ++i) {
        float r = (i == 0) ? (sz * 0.22f) : (sz * 0.38f);
        float ox = cx + sz * 0.04f;
        float dx = r * 0.65f;
        float dy = r * 0.72f;
        ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(fac->CreatePathGeometry(&geo)) || !geo) continue;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(&sink)) || !sink) continue;
        sink->BeginFigure(D2D1::Point2F(ox + dx * 0.45f, cy - dy), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(
            D2D1::Point2F(ox + dx * 0.45f, cy + dy),
            D2D1::SizeF(r, r),
            0.0f,
            D2D1_SWEEP_DIRECTION_CLOCKWISE,
            D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (SUCCEEDED(sink->Close())) {
            dc->DrawGeometry(geo.Get(), br, sw);
        }
    }
}

void d2d_draw_volume(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col, bool muted) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    d2d_draw_speaker_cone(dc, br, cx, cy, sz);
    if (muted) {
        float sw = std::max(1.3f, sz * 0.11f);
        float rx = cx + sz * 0.26f;
        float d = sz * 0.14f;
        dc->DrawLine(D2D1::Point2F(rx - d, cy - d), D2D1::Point2F(rx + d, cy + d), br, sw);
        dc->DrawLine(D2D1::Point2F(rx + d, cy - d), D2D1::Point2F(rx - d, cy + d), br, sw);
        // Clear diagonal mute slash across the speaker icon (matches Mic & Headphones)
        dc->DrawLine(D2D1::Point2F(cx - sz * 0.42f, cy - sz * 0.36f),
                     D2D1::Point2F(cx + sz * 0.32f, cy + sz * 0.36f), br, std::max(1.5f, sz * 0.13f));
    } else {
        d2d_draw_sound_waves(dc, br, cx, cy, sz, 2);
    }
}

void d2d_draw_status_badge(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br,
                           float cx, float cy, float r, const std::string& status,
                           uint32_t cutout_col, const UiPalette& pal) {
    if (!dc || !br) return;
    if (status == "idle") {
        br->SetColor(argb_to_d2d(pal.amber));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br);
        // Moon crescent cutout
        br->SetColor(argb_to_d2d(cutout_col));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - r * 0.36f, cy - r * 0.34f), r * 0.68f, r * 0.68f), br);
    } else if (status == "dnd") {
        br->SetColor(argb_to_d2d(pal.red));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br);
        // Do Not Disturb horizontal minus bar
        br->SetColor(argb_to_d2d(cutout_col));
        float bw = r * 1.15f;
        float bh = std::max(1.8f, r * 0.38f);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - bw * 0.5f, cy - bh * 0.5f, cx + bw * 0.5f, cy + bh * 0.5f), bh * 0.5f, bh * 0.5f),
            br);
    } else if (status == "invisible") {
        br->SetColor(argb_to_d2d(pal.text_secondary));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br);
        // Hollow ring center
        br->SetColor(argb_to_d2d(cutout_col));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.50f, r * 0.50f), br);
    } else {
        // Default: online
        br->SetColor(argb_to_d2d(pal.green));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br);
    }
}

uint32_t status_accent_color(const std::string& status, const UiPalette& pal) {
    if (status == "idle") return pal.amber;
    if (status == "dnd") return pal.red;
    if (status == "invisible") return pal.text_secondary;
    return pal.green;
}

const char* status_display_label(const std::string& status) {
    if (status == "idle") return "Нет на месте";
    if (status == "dnd") return "Не беспокоить";
    if (status == "invisible") return "Невидимка";
    return "В сети";
}

void d2d_draw_speaker_sm(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    d2d_draw_speaker_cone(dc, br, cx, cy, sz);
    d2d_draw_sound_waves(dc, br, cx, cy, sz, 2);
}

void d2d_draw_refresh(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    float r = sz * 0.34f;
    float sw = std::max(1.3f, sz * 0.115f);

    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    if (fac) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(fac->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                // Arc from ~15 deg (right-bottom) clockwise around to ~-50 deg (top-right)
                float a0 = 0.35f;
                float a1 = -0.80f;
                D2D1_POINT_2F p0 = D2D1::Point2F(cx + std::cos(a0) * r, cy + std::sin(a0) * r);
                D2D1_POINT_2F p1 = D2D1::Point2F(cx + std::cos(a1) * r, cy + std::sin(a1) * r);
                sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    p1,
                    D2D1::SizeF(r, r),
                    0.0f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE,
                    D2D1_ARC_SIZE_LARGE));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                if (SUCCEEDED(sink->Close())) {
                    dc->DrawGeometry(geo.Get(), br, sw);
                }

                // Crisp chevron arrowhead at top-right tip p1
                float ah = sz * 0.17f;
                dc->DrawLine(p1, D2D1::Point2F(p1.x - ah * 1.15f, p1.y - ah * 0.12f), br, sw);
                dc->DrawLine(p1, D2D1::Point2F(p1.x + ah * 0.08f, p1.y - ah * 1.10f), br, sw);
            }
        }
    }
}

void d2d_draw_close(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    float d = sz * 0.32f;
    float sw = std::max(1.3f, sz * 0.12f);
    dc->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), br, sw);
    dc->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), br, sw);
}

void d2d_draw_discord_mark(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float cx, float cy, float sz, uint32_t col, uint32_t eye_col) {
    if (!dc || !br) return;
    br->SetColor(argb_to_d2d(col));
    // Clean stylized Discord Clyde emblem (rounded body + curved ears + two bright eyes)
    float bw = sz * 0.44f;
    float bh = sz * 0.30f;
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx - bw, cy - bh, cx + bw, cy + bh), sz * 0.22f, sz * 0.22f),
        br);
    // Subtle lower cheeks
    float leg_w = sz * 0.24f;
    float leg_h = sz * 0.18f;
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx - bw * 0.94f, cy + bh * 0.28f, cx - bw * 0.94f + leg_w, cy + bh * 0.28f + leg_h), sz * 0.08f, sz * 0.08f),
        br);
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx + bw * 0.94f - leg_w, cy + bh * 0.28f, cx + bw * 0.94f, cy + bh * 0.28f + leg_h), sz * 0.08f, sz * 0.08f),
        br);
    // Two circular eyes
    br->SetColor(argb_to_d2d(eye_col));
    float er = sz * 0.095f;
    float ex = sz * 0.165f;
    float ey = cy + sz * 0.02f;
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - ex, ey), er, er), br);
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + ex, ey), er, er), br);
}

} // namespace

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
            out_w_dip = 312.0f;
            if (snap->members.empty()) {
                out_h_dip = 116.0f;
            } else {
                float rows_h = 0.0f;
                for (const auto& m : snap->members) {
                    bool expanded = (!m.is_self && !expanded_member_id_.empty() && m.user_id == expanded_member_id_);
                    rows_h += expanded ? 80.0f : 42.0f;
                }
                out_h_dip = std::clamp(44.0f + rows_h + 12.0f, 116.0f, 388.0f);
            }
            break;
        }
        case BubbleKind::Channels: {
            out_w_dip = 396.0f;
            out_h_dip = 356.0f;
            break;
        }
        case BubbleKind::ScreenShare: {
            out_w_dip = 348.0f;
            float base_h = 388.0f;
            if (ss_show_keybind_setup_ && !snap->bridge_connected) base_h += 82.0f;
            out_h_dip = base_h;
            break;
        }
        case BubbleKind::Volume: {
            out_w_dip = 300.0f;
            out_h_dip = (snap->rpc_connected || snap->bridge_connected) ? 264.0f : 134.0f;
            break;
        }
        case BubbleKind::Ping: {
            out_w_dip = 304.0f;
            out_h_dip = 240.0f;
            break;
        }
        case BubbleKind::Auth: {
            out_w_dip = 364.0f;
            if (!auth_tab_api_) {
                out_h_dip = auth_status_menu_open_ ? 408.0f : 268.0f;
            } else {
                float base_h = 312.0f;
                if (!auth_validation_err_.empty()) base_h += 20.0f;
                out_h_dip = base_h;
            }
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
    auto snap = hub_.snapshot();
    auth_tab_api_ = !(snap->oauth_logged_in || snap->bridge_connected);
    auth_status_menu_open_ = false;
    auth_client_id_ = cfg.rpc_client_id;
    auth_caret_ = auth_client_id_.size();
    auth_input_focused_ = auth_tab_api_;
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
    expanded_member_id_.clear();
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
    auth_status_menu_open_ = false;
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
        if (auth_tab_api_ && auth_input_focused_) {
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

float BubbleWindow::measure_text_width(const std::string& utf8, float size, bool bold, bool mono) const {
    if (!dwrite_ || utf8.empty()) return 0.0f;
    std::wstring ws = utf8_to_wide(utf8);
    ComPtr<IDWriteTextFormat> tf;
    if (FAILED(dwrite_->CreateTextFormat(
            mono ? L"Cascadia Mono" : L"Segoe UI",
            nullptr,
            bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            size,
            L"",
            &tf)) || !tf) {
        return static_cast<float>(utf8.size()) * size * 0.55f;
    }
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()), tf.Get(),
                                         2000.0f, size * 2.0f, &layout)) || !layout) {
        return static_cast<float>(utf8.size()) * size * 0.55f;
    }
    DWRITE_TEXT_METRICS tm{};
    if (SUCCEEDED(layout->GetMetrics(&tm))) {
        return tm.widthIncludingTrailingWhitespace;
    }
    return static_cast<float>(utf8.size()) * size * 0.55f;
}

void BubbleWindow::draw_slider(ID2D1DeviceContext* dc, float x, float y, float w, float h,
                               float norm_0_1, uint32_t fill_col, float peak_0_1,
                               bool show_center_detent) {
    norm_0_1 = std::clamp(norm_0_1, 0.0f, 1.0f);
    float track_h = 4.5f;
    float ty = y + (h - track_h) * 0.5f;
    float tr = track_h * 0.5f;

    brush_->SetColor(argb_to_d2d(0xFF3A3A3A));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, ty, x + w, ty + track_h), tr, tr), brush_.Get());

    if (show_center_detent && w > 12.0f) {
        float dx = x + w * 0.5f;
        float cy = y + h * 0.5f;
        brush_->SetColor(argb_to_d2d(0x4DFFFFFF));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(dx - 0.75f, cy - 5.0f, dx + 0.75f, cy + 5.0f), 0.75f, 0.75f), brush_.Get());
    }

    if (peak_0_1 > 0.01f) {
        float pw = w * std::clamp(peak_0_1, 0.0f, 1.0f);
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.green, 0x55)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, ty, x + pw, ty + track_h), tr, tr), brush_.Get());
    }

    if (norm_0_1 > 0.002f) {
        float fw = std::max(track_h, w * norm_0_1);
        brush_->SetColor(argb_to_d2d(fill_col));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, ty, x + fw, ty + track_h), tr, tr), brush_.Get());
    }

    float kx = x + w * norm_0_1;
    float ky = y + h * 0.5f;
    brush_->SetColor(argb_to_d2d(0xFFFFFFFF));
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky), 5.5f, 5.5f), brush_.Get());
    brush_->SetColor(argb_to_d2d(0xFF1D1D1D));
    dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky), 5.5f, 5.5f), brush_.Get(), 1.5f);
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

    // Outer glass bubble card (Overgrid Milanote Charcoal shell)
    const float pad = 1.0f;
    const float rad = 16.0f;
    D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
        D2D1::RectF(pad, pad, width_dip_ - pad, height_dip_ - pad), rad, rad);

    uint8_t bg_alpha = static_cast<uint8_t>(std::round(247.0f * ease));
    brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_surface, bg_alpha)));
    dc->FillRoundedRectangle(bg_rr, brush_.Get());

    // Subtle crisp glass border
    uint8_t brd_alpha = static_cast<uint8_t>(std::round(62.0f * ease));
    brush_->SetColor(argb_to_d2d(with_alpha(pal_.border_bubble, brd_alpha)));
    dc->DrawRoundedRectangle(bg_rr, brush_.Get(), 1.0f);

    // Subtle 1px inner top highlight line for crisp Overgrid glass depth
    uint8_t hi_alpha = static_cast<uint8_t>(std::round(18.0f * ease));
    brush_->SetColor(argb_to_d2d(with_alpha(0x00FFFFFF, hi_alpha)));
    dc->DrawLine(
        D2D1::Point2F(pad + rad, pad + 1.0f),
        D2D1::Point2F(width_dip_ - pad - rad, pad + 1.0f),
        brush_.Get(), 1.0f);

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
    int speaking_count = 0;
    for (const auto& m : snap.members) {
        if (m.speaking) ++speaking_count;
    }

    std::string hdr = snap.in_voice
        ? (snap.channel_name + " · " + std::to_string(snap.members.size()))
        : "Участники канала";
    float hdr_right = (speaking_count > 0) ? (w - 94.0f) : (w - 14.0f);
    draw_text(dc, hdr, D2D1::RectF(14.0f, 10.0f, hdr_right, 36.0f), 13.0f, true, false, pal_.text_primary);

    if (speaking_count > 0) {
        std::string spk_lbl = (speaking_count == 1)
            ? "1 говорит"
            : (std::to_string(speaking_count) + " говорят");
        draw_text(dc, spk_lbl, D2D1::RectF(w - 96.0f, 10.0f, w - 14.0f, 36.0f),
                  10.5f, true, false, pal_.green, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    // Subtle header bottom divider
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawLine(D2D1::Point2F(12.0f, 39.0f), D2D1::Point2F(w - 12.0f, 39.0f), brush_.Get(), 1.0f);

    const float list_top = 44.0f;
    const float list_h = h - list_top - 10.0f;
    dc->PushAxisAlignedClip(D2D1::RectF(8.0f, list_top, w - 8.0f, h - 8.0f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (snap.members.empty()) {
        std::string empty_msg = snap.in_voice ? "Нет данных об участниках" : "Подключитесь к голосовому каналу";
        draw_text(dc, empty_msg, D2D1::RectF(14.0f, list_top + 10.0f, w - 14.0f, list_top + 48.0f),
                  11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
        dc->PopAxisAlignedClip();
        return;
    }

    float content_h = 0.0f;
    for (const auto& m : snap.members) {
        bool expanded = (!m.is_self && !expanded_member_id_.empty() && m.user_id == expanded_member_id_);
        content_h += expanded ? 80.0f : 42.0f;
    }
    max_scroll_y_ = std::max(0.0f, content_h - list_h);
    scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

    auto draw_avatar = [&](const VoiceMember& m, float cx, float cy, float r) {
        auto av_bmp = hub_.avatars().get_or_fetch(m.avatar_url);
        if (av_bmp) {
            if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, av_bmp->cache_key, av_bmp->bgra.data(), av_bmp->width, av_bmp->height)) {
                if (cached->brush) {
                    float sx = (r * 2.0f) / static_cast<float>(av_bmp->width);
                    float sy = (r * 2.0f) / static_cast<float>(av_bmp->height);
                    cached->brush->SetTransform(
                        D2D1::Matrix3x2F::Scale(sx, sy) *
                        D2D1::Matrix3x2F::Translation(cx - r, cy - r));
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), cached->brush.Get());
                } else if (cached->bmp) {
                    dc->DrawBitmap(cached->bmp.Get(), D2D1::RectF(cx - r, cy - r, cx + r, cy + r));
                }
            }
        } else {
            brush_->SetColor(argb_to_d2d(pal_.accent));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
            std::string init = utf8_first_char(m.display_name);
            draw_text(dc, init, D2D1::RectF(cx - r, cy - r, cx + r, cy + r),
                      10.5f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        if (m.speaking) {
            brush_->SetColor(argb_to_d2d(pal_.green));
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.8f, r + 1.8f), brush_.Get(), 1.8f);
        }
    };

    float y = list_top - scroll_y_;
    for (const auto& m : snap.members) {
        bool expanded = (!m.is_self && !expanded_member_id_.empty() && m.user_id == expanded_member_id_);
        float stride = expanded ? 80.0f : 42.0f;
        float card_h = expanded ? 76.0f : 38.0f;
        if (y + stride < list_top - 4.0f || y > h) {
            y += stride;
            continue;
        }

        HitRect row_rc{ 10.0f, y, w - 20.0f, card_h };
        D2D1_RECT_F rrect = D2D1::RectF(row_rc.x, row_rc.y, row_rc.x + row_rc.w, row_rc.y + row_rc.h);

        if (m.is_self) {
            // Self row (non-expandable)
            uint32_t bg = m.speaking ? with_alpha(pal_.green, 0x1A) : pal_.bg_card;
            uint32_t brd = m.speaking ? pal_.green_border : pal_.border;
            brush_->SetColor(argb_to_d2d(bg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(rrect, 9.0f, 9.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(brd));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(rrect, 9.0f, 9.0f), brush_.Get(), 1.0f);

            float av_cx = row_rc.x + 20.0f;
            float av_cy = row_rc.y + 19.0f;
            draw_avatar(m, av_cx, av_cy, 12.0f);

            float right_x = row_rc.x + row_rc.w - 8.0f;
            bool is_deaf = (m.self_deaf || m.server_deaf);
            bool is_mute = (m.self_mute || m.server_mute);
            if (is_deaf) {
                d2d_draw_headphones(dc, brush_.Get(), right_x - 8.0f, av_cy, 13.0f, pal_.red, true);
                right_x -= 20.0f;
            } else if (is_mute) {
                d2d_draw_mic(dc, brush_.Get(), right_x - 8.0f, av_cy, 13.0f, pal_.red, true);
                right_x -= 20.0f;
            }
            if (m.streaming) {
                D2D1_RECT_F live_rc = D2D1::RectF(right_x - 34.0f, av_cy - 8.0f, right_x, av_cy + 8.0f);
                brush_->SetColor(argb_to_d2d(pal_.green_soft));
                dc->FillRoundedRectangle(D2D1::RoundedRect(live_rc, 4.0f, 4.0f), brush_.Get());
                brush_->SetColor(argb_to_d2d(pal_.green_border));
                dc->DrawRoundedRectangle(D2D1::RoundedRect(live_rc, 4.0f, 4.0f), brush_.Get(), 1.0f);
                draw_text(dc, "LIVE", live_rc, 8.5f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_CENTER);
                right_x -= 40.0f;
            }

            std::string name_line = m.display_name + " (Вы)";
            draw_text(dc, name_line, D2D1::RectF(row_rc.x + 40.0f, row_rc.y, right_x - 4.0f, row_rc.y + card_h),
                      11.5f, true, false, pal_.text_primary);
        } else if (!expanded) {
            // Other member — Collapsed compact row
            bool hov = row_rc.contains(hover_x_, hover_y_);
            uint32_t bg = m.speaking ? with_alpha(pal_.green, hov ? 0x24 : 0x16)
                                     : (hov ? pal_.bg_hover : pal_.bg_card);
            uint32_t brd = m.speaking ? pal_.green_border : (hov ? pal_.border_strong : pal_.border);
            brush_->SetColor(argb_to_d2d(bg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(rrect, 9.0f, 9.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(brd));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(rrect, 9.0f, 9.0f), brush_.Get(), 1.0f);

            float av_cx = row_rc.x + 20.0f;
            float av_cy = row_rc.y + 19.0f;
            draw_avatar(m, av_cx, av_cy, 12.0f);

            float disp_vol = (drag_kind_ == DragKind::MemberVol && drag_user_id_ == m.user_id)
                             ? drag_value_ : m.local_volume;
            int pct = static_cast<int>(std::round(disp_vol));
            std::string vol_txt = m.local_mute ? "OFF" : (std::to_string(pct) + "%");

            float right_x = row_rc.x + row_rc.w - 8.0f;
            draw_text(dc, vol_txt, D2D1::RectF(right_x - 36.0f, row_rc.y, right_x, row_rc.y + card_h),
                      10.0f, true, true, m.local_mute ? pal_.red : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
            right_x -= 40.0f;

            bool is_deaf = (m.self_deaf || m.server_deaf);
            bool is_mute = (m.self_mute || m.server_mute);
            if (is_deaf) {
                d2d_draw_headphones(dc, brush_.Get(), right_x - 7.0f, av_cy, 12.5f, pal_.red, true);
                right_x -= 18.0f;
            } else if (is_mute) {
                d2d_draw_mic(dc, brush_.Get(), right_x - 7.0f, av_cy, 12.5f, pal_.red, true);
                right_x -= 18.0f;
            }
            if (m.streaming) {
                D2D1_RECT_F live_rc = D2D1::RectF(right_x - 32.0f, av_cy - 8.0f, right_x, av_cy + 8.0f);
                brush_->SetColor(argb_to_d2d(pal_.green_soft));
                dc->FillRoundedRectangle(D2D1::RoundedRect(live_rc, 4.0f, 4.0f), brush_.Get());
                brush_->SetColor(argb_to_d2d(pal_.green_border));
                dc->DrawRoundedRectangle(D2D1::RoundedRect(live_rc, 4.0f, 4.0f), brush_.Get(), 1.0f);
                draw_text(dc, "LIVE", live_rc, 8.5f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_CENTER);
                right_x -= 38.0f;
            }

            draw_text(dc, m.display_name, D2D1::RectF(row_rc.x + 40.0f, row_rc.y, right_x - 4.0f, row_rc.y + card_h),
                      11.5f, true, false, m.local_mute ? pal_.text_muted : pal_.text_primary);

            std::string uid = m.user_id;
            actions_.push_back({ row_rc, [this, uid] {
                expanded_member_id_ = uid;
                float nw = width_dip_, nh = height_dip_;
                compute_bubble_size(nw, nh);
                position_window(nw, nh);
                render();
            }});
        } else {
            // Other member — Expanded accordion card with local mute & 0..200% slider
            brush_->SetColor(argb_to_d2d(pal_.bg_header));
            dc->FillRoundedRectangle(D2D1::RoundedRect(rrect, 10.0f, 10.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(m.speaking ? pal_.green_border : pal_.border_strong));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(rrect, 10.0f, 10.0f), brush_.Get(), 1.0f);

            HitRect top_rc{ row_rc.x, row_rc.y, row_rc.w, 38.0f };
            float av_cx = row_rc.x + 20.0f;
            float av_cy = row_rc.y + 19.0f;
            draw_avatar(m, av_cx, av_cy, 12.0f);

            float disp_vol = (drag_kind_ == DragKind::MemberVol && drag_user_id_ == m.user_id)
                             ? drag_value_ : m.local_volume;
            int pct = static_cast<int>(std::round(disp_vol));
            std::string pill_txt = m.local_mute ? "MUTE" : (std::to_string(pct) + "%");

            float right_x = row_rc.x + row_rc.w - 8.0f;
            D2D1_RECT_F pill_rc = D2D1::RectF(right_x - 42.0f, av_cy - 9.0f, right_x, av_cy + 9.0f);
            brush_->SetColor(argb_to_d2d(m.local_mute ? pal_.red_soft : pal_.accent_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(pill_rc, 5.0f, 5.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(m.local_mute ? pal_.red_border : pal_.accent_border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(pill_rc, 5.0f, 5.0f), brush_.Get(), 1.0f);
            draw_text(dc, pill_txt, pill_rc, 9.5f, true, true,
                      m.local_mute ? pal_.red : pal_.accent_text, DWRITE_TEXT_ALIGNMENT_CENTER);
            right_x -= 48.0f;

            bool is_deaf = (m.self_deaf || m.server_deaf);
            bool is_mute = (m.self_mute || m.server_mute);
            if (is_deaf) {
                d2d_draw_headphones(dc, brush_.Get(), right_x - 7.0f, av_cy, 12.5f, pal_.red, true);
                right_x -= 18.0f;
            } else if (is_mute) {
                d2d_draw_mic(dc, brush_.Get(), right_x - 7.0f, av_cy, 12.5f, pal_.red, true);
                right_x -= 18.0f;
            }
            if (m.streaming) {
                D2D1_RECT_F live_rc = D2D1::RectF(right_x - 32.0f, av_cy - 8.0f, right_x, av_cy + 8.0f);
                brush_->SetColor(argb_to_d2d(pal_.green_soft));
                dc->FillRoundedRectangle(D2D1::RoundedRect(live_rc, 4.0f, 4.0f), brush_.Get());
                draw_text(dc, "LIVE", live_rc, 8.5f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_CENTER);
                right_x -= 38.0f;
            }

            draw_text(dc, m.display_name, D2D1::RectF(row_rc.x + 40.0f, row_rc.y, right_x - 4.0f, row_rc.y + 38.0f),
                      11.5f, true, false, pal_.text_primary);

            actions_.push_back({ top_rc, [this] {
                expanded_member_id_.clear();
                float nw = width_dip_, nh = height_dip_;
                compute_bubble_size(nw, nh);
                position_window(nw, nh);
                render();
            }});

            // Bottom line: Mute/Unmute pill + 0..200% volume slider with 100% center detent
            HitRect mute_btn{ row_rc.x + 10.0f, row_rc.y + 44.0f, 42.0f, 22.0f };
            bool mhov = mute_btn.contains(hover_x_, hover_y_);
            uint32_t mbg = m.local_mute
                ? (mhov ? pal_.red_dark : pal_.red_soft)
                : (mhov ? pal_.bg_hover : pal_.bg_elevated);
            uint32_t mbrd = m.local_mute ? pal_.red_border : pal_.border;
            brush_->SetColor(argb_to_d2d(mbg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(mute_btn.x, mute_btn.y, mute_btn.x + mute_btn.w, mute_btn.y + mute_btn.h), 6.0f, 6.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(mbrd));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(mute_btn.x, mute_btn.y, mute_btn.x + mute_btn.w, mute_btn.y + mute_btn.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
            draw_text(dc, m.local_mute ? "Вкл" : "Мут",
                      D2D1::RectF(mute_btn.x, mute_btn.y, mute_btn.x + mute_btn.w, mute_btn.y + mute_btn.h),
                      10.0f, true, false,
                      m.local_mute ? (mhov ? 0xFFFFFFFF : pal_.red) : pal_.text_primary,
                      DWRITE_TEXT_ALIGNMENT_CENTER);

            std::string uid = m.user_id;
            float cur_vol = disp_vol;
            bool cur_lm = m.local_mute;
            actions_.push_back({ mute_btn, [this, uid, cur_vol, cur_lm] {
                hub_.set_member_volume(uid, cur_vol, !cur_lm);
            }});

            HitRect trk{ row_rc.x + 60.0f, row_rc.y + 44.0f, row_rc.w - 72.0f, 22.0f };
            draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_vol / 200.0f,
                        m.local_mute ? pal_.text_muted : pal_.accent, 0.0f, true);
            sliders_.push_back({ DragKind::MemberVol, uid, trk, 0.0f, 200.0f });
        }

        y += stride;
    }

    dc->PopAxisAlignedClip();
}

void BubbleWindow::render_channels(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h, const D2D1::Matrix3x2F& base_mat) {
    if (!snap.rpc_connected && !snap.bridge_connected) {
        // Clean centered state card
        D2D1_RECT_F card = D2D1::RectF(18.0f, 28.0f, w - 18.0f, h - 28.0f);
        brush_->SetColor(argb_to_d2d(pal_.bg_card));
        dc->FillRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), brush_.Get(), 1.0f);

        float cx = w * 0.5f;
        float cy = card.top + 64.0f;
        brush_->SetColor(argb_to_d2d(pal_.accent_soft));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 28.0f, 28.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.accent_border));
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 28.0f, 28.0f), brush_.Get(), 1.0f);
        d2d_draw_discord_mark(dc, brush_.Get(), cx, cy, 30.0f, pal_.accent, pal_.bg_card);

        draw_text(dc, "Голосовые каналы",
                  D2D1::RectF(card.left + 16.0f, cy + 38.0f, card.right - 16.0f, cy + 62.0f),
                  14.0f, true, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);

        std::string msg = snap.oauth_logged_in
            ? (!snap.error_text.empty() ? ("Discord IPC: " + snap.error_text)
                                        : "Нет подключения к локальному Discord.\nУбедитесь, что Discord запущен и выданы права RPC.")
            : "Войдите в аккаунт Discord,\nчтобы просматривать серверы и каналы.";
        draw_text(dc, msg,
                  D2D1::RectF(card.left + 20.0f, cy + 66.0f, card.right - 20.0f, cy + 124.0f),
                  11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

        HitRect setup_btn{ cx - 104.0f, card.bottom - 52.0f, 208.0f, 34.0f };
        bool hov = setup_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(hov ? pal_.accent_hover : pal_.accent));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(setup_btn.x, setup_btn.y, setup_btn.x + setup_btn.w, setup_btn.y + setup_btn.h), 8.0f, 8.0f), brush_.Get());
        draw_text(dc, snap.oauth_logged_in ? "Аккаунт Discord..." : "Войти через Discord",
                  D2D1::RectF(setup_btn.x, setup_btn.y, setup_btn.x + setup_btn.w, setup_btn.y + setup_btn.h),
                  12.0f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ setup_btn, [this] {
            open_auth(anchor_, pal_);
        }});
        return;
    }

    const GuildInfo* active_guild = nullptr;
    for (const auto& g : snap.guilds) {
        if (g.id == snap.selected_guild_id) { active_guild = &g; break; }
    }
    if (!active_guild && !snap.guilds.empty()) active_guild = &snap.guilds.front();

    // Helper: crisp cached 5-point vector star (zero per-frame geometry allocations)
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

    // 1. Left 56px Server Icon Rail
    const float rail_x = 6.0f;
    const float rail_y = 6.0f;
    const float rail_w = 50.0f;
    const float rail_h = h - 12.0f;
    D2D1_RECT_F rail_rc = D2D1::RectF(rail_x, rail_y, rail_x + rail_w, rail_y + rail_h);
    brush_->SetColor(argb_to_d2d(pal_.bg_rail));
    dc->FillRoundedRectangle(D2D1::RoundedRect(rail_rc, 12.0f, 12.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(rail_rc, 12.0f, 12.0f), brush_.Get(), 1.0f);

    size_t fav_count = 0;
    for (const auto& g : snap.guilds) {
        if (g.is_favorite) ++fav_count;
    }
    bool has_fav_divider = (fav_count > 0 && fav_count < snap.guilds.size());

    dc->PushAxisAlignedClip(D2D1::RectF(rail_x + 1.0f, rail_y + 4.0f, rail_x + rail_w - 1.0f, rail_y + rail_h - 4.0f),
                            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    {
        const float g_row_h = 44.0f;
        const float inner_top = rail_y + 6.0f;
        const float inner_h = rail_h - 12.0f;
        float g_content_h = static_cast<float>(snap.guilds.size()) * g_row_h + (has_fav_divider ? 10.0f : 0.0f);
        max_guild_scroll_y_ = std::max(0.0f, g_content_h - inner_h);
        guild_scroll_y_ = std::clamp(guild_scroll_y_, 0.0f, max_guild_scroll_y_);

        const float tile_sz = 36.0f;
        const float tile_x = rail_x + (rail_w - tile_sz) * 0.5f;
        float gy = inner_top - guild_scroll_y_;

        for (size_t idx = 0; idx < snap.guilds.size(); ++idx) {
            if (has_fav_divider && idx == fav_count) {
                float dy = gy + 4.0f;
                if (dy >= rail_y && dy <= rail_y + rail_h) {
                    float cx = rail_x + rail_w * 0.5f;
                    brush_->SetColor(argb_to_d2d(pal_.border_strong));
                    dc->DrawLine(D2D1::Point2F(cx - 12.0f, dy), D2D1::Point2F(cx + 12.0f, dy), brush_.Get(), 1.5f);
                }
                gy += 10.0f;
            }
            const auto& g = snap.guilds[idx];
            if (gy + g_row_h < rail_y - 4.0f || gy > rail_y + rail_h + 4.0f) {
                gy += g_row_h;
                continue;
            }

            bool selected = (active_guild && g.id == active_guild->id);
            bool in_this_guild = (snap.in_voice && snap.guild_id == g.id);
            HitRect tile_rc{ tile_x, gy + 4.0f, tile_sz, tile_sz };
            bool hov = tile_rc.contains(hover_x_, hover_y_);

            // Left edge active pill indicator
            if (selected) {
                brush_->SetColor(argb_to_d2d(0xFFFFFFFF));
                dc->FillRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(rail_x + 1.5f, tile_rc.y + 8.0f, rail_x + 4.5f, tile_rc.y + 28.0f), 1.5f, 1.5f), brush_.Get());
            } else if (hov) {
                brush_->SetColor(argb_to_d2d(0xAAFFFFFF));
                dc->FillRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(rail_x + 1.5f, tile_rc.y + 13.0f, rail_x + 4.5f, tile_rc.y + 23.0f), 1.5f, 1.5f), brush_.Get());
            }

            float rad = (selected || hov) ? 11.0f : 18.0f;
            D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(
                D2D1::RectF(tile_rc.x, tile_rc.y, tile_rc.x + tile_rc.w, tile_rc.y + tile_rc.h), rad, rad);

            auto icon_bmp = !g.icon_url.empty() ? hub_.avatars().get_or_fetch(g.icon_url) : nullptr;
            bool drew_icon = false;
            if (icon_bmp) {
                if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, icon_bmp->cache_key, icon_bmp->bgra.data(), icon_bmp->width, icon_bmp->height)) {
                    if (cached->brush) {
                        float sx = tile_sz / static_cast<float>(icon_bmp->width);
                        float sy = tile_sz / static_cast<float>(icon_bmp->height);
                        cached->brush->SetTransform(
                            D2D1::Matrix3x2F::Scale(sx, sy) *
                            D2D1::Matrix3x2F::Translation(tile_rc.x, tile_rc.y));
                        dc->FillRoundedRectangle(trr, cached->brush.Get());
                        drew_icon = true;
                    }
                }
            }
            if (!drew_icon) {
                brush_->SetColor(argb_to_d2d(selected ? pal_.accent : (hov ? pal_.bg_hover : pal_.bg_elevated)));
                dc->FillRoundedRectangle(trr, brush_.Get());
                std::string mono_str = make_guild_monogram(g.name);
                draw_text(dc, mono_str,
                          D2D1::RectF(tile_rc.x, tile_rc.y, tile_rc.x + tile_rc.w, tile_rc.y + tile_rc.h),
                          12.0f, true, false, selected ? 0xFFFFFFFF : pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            // Tiny gold star badge at top-right if favorite
            if (g.is_favorite) {
                float sx = tile_rc.x + tile_rc.w - 2.0f;
                float sy = tile_rc.y + 2.5f;
                brush_->SetColor(argb_to_d2d(pal_.bg_rail));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), 5.6f, 5.6f), brush_.Get());
                draw_star(sx, sy, 4.3f, true, pal_.amber);
            }

            // Small green in-voice dot at bottom-right
            if (in_this_guild) {
                float vx = tile_rc.x + tile_rc.w - 2.5f;
                float vy = tile_rc.y + tile_rc.h - 2.5f;
                brush_->SetColor(argb_to_d2d(pal_.bg_rail));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(vx, vy), 5.5f, 5.5f), brush_.Get());
                brush_->SetColor(argb_to_d2d(pal_.green));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(vx, vy), 4.0f, 4.0f), brush_.Get());
            }

            std::string gid = g.id;
            actions_.push_back({ tile_rc, [this, gid] {
                scroll_y_ = 0.0f;
                hub_.request_guild_channels(gid);
            }});
            gy += g_row_h;
        }
    }
    dc->PopAxisAlignedClip();

    // 2. Right Wide Channel Panel
    const float panel_x = 64.0f;
    const float panel_w = w - 74.0f;

    // Server Header (y = 10, h = 32)
    float right_limit = panel_x + panel_w;
    if (snap.in_voice) {
        HitRect disc{ panel_x + panel_w - 58.0f, 14.0f, 58.0f, 24.0f };
        bool hov = disc.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(hov ? pal_.red_dark : pal_.red_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(disc.x, disc.y, disc.x + disc.w, disc.y + disc.h), 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.red_border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(disc.x, disc.y, disc.x + disc.w, disc.y + disc.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
        draw_text(dc, "Выйти", D2D1::RectF(disc.x, disc.y, disc.x + disc.w, disc.y + disc.h),
                  10.5f, true, false, hov ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ disc, [this] {
            hub_.disconnect_voice();
            hide(false);
        }});
        right_limit = disc.x - 6.0f;
    }

    if (active_guild) {
        float star_sz = 24.0f;
        float max_name_w = std::max(40.0f, (right_limit - panel_x) - star_sz - 4.0f);
        float measured_w = measure_text_width(active_guild->name, 13.0f, true, false);
        float name_w = std::min(max_name_w, measured_w + 4.0f);

        draw_text(dc, active_guild->name, D2D1::RectF(panel_x, 10.0f, panel_x + name_w, 42.0f),
                  13.0f, true, false, pal_.text_primary);

        HitRect star_btn{ panel_x + name_w + 2.0f, 14.0f, star_sz, star_sz };
        bool shov = star_btn.contains(hover_x_, hover_y_);
        if (shov) {
            brush_->SetColor(argb_to_d2d(pal_.bg_hover));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(star_btn.x, star_btn.y, star_btn.x + star_btn.w, star_btn.y + star_btn.h), 6.0f, 6.0f), brush_.Get());
        }
        uint32_t scol = active_guild->is_favorite ? pal_.amber : (shov ? pal_.text_primary : pal_.text_muted);
        draw_star(star_btn.x + star_btn.w * 0.5f, star_btn.y + star_btn.h * 0.5f, 6.2f, active_guild->is_favorite, scol);

        std::string fav_gid = active_guild->id;
        actions_.push_back({ star_btn, [this, fav_gid] {
            hub_.toggle_favorite_guild(fav_gid);
        }});
    } else {
        draw_text(dc, "Голосовые каналы", D2D1::RectF(panel_x, 10.0f, right_limit, 42.0f),
                  13.0f, true, false, pal_.text_primary);
    }

    // Header bottom divider
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawLine(D2D1::Point2F(panel_x, 43.0f), D2D1::Point2F(panel_x + panel_w, 43.0f), brush_.Get(), 1.0f);

    // Scrollable Rich Channel Cards
    const float list_top = 48.0f;
    const float list_bot = h - 10.0f;
    const float list_h = list_bot - list_top;
    dc->PushAxisAlignedClip(D2D1::RectF(panel_x - 2.0f, list_top, panel_x + panel_w + 2.0f, list_bot),
                            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (!active_guild) {
        draw_text(dc, "Нет доступных серверов",
                  D2D1::RectF(panel_x + 4.0f, list_top + 20.0f, panel_x + panel_w - 4.0f, list_top + 52.0f),
                  11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else if (!active_guild->channels_loaded && active_guild->voice_channels.empty()) {
        draw_text(dc, "Загрузка каналов...",
                  D2D1::RectF(panel_x + 4.0f, list_top + 20.0f, panel_x + panel_w - 4.0f, list_top + 52.0f),
                  11.5f, false, false, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else if (active_guild->voice_channels.empty()) {
        draw_text(dc, "Нет голосовых каналов",
                  D2D1::RectF(panel_x + 4.0f, list_top + 20.0f, panel_x + panel_w - 4.0f, list_top + 52.0f),
                  11.5f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        max_scroll_y_ = 0.0f;
    } else {
        float content_h = 0.0f;
        for (const auto& ch : active_guild->voice_channels) {
            bool current = (snap.in_voice && snap.channel_id == ch.id);
            float card_h = current ? (!snap.members.empty() ? 62.0f : 40.0f) : 38.0f;
            content_h += card_h + 6.0f;
        }
        max_scroll_y_ = std::max(0.0f, content_h - list_h);
        scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

        float y = list_top - scroll_y_;
        for (const auto& ch : active_guild->voice_channels) {
            bool current = (snap.in_voice && snap.channel_id == ch.id);
            bool show_members_strip = current && !snap.members.empty();
            float card_h = current ? (show_members_strip ? 62.0f : 40.0f) : 38.0f;
            float stride = card_h + 6.0f;
            if (y + stride < list_top - 4.0f || y > list_bot + 4.0f) {
                y += stride;
                continue;
            }

            HitRect rc{ panel_x, y, panel_w, card_h };
            bool hov = rc.contains(hover_x_, hover_y_);
            D2D1_RECT_F rrect = D2D1::RectF(rc.x, rc.y, rc.x + rc.w, rc.y + rc.h);

            if (current) {
                brush_->SetColor(argb_to_d2d(with_alpha(pal_.green, hov ? 0x2A : 0x1F)));
                dc->FillRoundedRectangle(D2D1::RoundedRect(rrect, 10.0f, 10.0f), brush_.Get());
                brush_->SetColor(argb_to_d2d(pal_.green_border));
                dc->DrawRoundedRectangle(D2D1::RoundedRect(rrect, 10.0f, 10.0f), brush_.Get(), 1.0f);

                float line1_cy = show_members_strip ? (rc.y + 17.0f) : (rc.y + card_h * 0.5f);
                d2d_draw_speaker_sm(dc, brush_.Get(), rc.x + 16.0f, line1_cy, 13.0f, pal_.green);

                int online_cnt = std::max<int>(ch.user_count, static_cast<int>(snap.members.size()));
                std::string online_lbl = std::to_string(online_cnt) + " онлайн";
                draw_text(dc, online_lbl, D2D1::RectF(rc.x + rc.w - 76.0f, line1_cy - 10.0f, rc.x + rc.w - 10.0f, line1_cy + 10.0f),
                          10.0f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_TRAILING);

                draw_text(dc, ch.name, D2D1::RectF(rc.x + 28.0f, line1_cy - 10.0f, rc.x + rc.w - 80.0f, line1_cy + 10.0f),
                          11.5f, true, false, pal_.green);

                if (show_members_strip) {
                    const float av_r = 8.5f;
                    const float av_cy = rc.y + 44.0f;
                    size_t shown = std::min<size_t>(snap.members.size(), 5);
                    float av_cx = rc.x + 19.0f;
                    for (size_t mi = 0; mi < shown; ++mi) {
                        const auto& mem = snap.members[mi];
                        // Dark separation ring
                        brush_->SetColor(argb_to_d2d(pal_.bg_surface));
                        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r + 1.5f, av_r + 1.5f), brush_.Get());

                        auto av_bmp = hub_.avatars().get_or_fetch(mem.avatar_url);
                        bool drew = false;
                        if (av_bmp) {
                            if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, av_bmp->cache_key, av_bmp->bgra.data(), av_bmp->width, av_bmp->height)) {
                                if (cached->brush) {
                                    float sx = (av_r * 2.0f) / static_cast<float>(av_bmp->width);
                                    float sy = (av_r * 2.0f) / static_cast<float>(av_bmp->height);
                                    cached->brush->SetTransform(
                                        D2D1::Matrix3x2F::Scale(sx, sy) *
                                        D2D1::Matrix3x2F::Translation(av_cx - av_r, av_cy - av_r));
                                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r, av_r), cached->brush.Get());
                                    drew = true;
                                }
                            }
                        }
                        if (!drew) {
                            brush_->SetColor(argb_to_d2d(pal_.accent));
                            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r, av_r), brush_.Get());
                            std::string ini = utf8_first_char(mem.display_name);
                            draw_text(dc, ini, D2D1::RectF(av_cx - av_r, av_cy - av_r, av_cx + av_r, av_cy + av_r),
                                      8.5f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
                        }
                        if (mem.speaking) {
                            brush_->SetColor(argb_to_d2d(pal_.green));
                            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r + 0.8f, av_r + 0.8f), brush_.Get(), 1.4f);
                        }
                        av_cx += 14.0f;
                    }
                    std::string sub_lbl = (snap.members.size() > 5)
                        ? ("+" + std::to_string(snap.members.size() - 5) + " · Вы здесь")
                        : "Вы здесь";
                    draw_text(dc, sub_lbl, D2D1::RectF(av_cx + 4.0f, av_cy - 9.0f, rc.x + rc.w - 10.0f, av_cy + 9.0f),
                              10.0f, false, false, pal_.text_muted);
                }
            } else {
                brush_->SetColor(argb_to_d2d(hov ? pal_.bg_hover : pal_.bg_card));
                dc->FillRoundedRectangle(D2D1::RoundedRect(rrect, 10.0f, 10.0f), brush_.Get());
                brush_->SetColor(argb_to_d2d(hov ? pal_.border_strong : pal_.border));
                dc->DrawRoundedRectangle(D2D1::RoundedRect(rrect, 10.0f, 10.0f), brush_.Get(), 1.0f);

                float cy = rc.y + card_h * 0.5f;
                d2d_draw_speaker_sm(dc, brush_.Get(), rc.x + 16.0f, cy, 13.0f, pal_.text_secondary);

                bool is_full = (ch.user_limit > 0 && ch.user_count >= ch.user_limit);
                bool has_users = (ch.user_count > 0);
                float badge_left = rc.x + rc.w - 10.0f;

                if (is_full) {
                    std::string cnt = std::to_string(ch.user_count) + "/" + std::to_string(ch.user_limit) + " FULL";
                    float bw = 66.0f;
                    D2D1_RECT_F brc = D2D1::RectF(rc.x + rc.w - bw - 8.0f, cy - 10.0f, rc.x + rc.w - 8.0f, cy + 10.0f);
                    brush_->SetColor(argb_to_d2d(pal_.amber_soft));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(brc, 6.0f, 6.0f), brush_.Get());
                    draw_text(dc, cnt, brc, 9.2f, true, true, pal_.amber, DWRITE_TEXT_ALIGNMENT_CENTER);
                    badge_left = brc.left - 6.0f;
                } else if (has_users) {
                    std::string cnt = std::to_string(ch.user_count);
                    if (ch.user_limit > 0) cnt += "/" + std::to_string(ch.user_limit);
                    float bw = (ch.user_limit > 0 || ch.user_count >= 10) ? 46.0f : 34.0f;
                    D2D1_RECT_F brc = D2D1::RectF(rc.x + rc.w - bw - 8.0f, cy - 10.0f, rc.x + rc.w - 8.0f, cy + 10.0f);
                    brush_->SetColor(argb_to_d2d(pal_.green_soft));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(brc, 6.0f, 6.0f), brush_.Get());
                    brush_->SetColor(argb_to_d2d(pal_.green));
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(brc.left + 8.0f, cy), 2.4f, 2.4f), brush_.Get());
                    draw_text(dc, cnt, D2D1::RectF(brc.left + 12.0f, brc.top, brc.right - 3.0f, brc.bottom),
                              9.8f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_CENTER);
                    badge_left = brc.left - 6.0f;
                } else {
                    std::string cnt = (ch.user_limit > 0) ? ("0/" + std::to_string(ch.user_limit)) : "0";
                    float bw = (ch.user_limit > 0) ? 36.0f : 22.0f;
                    D2D1_RECT_F brc = D2D1::RectF(rc.x + rc.w - bw - 8.0f, cy - 10.0f, rc.x + rc.w - 8.0f, cy + 10.0f);
                    draw_text(dc, cnt, brc, 9.8f, false, true, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
                    badge_left = brc.left - 6.0f;
                }

                draw_text(dc, ch.name, D2D1::RectF(rc.x + 28.0f, rc.y, badge_left, rc.y + card_h),
                          11.5f, false, false, pal_.text_primary);
            }

            std::string cid = ch.id;
            actions_.push_back({ rc, [this, cid, current] {
                if (!current) hub_.select_voice_channel(cid);
                hide(false);
            }});
            y += stride;
        }
    }

    dc->PopAxisAlignedClip();
}

void BubbleWindow::render_screenshare(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    // Header (y = 10, h = 26)
    draw_text(dc, "Стрим экрана", D2D1::RectF(14.0f, 10.0f, 118.0f, 36.0f), 13.0f, true, false, pal_.text_primary);

    std::string kb_lbl = UiaScreenShare::format_keybind(snap.stream_keybind_vk, snap.stream_keybind_mods);
    if (snap.streaming) {
        D2D1_RECT_F live_rc = D2D1::RectF(116.0f, 14.0f, 158.0f, 32.0f);
        brush_->SetColor(argb_to_d2d(pal_.green_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(live_rc, 5.0f, 5.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.green_border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(live_rc, 5.0f, 5.0f), brush_.Get(), 1.0f);
        draw_text(dc, "LIVE", live_rc, 9.0f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        std::string mode_lbl = snap.bridge_connected ? "BRIDGE"
                             : (snap.stream_keybind_enabled ? ("HOTKEY " + kb_lbl) : "UI");
        uint32_t mode_col = snap.bridge_connected ? pal_.green
                          : (snap.stream_keybind_enabled ? pal_.accent_text : pal_.amber);
        float pill_w = snap.stream_keybind_enabled ? 88.0f : (snap.bridge_connected ? 56.0f : 36.0f);
        HitRect mode_rc{ 116.0f, 13.0f, pill_w, 20.0f };
        bool mhov = !snap.bridge_connected && mode_rc.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(with_alpha(mode_col, mhov ? 0x42 : 0x26)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(mode_rc.x, mode_rc.y, mode_rc.x + mode_rc.w, mode_rc.y + mode_rc.h), 6.0f, 6.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(with_alpha(mode_col, 0x55)));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(mode_rc.x, mode_rc.y, mode_rc.x + mode_rc.w, mode_rc.y + mode_rc.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
        draw_text(dc, mode_lbl, D2D1::RectF(mode_rc.x, mode_rc.y, mode_rc.x + mode_rc.w, mode_rc.y + mode_rc.h),
                  9.0f, true, true, mode_col, DWRITE_TEXT_ALIGNMENT_CENTER);
        if (!snap.bridge_connected) {
            actions_.push_back({ mode_rc, [this] {
                ss_show_keybind_setup_ = !ss_show_keybind_setup_;
                float nw = width_dip_, nh = height_dip_;
                compute_bubble_size(nw, nh);
                position_window(nw, nh);
                render();
            }});
        }
    }

    // Header right action: Stop when streaming, Quick when idle
    bool immediate_hide = !snap.bridge_connected;
    if (snap.streaming) {
        HitRect stop_rc{ w - 68.0f, 11.0f, 56.0f, 24.0f };
        bool shov = stop_rc.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(shov ? pal_.red_dark : pal_.red_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(stop_rc.x, stop_rc.y, stop_rc.x + stop_rc.w, stop_rc.y + stop_rc.h), 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.red_border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(stop_rc.x, stop_rc.y, stop_rc.x + stop_rc.w, stop_rc.y + stop_rc.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
        draw_text(dc, "Стоп", D2D1::RectF(stop_rc.x, stop_rc.y, stop_rc.x + stop_rc.w, stop_rc.y + stop_rc.h),
                  10.5f, true, false, shov ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ stop_rc, [this, immediate_hide] {
            hide(immediate_hide);
            hub_.stop_screen_share();
        }});
    } else {
        HitRect qbtn{ w - 86.0f, 11.0f, 74.0f, 24.0f };
        bool qhov = qbtn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(qhov ? pal_.accent : pal_.accent_soft));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(qbtn.x, qbtn.y, qbtn.x + qbtn.w, qbtn.y + qbtn.h), 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.accent_border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(qbtn.x, qbtn.y, qbtn.x + qbtn.w, qbtn.y + qbtn.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
        draw_text(dc, "⚡ Быстро", D2D1::RectF(qbtn.x, qbtn.y, qbtn.x + qbtn.w, qbtn.y + qbtn.h),
                  10.2f, true, false, qhov ? 0xFFFFFFFF : pal_.accent_text, DWRITE_TEXT_ALIGNMENT_CENTER);
        bool use_quick = snap.bridge_connected || snap.stream_keybind_enabled;
        actions_.push_back({ qbtn, [this, immediate_hide, use_quick] {
            hide(immediate_hide);
            if (use_quick) hub_.quick_toggle_screen_share();
            else hub_.open_discord_stream_picker();
        }});
    }

    // Segmented Tabs + Refresh (y = 42, h = 28)
    float top = 42.0f;
    const float seg_w = w - 60.0f;
    D2D1_RECT_F seg_rc = D2D1::RectF(12.0f, top, 12.0f + seg_w, top + 28.0f);
    brush_->SetColor(argb_to_d2d(pal_.bg_input));
    dc->FillRoundedRectangle(D2D1::RoundedRect(seg_rc, 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(seg_rc, 8.0f, 8.0f), brush_.Get(), 1.0f);

    const float tab_inset = 2.5f;
    const float tab_w = (seg_w - tab_inset * 2.0f - 2.0f) * 0.5f;
    HitRect tab_mon{ seg_rc.left + tab_inset, top + tab_inset, tab_w, 28.0f - tab_inset * 2.0f };
    HitRect tab_app{ tab_mon.x + tab_w + 2.0f, top + tab_inset, tab_w, 28.0f - tab_inset * 2.0f };
    bool tm_hov = tab_mon.contains(hover_x_, hover_y_);
    bool ta_hov = tab_app.contains(hover_x_, hover_y_);

    if (!ss_show_apps_) {
        brush_->SetColor(argb_to_d2d(pal_.accent));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_mon.x, tab_mon.y, tab_mon.x + tab_mon.w, tab_mon.y + tab_mon.h), 6.0f, 6.0f), brush_.Get());
    } else if (tm_hov) {
        brush_->SetColor(argb_to_d2d(pal_.bg_hover));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_mon.x, tab_mon.y, tab_mon.x + tab_mon.w, tab_mon.y + tab_mon.h), 6.0f, 6.0f), brush_.Get());
    }
    draw_text(dc, "Экраны", D2D1::RectF(tab_mon.x, tab_mon.y, tab_mon.x + tab_mon.w, tab_mon.y + tab_mon.h),
              11.0f, !ss_show_apps_, false, !ss_show_apps_ ? 0xFFFFFFFF : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ tab_mon, [this] { ss_show_apps_ = false; scroll_y_ = 0.0f; render(); }});

    if (ss_show_apps_) {
        brush_->SetColor(argb_to_d2d(pal_.accent));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_app.x, tab_app.y, tab_app.x + tab_app.w, tab_app.y + tab_app.h), 6.0f, 6.0f), brush_.Get());
    } else if (ta_hov) {
        brush_->SetColor(argb_to_d2d(pal_.bg_hover));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_app.x, tab_app.y, tab_app.x + tab_app.w, tab_app.y + tab_app.h), 6.0f, 6.0f), brush_.Get());
    }
    draw_text(dc, "Окна", D2D1::RectF(tab_app.x, tab_app.y, tab_app.x + tab_app.w, tab_app.y + tab_app.h),
              11.0f, ss_show_apps_, false, ss_show_apps_ ? 0xFFFFFFFF : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ tab_app, [this] { ss_show_apps_ = true; scroll_y_ = 0.0f; render(); }});

    // Square vector Refresh button (28x28)
    HitRect ref_btn{ w - 40.0f, top, 28.0f, 28.0f };
    bool rhov = ref_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(rhov ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(ref_btn.x, ref_btn.y, ref_btn.x + ref_btn.w, ref_btn.y + ref_btn.h), 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(rhov ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(ref_btn.x, ref_btn.y, ref_btn.x + ref_btn.w, ref_btn.y + ref_btn.h), 8.0f, 8.0f), brush_.Get(), 1.0f);
    d2d_draw_refresh(dc, brush_.Get(), ref_btn.x + 14.0f, ref_btn.y + 14.0f, 14.0f,
                     rhov ? pal_.text_primary : pal_.text_secondary);
    actions_.push_back({ ref_btn, [this] {
        refresh_capture_sources();
        render();
    }});

    top += 36.0f;

    // Optional F19 Keybind Setup Drawer (vanilla Discord)
    if (ss_show_keybind_setup_ && !snap.bridge_connected) {
        D2D1_RECT_F box = D2D1::RectF(12.0f, top, w - 12.0f, top + 74.0f);
        brush_->SetColor(argb_to_d2d(pal_.bg_card));
        dc->FillRoundedRectangle(D2D1::RoundedRect(box, 10.0f, 10.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 10.0f, 10.0f), brush_.Get(), 1.0f);

        draw_text(dc, "В Discord: Настройки → Горячие клавиши → «Переключить трансляцию»",
                  D2D1::RectF(box.left + 8.0f, box.top + 5.0f, box.right - 8.0f, box.top + 22.0f),
                  9.6f, false, false, pal_.text_secondary);
        draw_text(dc, "Нажмите «Записать клавишу» в Discord, затем кнопку ниже:",
                  D2D1::RectF(box.left + 8.0f, box.top + 21.0f, box.right - 8.0f, box.top + 36.0f),
                  9.6f, false, false, pal_.text_muted);

        float by = box.top + 41.0f;
        HitRect send_btn{ box.left + 8.0f, by, (box.right - box.left) - 134.0f, 25.0f };
        HitRect key_btn{ send_btn.x + send_btn.w + 6.0f, by, 52.0f, 25.0f };
        HitRect tog_btn{ key_btn.x + key_btn.w + 6.0f, by, 54.0f, 25.0f };

        bool busy = (snap.keybind_bind_countdown > 0);
        std::string slbl = busy
            ? ("Отправка " + kb_lbl + " через " + std::to_string(snap.keybind_bind_countdown) + "с...")
            : ("Отправить " + kb_lbl + " (3с)");
        bool shov = send_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(busy ? pal_.amber_soft : (shov ? pal_.accent_hover : pal_.accent)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(send_btn.x, send_btn.y, send_btn.x + send_btn.w, send_btn.y + send_btn.h), 6.0f, 6.0f), brush_.Get());
        draw_text(dc, slbl, D2D1::RectF(send_btn.x + 4.0f, send_btn.y, send_btn.x + send_btn.w - 4.0f, send_btn.y + send_btn.h),
                  10.0f, true, false, busy ? pal_.amber : 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ send_btn, [this] {
            hub_.start_keybind_bind_helper();
        }});

        bool khov = key_btn.contains(hover_x_, hover_y_);
        brush_->SetColor(argb_to_d2d(khov ? pal_.bg_hover : pal_.bg_elevated));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(key_btn.x, key_btn.y, key_btn.x + key_btn.w, key_btn.y + key_btn.h), 6.0f, 6.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(key_btn.x, key_btn.y, key_btn.x + key_btn.w, key_btn.y + key_btn.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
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
        brush_->SetColor(argb_to_d2d(cur_en ? pal_.green_soft : (thov ? pal_.bg_hover : pal_.bg_elevated)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tog_btn.x, tog_btn.y, tog_btn.x + tog_btn.w, tog_btn.y + tog_btn.h), 6.0f, 6.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(cur_en ? pal_.green_border : pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tog_btn.x, tog_btn.y, tog_btn.x + tog_btn.w, tog_btn.y + tog_btn.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
        draw_text(dc, cur_en ? "Вкл" : "Выкл", D2D1::RectF(tog_btn.x, tog_btn.y, tog_btn.x + tog_btn.w, tog_btn.y + tog_btn.h),
                  10.0f, true, false, cur_en ? pal_.green : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ tog_btn, [this, cur_vk, cur_en] {
            hub_.set_stream_keybind(!cur_en, cur_vk ? cur_vk : static_cast<uint32_t>(VK_F19), 0);
        }});

        top += 82.0f;
    }

    // 2-Column Visual Thumbnail Card Grid (scrollable)
    const float footer_h = 64.0f;
    const float footer_y = h - footer_h - 12.0f;
    const float grid_bot = footer_y - 8.0f;
    const float list_h = std::max(40.0f, grid_bot - top);

    dc->PushAxisAlignedClip(D2D1::RectF(10.0f, top, w - 10.0f, grid_bot), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    rebuild_merged_sources(snap);

    const float inner_w = w - 24.0f;
    const float col_gap = 8.0f;
    const float card_w = (inner_w - col_gap) * 0.5f;
    const float card_h = 98.0f;
    const float row_stride = card_h + 8.0f;
    const size_t num_rows = (merged_sources_.size() + 1) / 2;
    const float content_h = (num_rows > 0) ? (static_cast<float>(num_rows) * row_stride - 8.0f) : 0.0f;
    max_scroll_y_ = std::max(0.0f, content_h - list_h);
    scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

    if (merged_sources_.empty()) {
        draw_text(dc, ss_show_apps_ ? "Нет открытых окон" : "Нет доступных экранов",
                  D2D1::RectF(12.0f, top + 24.0f, w - 12.0f, top + 60.0f),
                  11.5f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        // Shared gradient stops for top thumbnail preview (#2C2C2C -> #181818)
        ComPtr<ID2D1GradientStopCollection> preview_stops;
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, argb_to_d2d(0xFF2C2C2C) },
            { 1.0f, argb_to_d2d(0xFF181818) }
        };
        dc->CreateGradientStopCollection(stops, 2, &preview_stops);

        int monitor_ordinal = 0;
        for (size_t idx = 0; idx < merged_sources_.size(); ++idx) {
            const CaptureSource& src = merged_sources_[idx];
            if (src.is_monitor) ++monitor_ordinal;

            size_t row = idx / 2;
            size_t col = idx % 2;
            float cx = 12.0f + static_cast<float>(col) * (card_w + col_gap);
            float cy = top - scroll_y_ + static_cast<float>(row) * row_stride;
            if (cy + card_h < top - 4.0f || cy > grid_bot + 4.0f) continue;

            bool is_live_src = snap.streaming && !snap.streaming_source_id.empty() && (snap.streaming_source_id == src.id);
            HitRect rc{ cx, cy, card_w, card_h };
            bool hov = rc.contains(hover_x_, hover_y_);
            D2D1_RECT_F card_rect = D2D1::RectF(rc.x, rc.y, rc.x + rc.w, rc.y + rc.h);

            // Card background (bottom caption area inherits card fill)
            brush_->SetColor(argb_to_d2d(hov ? pal_.bg_hover : pal_.bg_card));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card_rect, 10.0f, 10.0f), brush_.Get());

            // Top preview box (h = 68px, clipped to top 68px of rounded card)
            const float prev_h = 68.0f;
            D2D1_RECT_F prev_rect = D2D1::RectF(rc.x + 1.0f, rc.y + 1.0f, rc.x + rc.w - 1.0f, rc.y + prev_h);
            dc->PushAxisAlignedClip(prev_rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            {
                ComPtr<ID2D1LinearGradientBrush> grad_br;
                if (preview_stops &&
                    SUCCEEDED(dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, prev_rect.top), D2D1::Point2F(0.0f, prev_rect.bottom)),
                        preview_stops.Get(), &grad_br)) && grad_br) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(card_rect, 10.0f, 10.0f), grad_br.Get());
                } else {
                    brush_->SetColor(argb_to_d2d(0xFF222222));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(card_rect, 10.0f, 10.0f), brush_.Get());
                }

                float pcx = (prev_rect.left + prev_rect.right) * 0.5f;
                float pcy = (prev_rect.top + prev_rect.bottom) * 0.5f;

                if (src.is_monitor) {
                    // Stylized monitor bezel + stand
                    D2D1_RECT_F bezel = D2D1::RectF(pcx - 36.0f, pcy - 20.0f, pcx + 36.0f, pcy + 16.0f);
                    brush_->SetColor(argb_to_d2d(0x14FFFFFF));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(bezel, 4.0f, 4.0f), brush_.Get());
                    brush_->SetColor(argb_to_d2d(0x30FFFFFF));
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(bezel, 4.0f, 4.0f), brush_.Get(), 1.1f);
                    // Monitor stand neck + base
                    dc->DrawLine(D2D1::Point2F(pcx, bezel.bottom), D2D1::Point2F(pcx, bezel.bottom + 5.0f), brush_.Get(), 1.5f);
                    dc->DrawLine(D2D1::Point2F(pcx - 12.0f, bezel.bottom + 5.0f), D2D1::Point2F(pcx + 12.0f, bezel.bottom + 5.0f), brush_.Get(), 1.5f);

                    // Large translucent display number
                    draw_text(dc, std::to_string(monitor_ordinal), bezel,
                              19.0f, true, true, 0x45FFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);

                    // Bottom-right resolution pill
                    if (src.height > 0) {
                        std::string res = std::to_string(src.height) + "p";
                        D2D1_RECT_F rpill = D2D1::RectF(prev_rect.right - 40.0f, prev_rect.bottom - 18.0f, prev_rect.right - 5.0f, prev_rect.bottom - 4.0f);
                        brush_->SetColor(argb_to_d2d(0x99121212));
                        dc->FillRoundedRectangle(D2D1::RoundedRect(rpill, 4.0f, 4.0f), brush_.Get());
                        draw_text(dc, res, rpill, 8.8f, true, true, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                } else {
                    // Centered 28x28 app icon or rounded monogram badge
                    D2D1_RECT_F icon_rc = D2D1::RectF(pcx - 14.0f, pcy - 18.0f, pcx + 14.0f, pcy + 10.0f);
                    bool drew_icon = false;
                    if (!src.icon_bgra.empty() && src.icon_w > 0 && src.icon_h > 0) {
                        if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, src.icon_cache_key, src.icon_bgra.data(), src.icon_w, src.icon_h)) {
                            if (cached->bmp) {
                                dc->DrawBitmap(cached->bmp.Get(), icon_rc);
                                drew_icon = true;
                            }
                        }
                    }
                    if (!drew_icon) {
                        brush_->SetColor(argb_to_d2d(pal_.accent_soft));
                        dc->FillRoundedRectangle(D2D1::RoundedRect(icon_rc, 7.0f, 7.0f), brush_.Get());
                        brush_->SetColor(argb_to_d2d(pal_.accent_border));
                        dc->DrawRoundedRectangle(D2D1::RoundedRect(icon_rc, 7.0f, 7.0f), brush_.Get(), 1.0f);
                        draw_text(dc, utf8_first_char(src.title), icon_rc,
                                  12.0f, true, false, pal_.accent_text, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }

                    // Bottom-right subtle exe subtitle
                    if (!src.subtitle.empty()) {
                        draw_text(dc, src.subtitle,
                                  D2D1::RectF(prev_rect.left + 8.0f, prev_rect.bottom - 18.0f, prev_rect.right - 6.0f, prev_rect.bottom - 3.0f),
                                  8.8f, false, true, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
                    }
                }

                // Top-left bright green LIVE badge
                if (is_live_src) {
                    D2D1_RECT_F live_b = D2D1::RectF(prev_rect.left + 6.0f, prev_rect.top + 6.0f, prev_rect.left + 40.0f, prev_rect.top + 20.0f);
                    brush_->SetColor(argb_to_d2d(pal_.green));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(live_b, 4.0f, 4.0f), brush_.Get());
                    draw_text(dc, "LIVE", live_b, 8.5f, true, true, 0xFF111111, DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            }
            dc->PopAxisAlignedClip();

            // Subtle divider between preview and caption
            brush_->SetColor(argb_to_d2d(0x18FFFFFF));
            dc->DrawLine(D2D1::Point2F(rc.x + 1.0f, rc.y + prev_h), D2D1::Point2F(rc.x + rc.w - 1.0f, rc.y + prev_h), brush_.Get(), 1.0f);

            // Bottom caption (h = 30px)
            draw_text(dc, src.title,
                      D2D1::RectF(rc.x + 8.0f, rc.y + prev_h, rc.x + rc.w - 8.0f, rc.y + card_h),
                      11.0f, true, false, is_live_src ? pal_.green : pal_.text_primary);

            // Outer card border
            brush_->SetColor(argb_to_d2d(is_live_src ? pal_.green : (hov ? pal_.border_strong : pal_.border)));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(card_rect, 10.0f, 10.0f), brush_.Get(), is_live_src ? 1.5f : 1.0f);

            actions_.push_back({ rc, [this, idx, immediate_hide] {
                if (idx < merged_sources_.size()) {
                    CaptureSource chosen = merged_sources_[idx];
                    hide(immediate_hide);
                    hub_.start_screen_share(chosen, ss_settings_);
                }
            }});
        }
    }

    dc->PopAxisAlignedClip();

    // Bottom Segmented Quality Card (h = 64px)
    D2D1_RECT_F qcard = D2D1::RectF(12.0f, footer_y, w - 12.0f, footer_y + footer_h);
    brush_->SetColor(argb_to_d2d(pal_.bg_card));
    dc->FillRoundedRectangle(D2D1::RoundedRect(qcard, 10.0f, 10.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(qcard, 10.0f, 10.0f), brush_.Get(), 1.0f);

    auto draw_chip = [&](float cx, float cy, float cw, float ch, const std::string& lbl, bool active, bool green_style, std::function<void()> fn) {
        HitRect r{ cx, cy, cw, ch };
        bool hov = r.contains(hover_x_, hover_y_);
        uint32_t bg = active
            ? (green_style ? pal_.green_soft : pal_.accent)
            : (hov ? pal_.bg_hover : pal_.bg_elevated);
        uint32_t fg = active
            ? (green_style ? pal_.green : 0xFFFFFFFF)
            : (hov ? pal_.text_primary : pal_.text_secondary);
        brush_->SetColor(argb_to_d2d(bg));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), 6.0f, 6.0f), brush_.Get());
        if (active && green_style) {
            brush_->SetColor(argb_to_d2d(pal_.green_border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
        }
        draw_text(dc, lbl, D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h),
                  9.8f, active, true, fg, DWRITE_TEXT_ALIGNMENT_CENTER);
        actions_.push_back({ r, std::move(fn) });
    };

    // Row 1: Качество -> 720p | 1080p | Исх.
    float r1y = qcard.top + 7.0f;
    draw_text(dc, "Качество", D2D1::RectF(qcard.left + 10.0f, r1y, qcard.left + 96.0f, r1y + 22.0f),
              10.5f, false, false, pal_.text_secondary);
    float rx = qcard.right - 10.0f;
    draw_chip(rx - 52.0f, r1y, 52.0f, 22.0f, "Исх.", ss_settings_.resolution == 0, false, [this] {
        ss_settings_.resolution = 0; render();
    });
    rx -= 56.0f;
    draw_chip(rx - 54.0f, r1y, 54.0f, 22.0f, "1080p", ss_settings_.resolution == 1080, false, [this] {
        ss_settings_.resolution = 1080; render();
    });
    rx -= 58.0f;
    draw_chip(rx - 50.0f, r1y, 50.0f, 22.0f, "720p", ss_settings_.resolution == 720, false, [this] {
        ss_settings_.resolution = 720; render();
    });

    // Row 2: Частота и звук -> 30 | 60 FPS | Звук Вкл/Выкл
    float r2y = qcard.top + 35.0f;
    draw_text(dc, "Частота и звук", D2D1::RectF(qcard.left + 10.0f, r2y, qcard.left + 114.0f, r2y + 22.0f),
              10.5f, false, false, pal_.text_secondary);
    rx = qcard.right - 10.0f;
    draw_chip(rx - 72.0f, r2y, 72.0f, 22.0f, ss_settings_.include_audio ? "Звук Вкл" : "Выкл",
              ss_settings_.include_audio, true, [this] {
        ss_settings_.include_audio = !ss_settings_.include_audio; render();
    });
    rx -= 76.0f;
    draw_chip(rx - 54.0f, r2y, 54.0f, 22.0f, "60 FPS", ss_settings_.fps == 60, false, [this] {
        ss_settings_.fps = 60; render();
    });
    rx -= 58.0f;
    draw_chip(rx - 36.0f, r2y, 36.0f, 22.0f, "30", ss_settings_.fps == 30, false, [this] {
        ss_settings_.fps = 30; render();
    });
}

void BubbleWindow::render_volume(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    (void)h;
    // Header (y = 10, h = 24)
    draw_text(dc, "Микшер звука", D2D1::RectF(14.0f, 10.0f, w - 92.0f, 34.0f), 13.0f, true, false, pal_.text_primary);

    HitRect reset_btn{ w - 86.0f, 11.0f, 74.0f, 22.0f };
    bool rhov = reset_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(rhov ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(reset_btn.x, reset_btn.y, reset_btn.x + reset_btn.w, reset_btn.y + reset_btn.h), 6.0f, 6.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(rhov ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(reset_btn.x, reset_btn.y, reset_btn.x + reset_btn.w, reset_btn.y + reset_btn.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
    draw_text(dc, "Сброс 100%", D2D1::RectF(reset_btn.x, reset_btn.y, reset_btn.x + reset_btn.w, reset_btn.y + reset_btn.h),
              9.8f, false, false, rhov ? pal_.text_primary : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    bool has_voice_ctl = (snap.rpc_connected || snap.bridge_connected);
    actions_.push_back({ reset_btn, [this, has_voice_ctl] {
        hub_.set_wasapi_volume(1.0f);
        if (has_voice_ctl) {
            hub_.set_output_volume(100.0f);
            hub_.set_input_volume(100.0f);
        }
    }});

    // Card 1 — Discord (WASAPI) (y = 40, h = 80)
    {
        D2D1_RECT_F card = D2D1::RectF(12.0f, 40.0f, w - 12.0f, 120.0f);
        brush_->SetColor(argb_to_d2d(snap.wasapi_muted ? with_alpha(pal_.bg_card, 0xF8) : pal_.bg_card));
        dc->FillRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get());
        if (snap.wasapi_muted) {
            brush_->SetColor(argb_to_d2d(with_alpha(pal_.red, 0x12)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get());
        }
        brush_->SetColor(argb_to_d2d(snap.wasapi_muted ? pal_.red_border : pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get(), 1.0f);

        float disp_wasapi = (drag_kind_ == DragKind::WasapiVol) ? drag_value_ : snap.wasapi_volume;
        float live_peak = hub_.wasapi().peak();
        last_rendered_peak_ = live_peak;
        int pct = static_cast<int>(std::round(disp_wasapi * 100.0f));

        HitRect mbtn{ card.left + 10.0f, card.top + 14.0f, 28.0f, 28.0f };
        bool mhov = mbtn.contains(hover_x_, hover_y_);
        uint32_t mbg = snap.wasapi_muted
            ? (mhov ? pal_.red_dark : pal_.red_soft)
            : (mhov ? with_alpha(pal_.green, 0x42) : pal_.green_soft);
        uint32_t mbrd = snap.wasapi_muted ? (mhov ? pal_.red : pal_.red_border) : pal_.green_border;
        brush_->SetColor(argb_to_d2d(mbg));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(mbtn.x, mbtn.y, mbtn.x + mbtn.w, mbtn.y + mbtn.h), 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(mbrd));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(mbtn.x, mbtn.y, mbtn.x + mbtn.w, mbtn.y + mbtn.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
        d2d_draw_volume(dc, brush_.Get(), mbtn.x + 14.0f, mbtn.y + 14.0f, 15.0f,
                        snap.wasapi_muted ? (mhov ? 0xFFFFFFFF : pal_.red) : pal_.green, snap.wasapi_muted);
        actions_.push_back({ mbtn, [this] { hub_.toggle_wasapi_mute(); }});

        float rx = card.left + 48.0f;
        float rw = (card.right - 12.0f) - rx;
        draw_text(dc, "Discord (WASAPI)", D2D1::RectF(rx, card.top + 8.0f, rx + rw - 54.0f, card.top + 25.0f),
                  11.5f, true, false, snap.wasapi_muted ? pal_.text_secondary : pal_.text_primary);

        if (snap.wasapi_muted) {
            HitRect mute_pill{ rx + rw - 48.0f, card.top + 7.5f, 48.0f, 18.0f };
            bool mphov = mute_pill.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(mphov ? pal_.red_dark : pal_.red_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(mute_pill.x, mute_pill.y, mute_pill.x + mute_pill.w, mute_pill.y + mute_pill.h), 5.0f, 5.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(pal_.red_border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(mute_pill.x, mute_pill.y, mute_pill.x + mute_pill.w, mute_pill.y + mute_pill.h), 5.0f, 5.0f), brush_.Get(), 1.0f);
            draw_text(dc, "MUTE", D2D1::RectF(mute_pill.x, mute_pill.y, mute_pill.x + mute_pill.w, mute_pill.y + mute_pill.h),
                      9.5f, true, true, mphov ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ mute_pill, [this] { hub_.toggle_wasapi_mute(); }});
        } else {
            draw_text(dc, std::to_string(pct) + "%",
                      D2D1::RectF(rx + rw - 48.0f, card.top + 9.0f, rx + rw, card.top + 25.0f),
                      10.5f, true, true, pal_.green, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }

        HitRect trk{ rx, card.top + 28.0f, rw, 22.0f };
        draw_slider(dc, trk.x, trk.y, trk.w, trk.h, snap.wasapi_muted ? 0.0f : disp_wasapi,
                    snap.wasapi_muted ? pal_.red : pal_.green, 0.0f, false);
        sliders_.push_back({ DragKind::WasapiVol, {}, trk, 0.0f, 1.0f });

        // Bottom of Card 1: 12-segment LED Peak Meter (or crisp red Muted indicator strip)
        if (snap.wasapi_muted) {
            D2D1_RECT_F mstrip = D2D1::RectF(card.left + 10.0f, card.top + 56.0f, card.right - 10.0f, card.top + 73.0f);
            brush_->SetColor(argb_to_d2d(with_alpha(pal_.red, 0x1E)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(mstrip, 5.0f, 5.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(pal_.red));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mstrip.left + 10.0f, (mstrip.top + mstrip.bottom) * 0.5f), 2.8f, 2.8f), brush_.Get());
            draw_text(dc, "Звук приложения выключен",
                      D2D1::RectF(mstrip.left + 18.0f, mstrip.top, mstrip.right - 6.0f, mstrip.bottom),
                      9.5f, true, false, pal_.red, DWRITE_TEXT_ALIGNMENT_LEADING);
        } else {
            constexpr int kSegments = 12;
            const float led_x0 = card.left + 10.0f;
            const float led_total_w = (card.right - card.left) - 20.0f;
            const float led_gap = 3.0f;
            const float seg_w = (led_total_w - led_gap * static_cast<float>(kSegments - 1)) / static_cast<float>(kSegments);
            const float led_y = card.top + 66.0f;
            const float led_h = 4.0f;
            float eff_peak = std::clamp(live_peak, 0.0f, 1.0f);

            for (int i = 0; i < kSegments; ++i) {
                float sx = led_x0 + static_cast<float>(i) * (seg_w + led_gap);
                float thresh = (static_cast<float>(i) + 0.45f) / static_cast<float>(kSegments);
                bool lit = eff_peak >= thresh;
                uint32_t col = 0x1CFFFFFF;
                if (lit) {
                    if (i <= 7) col = pal_.green;
                    else if (i <= 9) col = pal_.amber;
                    else col = pal_.red;
                }
                brush_->SetColor(argb_to_d2d(col));
                dc->FillRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(sx, led_y, sx + seg_w, led_y + led_h), 2.0f, 2.0f), brush_.Get());
            }
        }
    }

    if (has_voice_ctl) {
        // Card 2 — Выход голоса (y = 128, h = 60)
        {
            D2D1_RECT_F card = D2D1::RectF(12.0f, 128.0f, w - 12.0f, 188.0f);
            brush_->SetColor(argb_to_d2d(pal_.bg_card));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(pal_.border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get(), 1.0f);

            float disp_out = (drag_kind_ == DragKind::OutputVol) ? drag_value_ : snap.output_volume;
            int pct = static_cast<int>(std::round(disp_out));

            HitRect dbtn{ card.left + 10.0f, card.top + 16.0f, 28.0f, 28.0f };
            bool dhov = dbtn.contains(hover_x_, hover_y_);
            uint32_t dbg = snap.self_deaf
                ? (dhov ? pal_.red_dark : pal_.red_soft)
                : (dhov ? with_alpha(pal_.accent, 0x48) : pal_.accent_soft);
            uint32_t dbrd = snap.self_deaf ? pal_.red_border : pal_.accent_border;
            brush_->SetColor(argb_to_d2d(dbg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(dbtn.x, dbtn.y, dbtn.x + dbtn.w, dbtn.y + dbtn.h), 7.0f, 7.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(dbrd));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(dbtn.x, dbtn.y, dbtn.x + dbtn.w, dbtn.y + dbtn.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
            d2d_draw_headphones(dc, brush_.Get(), dbtn.x + 14.0f, dbtn.y + 14.0f, 15.0f,
                                snap.self_deaf ? (dhov ? 0xFFFFFFFF : pal_.red) : pal_.accent_text, snap.self_deaf);
            actions_.push_back({ dbtn, [this] { hub_.toggle_deaf(); }});

            float rx = card.left + 48.0f;
            float rw = (card.right - 12.0f) - rx;
            draw_text(dc, "Выход голоса", D2D1::RectF(rx, card.top + 8.0f, rx + rw - 44.0f, card.top + 24.0f),
                      11.5f, true, false, pal_.text_primary);
            draw_text(dc, std::to_string(pct) + "%",
                      D2D1::RectF(rx + rw - 48.0f, card.top + 8.0f, rx + rw, card.top + 24.0f),
                      10.5f, true, true, snap.self_deaf ? pal_.red : pal_.accent_text, DWRITE_TEXT_ALIGNMENT_TRAILING);

            HitRect trk{ rx, card.top + 28.0f, rw, 22.0f };
            draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_out / 200.0f,
                        snap.self_deaf ? pal_.red : pal_.accent, 0.0f, true);
            sliders_.push_back({ DragKind::OutputVol, {}, trk, 0.0f, 200.0f });
        }

        // Card 3 — Микрофон (y = 196, h = 60)
        {
            D2D1_RECT_F card = D2D1::RectF(12.0f, 196.0f, w - 12.0f, 256.0f);
            brush_->SetColor(argb_to_d2d(pal_.bg_card));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(pal_.border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 10.0f, 10.0f), brush_.Get(), 1.0f);

            float disp_in = (drag_kind_ == DragKind::InputVol) ? drag_value_ : snap.input_volume;
            int pct = static_cast<int>(std::round(disp_in));

            HitRect mbtn{ card.left + 10.0f, card.top + 16.0f, 28.0f, 28.0f };
            bool mhov = mbtn.contains(hover_x_, hover_y_);
            uint32_t mbg = snap.self_mute
                ? (mhov ? pal_.red_dark : pal_.red_soft)
                : (mhov ? pal_.bg_hover : pal_.bg_elevated);
            uint32_t mbrd = snap.self_mute ? pal_.red_border : pal_.border;
            brush_->SetColor(argb_to_d2d(mbg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(mbtn.x, mbtn.y, mbtn.x + mbtn.w, mbtn.y + mbtn.h), 7.0f, 7.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(mbrd));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(mbtn.x, mbtn.y, mbtn.x + mbtn.w, mbtn.y + mbtn.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
            d2d_draw_mic(dc, brush_.Get(), mbtn.x + 14.0f, mbtn.y + 14.0f, 15.0f,
                         snap.self_mute ? (mhov ? 0xFFFFFFFF : pal_.red) : pal_.text_primary, snap.self_mute);
            actions_.push_back({ mbtn, [this] { hub_.toggle_mute(); }});

            float rx = card.left + 48.0f;
            float rw = (card.right - 12.0f) - rx;
            draw_text(dc, "Микрофон", D2D1::RectF(rx, card.top + 8.0f, rx + rw - 44.0f, card.top + 24.0f),
                      11.5f, true, false, pal_.text_primary);
            draw_text(dc, std::to_string(pct) + "%",
                      D2D1::RectF(rx + rw - 48.0f, card.top + 8.0f, rx + rw, card.top + 24.0f),
                      10.5f, true, true, snap.self_mute ? pal_.red : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);

            HitRect trk{ rx, card.top + 28.0f, rw, 22.0f };
            draw_slider(dc, trk.x, trk.y, trk.w, trk.h, disp_in / 100.0f,
                        snap.self_mute ? pal_.red : pal_.accent, 0.0f, false);
            sliders_.push_back({ DragKind::InputVol, {}, trk, 0.0f, 100.0f });
        }
    }
}

void BubbleWindow::render_ping(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h) {
    // Header (y = 10, h = 24)
    draw_text(dc, "Соединение и пинг", D2D1::RectF(14.0f, 10.0f, w - 88.0f, 34.0f), 13.0f, true, false, pal_.text_primary);

    std::string tr_lbl = (snap.transport == TransportKind::LocalBridge) ? "BRIDGE"
                       : (snap.transport == TransportKind::LocalRpc)    ? "RPC"
                       : (snap.transport == TransportKind::WasapiOnly)  ? "WASAPI" : "OFFLINE";
    bool is_rtc = (snap.transport == TransportKind::LocalBridge || snap.transport == TransportKind::LocalRpc);
    bool is_wasapi = (snap.transport == TransportKind::WasapiOnly);
    uint32_t tr_bg  = is_rtc ? pal_.green_soft : (is_wasapi ? pal_.amber_soft : pal_.bg_elevated);
    uint32_t tr_col = is_rtc ? pal_.green      : (is_wasapi ? pal_.amber      : pal_.text_muted);
    D2D1_RECT_F tr_rc = D2D1::RectF(w - 80.0f, 12.0f, w - 14.0f, 31.0f);
    brush_->SetColor(argb_to_d2d(tr_bg));
    dc->FillRoundedRectangle(D2D1::RoundedRect(tr_rc, 6.0f, 6.0f), brush_.Get());
    if (is_rtc) {
        brush_->SetColor(argb_to_d2d(pal_.green_border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(tr_rc, 6.0f, 6.0f), brush_.Get(), 1.0f);
    }
    draw_text(dc, tr_lbl, tr_rc, 9.5f, true, true, tr_col, DWRITE_TEXT_ALIGNMENT_CENTER);

    // Hero KPI Row (y = 40, h = 38)
    int p_ms = snap.ping.last_ping > 0 ? snap.ping.last_ping : snap.ping.average_ping;
    uint32_t p_col = ping_color(pal_, p_ms);
    std::string num_txt = (p_ms > 0) ? std::to_string(p_ms) : "--";
    float num_w = std::min(104.0f, measure_text_width(num_txt, 26.0f, true, true) + 4.0f);
    draw_text(dc, num_txt, D2D1::RectF(14.0f, 40.0f, 14.0f + num_w, 78.0f), 26.0f, true, true, p_col);
    draw_text(dc, "ms", D2D1::RectF(14.0f + num_w + 2.0f, 52.0f, 14.0f + num_w + 30.0f, 76.0f),
              12.0f, false, true, pal_.text_secondary);

    std::string avg_txt = "Средний: " + (snap.ping.average_ping > 0 ? (std::to_string(snap.ping.average_ping) + " ms") : "--");
    draw_text(dc, avg_txt, D2D1::RectF(126.0f, 43.0f, w - 14.0f, 59.0f),
              10.5f, false, true, pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
    std::string host_txt = snap.ping.hostname.empty() ? snap.status_text : snap.ping.hostname;
    draw_text(dc, host_txt, D2D1::RectF(126.0f, 59.0f, w - 14.0f, 75.0f),
              10.0f, false, true, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // Smooth Area Sparkline Card (y = 86, h = 84)
    D2D1_RECT_F chart = D2D1::RectF(14.0f, 86.0f, w - 14.0f, 170.0f);
    brush_->SetColor(argb_to_d2d(pal_.bg_card));
    dc->FillRoundedRectangle(D2D1::RoundedRect(chart, 10.0f, 10.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(chart, 10.0f, 10.0f), brush_.Get(), 1.0f);

    if (snap.ping.history.size() >= 2) {
        int actual_max = 0;
        int scale_max = 100;
        for (int v : snap.ping.history) {
            actual_max = std::max(actual_max, v);
            scale_max = std::max(scale_max, v + 18);
        }
        const float inner_x = chart.left + 8.0f;
        const float inner_w = (chart.right - chart.left) - 16.0f;
        const float inner_y = chart.top + 18.0f;
        const float base_y  = chart.bottom - 8.0f;
        const float inner_h = base_y - inner_y;

        // Subtle horizontal threshold line at 75ms
        float y75 = base_y - inner_h * std::clamp(75.0f / static_cast<float>(scale_max), 0.0f, 1.0f);
        brush_->SetColor(argb_to_d2d(0x18FFFFFF));
        dc->DrawLine(D2D1::Point2F(chart.left + 6.0f, y75), D2D1::Point2F(chart.right - 6.0f, y75), brush_.Get(), 1.0f);

        // Compute sample points
        const size_t n = snap.ping.history.size();
        std::vector<D2D1_POINT_2F> pts;
        pts.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            float px = inner_x + inner_w * (static_cast<float>(i) / static_cast<float>(n - 1));
            float norm = std::clamp(static_cast<float>(snap.ping.history[i]) / static_cast<float>(scale_max), 0.0f, 1.0f);
            float py = base_y - inner_h * norm;
            pts.push_back(D2D1::Point2F(px, py));
        }

        // Closed area polygon filled with vertical linear gradient
        if (d2d_factory_) {
            ComPtr<ID2D1PathGeometry> area_geo;
            if (SUCCEEDED(d2d_factory_->CreatePathGeometry(&area_geo)) && area_geo) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(area_geo->Open(&sink)) && sink) {
                    sink->BeginFigure(D2D1::Point2F(pts.front().x, base_y), D2D1_FIGURE_BEGIN_FILLED);
                    for (const auto& pt : pts) sink->AddLine(pt);
                    sink->AddLine(D2D1::Point2F(pts.back().x, base_y));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        D2D1_GRADIENT_STOP gstops[2] = {
                            { 0.0f, argb_to_d2d(with_alpha(p_col, 0x52)) },
                            { 1.0f, argb_to_d2d(with_alpha(p_col, 0x00)) }
                        };
                        ComPtr<ID2D1GradientStopCollection> sc;
                        if (SUCCEEDED(dc->CreateGradientStopCollection(gstops, 2, &sc)) && sc) {
                            ComPtr<ID2D1LinearGradientBrush> lbr;
                            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, inner_y), D2D1::Point2F(0.0f, base_y)),
                                    sc.Get(), &lbr)) && lbr) {
                                dc->FillGeometry(area_geo.Get(), lbr.Get());
                            }
                        }
                    }
                }
            }

            // Polyline curve on top (2.0f)
            ComPtr<ID2D1PathGeometry> line_geo;
            if (SUCCEEDED(d2d_factory_->CreatePathGeometry(&line_geo)) && line_geo) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(line_geo->Open(&sink)) && sink) {
                    sink->BeginFigure(pts.front(), D2D1_FIGURE_BEGIN_HOLLOW);
                    for (size_t i = 1; i < pts.size(); ++i) sink->AddLine(pts[i]);
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        brush_->SetColor(argb_to_d2d(p_col));
                        dc->DrawGeometry(line_geo.Get(), brush_.Get(), 2.0f);
                    }
                }
            }
        }

        // Latest rightmost sample dot (3.2f)
        const D2D1_POINT_2F& last_pt = pts.back();
        brush_->SetColor(argb_to_d2d(p_col));
        dc->FillEllipse(D2D1::Ellipse(last_pt, 3.2f, 3.2f), brush_.Get());

        // Top-right muted mono label "max XXms"
        std::string max_lbl = "max " + std::to_string(actual_max) + "ms";
        draw_text(dc, max_lbl, D2D1::RectF(chart.left + 8.0f, chart.top + 3.0f, chart.right - 8.0f, chart.top + 17.0f),
                  9.5f, false, true, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
    } else {
        std::string note = !snap.error_text.empty() ? snap.error_text
                         : (snap.in_voice ? "Ожидание телеметрии RTC..." : "Нет активного голосового подключения");
        draw_text(dc, note, chart, 11.0f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Bottom Action Row (y = h - 42, h = 30, gap = 8)
    const float by = h - 42.0f;
    HitRect btn_auth{ 14.0f, by, w - 68.0f, 30.0f };
    bool h1 = btn_auth.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(h1 ? pal_.accent : pal_.accent_soft));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(btn_auth.x, btn_auth.y, btn_auth.x + btn_auth.w, btn_auth.y + btn_auth.h), 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.accent_border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(btn_auth.x, btn_auth.y, btn_auth.x + btn_auth.w, btn_auth.y + btn_auth.h), 8.0f, 8.0f), brush_.Get(), 1.0f);
    draw_text(dc, snap.oauth_logged_in ? "Аккаунт Discord..." : "Войти в Discord...",
              D2D1::RectF(btn_auth.x, btn_auth.y, btn_auth.x + btn_auth.w, btn_auth.y + btn_auth.h),
              11.5f, true, false, h1 ? 0xFFFFFFFF : pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ btn_auth, [this] {
        open_auth(anchor_, pal_);
    }});

    HitRect btn_reauth{ btn_auth.x + btn_auth.w + 8.0f, by, 32.0f, 30.0f };
    bool h2 = btn_reauth.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(h2 ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(btn_reauth.x, btn_reauth.y, btn_reauth.x + btn_reauth.w, btn_reauth.y + btn_reauth.h), 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(h2 ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(btn_reauth.x, btn_reauth.y, btn_reauth.x + btn_reauth.w, btn_reauth.y + btn_reauth.h), 8.0f, 8.0f), brush_.Get(), 1.0f);
    d2d_draw_refresh(dc, brush_.Get(), btn_reauth.x + 16.0f, btn_reauth.y + 15.0f, 14.0f,
                     h2 ? pal_.text_primary : pal_.text_secondary);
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
        auth_tab_api_ = true;
        auth_validation_err_ = "Введите Client ID приложения Discord";
        auth_input_focused_ = true;
        auth_caret_blink_t0_ = monotonic_sec();
        float nw = width_dip_, nh = height_dip_;
        compute_bubble_size(nw, nh);
        position_window(nw, nh);
        if (hwnd_) SetFocus(hwnd_);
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
    if (!auth_tab_api_) {
        return false;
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
    if (!auth_tab_api_ || !auth_input_focused_) return false;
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
    // Header: Title + Close button (22x22 vector X)
    draw_text(dc, "Аккаунт Discord", D2D1::RectF(14.0f, 10.0f, w - 44.0f, 34.0f), 13.5f, true, false, pal_.text_primary);

    HitRect close_btn{ w - 36.0f, 11.0f, 22.0f, 22.0f };
    bool chov = close_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(chov ? pal_.red_soft : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(close_btn.x, close_btn.y, close_btn.x + close_btn.w, close_btn.y + close_btn.h), 6.0f, 6.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(chov ? pal_.red_border : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(close_btn.x, close_btn.y, close_btn.x + close_btn.w, close_btn.y + close_btn.h), 6.0f, 6.0f), brush_.Get(), 1.0f);
    d2d_draw_close(dc, brush_.Get(), close_btn.x + 11.0f, close_btn.y + 11.0f, 11.0f,
                   chov ? pal_.red : pal_.text_secondary);
    actions_.push_back({ close_btn, [this] { hide(false); } });

    // Segmented Tab Bar (y = 40, h = 30)
    const float inner_w = w - 28.0f;
    D2D1_RECT_F seg_rc = D2D1::RectF(14.0f, 40.0f, w - 14.0f, 70.0f);
    brush_->SetColor(argb_to_d2d(pal_.bg_input));
    dc->FillRoundedRectangle(D2D1::RoundedRect(seg_rc, 10.0f, 10.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(seg_rc, 10.0f, 10.0f), brush_.Get(), 1.0f);

    const float tab_pad = 3.0f;
    const float tab_w = (inner_w - tab_pad * 2.0f - 2.0f) * 0.5f;
    HitRect tab_prof{ seg_rc.left + tab_pad, seg_rc.top + tab_pad, tab_w, 30.0f - tab_pad * 2.0f };
    HitRect tab_api{ tab_prof.x + tab_w + 2.0f, seg_rc.top + tab_pad, tab_w, 30.0f - tab_pad * 2.0f };
    bool tp_hov = tab_prof.contains(hover_x_, hover_y_);
    bool ta_hov = tab_api.contains(hover_x_, hover_y_);

    auto switch_auth_tab = [this](bool to_api) {
        if (auth_tab_api_ == to_api) return;
        auth_tab_api_ = to_api;
        auth_status_menu_open_ = false;
        auth_input_focused_ = to_api;
        auth_select_all_ = false;
        auth_caret_blink_t0_ = monotonic_sec();
        float nw = width_dip_, nh = height_dip_;
        compute_bubble_size(nw, nh);
        position_window(nw, nh);
        if (to_api && hwnd_) {
            SetFocus(hwnd_);
            set_timer_interval(500);
        } else if (!to_api && anim_t_ >= 1.0f && auth_copied_until_sec_ <= 0.0) {
            stop_anim_timer();
        }
        render();
    };

    if (!auth_tab_api_) {
        brush_->SetColor(argb_to_d2d(pal_.bg_header));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_prof.x, tab_prof.y, tab_prof.x + tab_prof.w, tab_prof.y + tab_prof.h), 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_prof.x, tab_prof.y, tab_prof.x + tab_prof.w, tab_prof.y + tab_prof.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
    } else if (tp_hov) {
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_hover, 0x70)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_prof.x, tab_prof.y, tab_prof.x + tab_prof.w, tab_prof.y + tab_prof.h), 7.0f, 7.0f), brush_.Get());
    }
    draw_text(dc, "Профиль", D2D1::RectF(tab_prof.x, tab_prof.y, tab_prof.x + tab_prof.w, tab_prof.y + tab_prof.h),
              11.0f, !auth_tab_api_, false, !auth_tab_api_ ? pal_.text_primary : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ tab_prof, [switch_auth_tab] { switch_auth_tab(false); } });

    if (auth_tab_api_) {
        brush_->SetColor(argb_to_d2d(pal_.bg_header));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_api.x, tab_api.y, tab_api.x + tab_api.w, tab_api.y + tab_api.h), 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_api.x, tab_api.y, tab_api.x + tab_api.w, tab_api.y + tab_api.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
    } else if (ta_hov) {
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_hover, 0x70)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(tab_api.x, tab_api.y, tab_api.x + tab_api.w, tab_api.y + tab_api.h), 7.0f, 7.0f), brush_.Get());
    }
    draw_text(dc, "Настройка API", D2D1::RectF(tab_api.x, tab_api.y, tab_api.x + tab_api.w, tab_api.y + tab_api.h),
              11.0f, auth_tab_api_, false, auth_tab_api_ ? pal_.text_primary : pal_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ tab_api, [switch_auth_tab] { switch_auth_tab(true); } });

    float y = 80.0f;

    if (!auth_tab_api_) {
        // ==================== TAB 1: ПРОФИЛЬ ====================
        // Profile Card (h = 68)
        D2D1_RECT_F pcard = D2D1::RectF(14.0f, y, w - 14.0f, y + 68.0f);
        brush_->SetColor(argb_to_d2d(pal_.bg_card));
        dc->FillRoundedRectangle(D2D1::RoundedRect(pcard, 12.0f, 12.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(pcard, 12.0f, 12.0f), brush_.Get(), 1.0f);

        // Left 40px circular avatar (r = 20) — clickable to toggle Discord status menu!
        float av_cx = pcard.left + 32.0f;
        float av_cy = pcard.top + 34.0f;
        const float av_r = 20.0f;
        const std::string cur_status = snap.self_status.empty() ? "online" : snap.self_status;
        const uint32_t st_col = status_accent_color(cur_status, pal_);
        HitRect av_btn{ av_cx - av_r - 3.0f, av_cy - av_r - 3.0f, (av_r + 3.0f) * 2.0f, (av_r + 3.0f) * 2.0f };
        bool av_hov = av_btn.contains(hover_x_, hover_y_);

        auto av_bmp = !snap.self_avatar_url.empty() ? hub_.avatars().get_or_fetch(snap.self_avatar_url) : nullptr;
        bool drew_av = false;
        if (av_bmp) {
            if (CachedD2DBitmap* cached = get_or_upload_bitmap(dc, av_bmp->cache_key, av_bmp->bgra.data(), av_bmp->width, av_bmp->height)) {
                if (cached->brush) {
                    float sx = (av_r * 2.0f) / static_cast<float>(av_bmp->width);
                    float sy = (av_r * 2.0f) / static_cast<float>(av_bmp->height);
                    cached->brush->SetTransform(
                        D2D1::Matrix3x2F::Scale(sx, sy) *
                        D2D1::Matrix3x2F::Translation(av_cx - av_r, av_cy - av_r));
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r, av_r), cached->brush.Get());
                    drew_av = true;
                }
            }
        }
        if (!drew_av) {
            brush_->SetColor(argb_to_d2d(pal_.accent));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r, av_r), brush_.Get());
            std::string initial = "Г";
            if (!snap.self_username.empty()) {
                initial = utf8_first_char(snap.self_username);
                if (initial.size() == 1 && initial[0] >= 'a' && initial[0] <= 'z') {
                    initial[0] = static_cast<char>(initial[0] - 'a' + 'A');
                }
            }
            draw_text(dc, initial, D2D1::RectF(av_cx - av_r, av_cy - av_r, av_cx + av_r, av_cy + av_r),
                      16.0f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // Hover / open ring around avatar
        if (av_hov || auth_status_menu_open_) {
            brush_->SetColor(argb_to_d2d(auth_status_menu_open_ ? pal_.accent : pal_.border_strong));
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r + 2.2f, av_r + 2.2f), brush_.Get(), 1.8f);
        } else {
            brush_->SetColor(argb_to_d2d(with_alpha(st_col, 0x88)));
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(av_cx, av_cy), av_r + 1.5f, av_r + 1.5f), brush_.Get(), 1.4f);
        }

        // Authentic Discord status badge at bottom-right of avatar
        const float badge_cx = av_cx + av_r * 0.70f;
        const float badge_cy = av_cy + av_r * 0.70f;
        brush_->SetColor(argb_to_d2d(pal_.bg_card));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(badge_cx, badge_cy), 7.6f, 7.6f), brush_.Get());
        d2d_draw_status_badge(dc, brush_.Get(), badge_cx, badge_cy, 5.4f, cur_status, pal_.bg_card, pal_);

        actions_.push_back({ av_btn, [this] {
            auth_status_menu_open_ = !auth_status_menu_open_;
            float nw = width_dip_, nh = height_dip_;
            compute_bubble_size(nw, nh);
            position_window(nw, nh);
            render();
        }});

        // Right text block: display name + @username & status + horizontal status chips
        float tx = pcard.left + 64.0f;
        std::string disp_name = !snap.self_username.empty() ? snap.self_username : "Гость";
        draw_text(dc, disp_name, D2D1::RectF(tx, pcard.top + 8.0f, pcard.right - 96.0f, pcard.top + 26.0f),
                  13.0f, true, false, pal_.text_primary);

        // Right-aligned live status label (also clickable to open status selector)
        HitRect st_lbl_btn{ pcard.right - 96.0f, pcard.top + 8.0f, 86.0f, 18.0f };
        bool sl_hov = st_lbl_btn.contains(hover_x_, hover_y_);
        draw_text(dc, status_display_label(cur_status),
                  D2D1::RectF(st_lbl_btn.x, st_lbl_btn.y, st_lbl_btn.x + st_lbl_btn.w, st_lbl_btn.y + st_lbl_btn.h),
                  9.8f, sl_hov || auth_status_menu_open_, false, sl_hov ? pal_.text_primary : st_col, DWRITE_TEXT_ALIGNMENT_TRAILING);
        actions_.push_back({ st_lbl_btn, [this] {
            auth_status_menu_open_ = !auth_status_menu_open_;
            float nw = width_dip_, nh = height_dip_;
            compute_bubble_size(nw, nh);
            position_window(nw, nh);
            render();
        }});

        std::string sub_line = !snap.self_username.empty()
            ? ("@" + snap.self_username)
            : (snap.discord_running ? "Discord запущен" : "Discord не запущен");
        draw_text(dc, sub_line, D2D1::RectF(tx, pcard.top + 25.0f, pcard.right - 12.0f, pcard.top + 40.0f),
                  10.5f, false, true, pal_.text_secondary);

        // Horizontal status chips
        float chip_x = tx;
        float chip_y = pcard.top + 43.0f;
        auto draw_status_chip = [&](const std::string& lbl, float cw, uint32_t bg, uint32_t brd, uint32_t fg) {
            D2D1_RECT_F crc = D2D1::RectF(chip_x, chip_y, chip_x + cw, chip_y + 17.0f);
            brush_->SetColor(argb_to_d2d(bg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(crc, 5.0f, 5.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(brd));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(crc, 5.0f, 5.0f), brush_.Get(), 1.0f);
            draw_text(dc, lbl, crc, 8.8f, true, true, fg, DWRITE_TEXT_ALIGNMENT_CENTER);
            chip_x += cw + 6.0f;
        };

        if (snap.bridge_connected) {
            draw_status_chip("BRIDGE OK", 68.0f, pal_.green_soft, pal_.green_border, pal_.green);
        }
        if (snap.rpc_connected) {
            draw_status_chip("RPC READY", 68.0f, pal_.accent_soft, pal_.accent_border, pal_.accent_text);
        }
        if (!snap.bridge_connected && !snap.rpc_connected) {
            if (snap.wasapi_available) {
                draw_status_chip("WASAPI", 54.0f, pal_.amber_soft, with_alpha(pal_.amber, 0x55), pal_.amber);
            } else {
                draw_status_chip("OFFLINE", 56.0f, pal_.bg_elevated, pal_.border, pal_.text_muted);
            }
        }

        y += 76.0f;

        // Expandable Discord Status Selector Card (opened by clicking user avatar)
        if (auth_status_menu_open_) {
            struct StatusOpt {
                const char* id;
                const char* title;
                const char* hint;
            };
            static constexpr StatusOpt kStatuses[4] = {
                { "online",    "В сети",        "Доступен" },
                { "idle",      "Нет на месте",  "Отошёл" },
                { "dnd",       "Не беспокоить", "Без уведомлений" },
                { "invisible", "Невидимка",     "Отображаться оффлайн" }
            };

            const float menu_h = 132.0f;
            D2D1_RECT_F mcard = D2D1::RectF(14.0f, y, w - 14.0f, y + menu_h);
            brush_->SetColor(argb_to_d2d(pal_.bg_input));
            dc->FillRoundedRectangle(D2D1::RoundedRect(mcard, 11.0f, 11.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(pal_.border_strong));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(mcard, 11.0f, 11.0f), brush_.Get(), 1.0f);

            const float row_h = 29.0f;
            float ry = mcard.top + 6.0f;
            for (const auto& opt : kStatuses) {
                bool is_cur = (cur_status == opt.id);
                HitRect rrc{ mcard.left + 6.0f, ry, (mcard.right - mcard.left) - 12.0f, row_h };
                bool rhov = rrc.contains(hover_x_, hover_y_);
                uint32_t rbg = is_cur ? pal_.bg_header : (rhov ? pal_.bg_hover : 0x00000000u);
                if (((rbg >> 24) & 0xFFu) > 0u) {
                    brush_->SetColor(argb_to_d2d(rbg));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(
                        D2D1::RectF(rrc.x, rrc.y, rrc.x + rrc.w, rrc.y + rrc.h), 7.0f, 7.0f), brush_.Get());
                }
                if (is_cur) {
                    brush_->SetColor(argb_to_d2d(with_alpha(status_accent_color(opt.id, pal_), 0x66)));
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(
                        D2D1::RectF(rrc.x, rrc.y, rrc.x + rrc.w, rrc.y + rrc.h), 7.0f, 7.0f), brush_.Get(), 1.0f);
                }

                uint32_t cut_bg = is_cur ? pal_.bg_header : (rhov ? pal_.bg_hover : pal_.bg_input);
                d2d_draw_status_badge(dc, brush_.Get(), rrc.x + 14.0f, rrc.y + row_h * 0.5f, 5.2f, opt.id, cut_bg, pal_);

                draw_text(dc, opt.title, D2D1::RectF(rrc.x + 28.0f, rrc.y, rrc.x + 150.0f, rrc.y + row_h),
                          11.2f, is_cur, false, is_cur ? pal_.text_primary : pal_.text_secondary);

                if (is_cur) {
                    draw_text(dc, "✓", D2D1::RectF(rrc.x + rrc.w - 24.0f, rrc.y, rrc.x + rrc.w - 6.0f, rrc.y + row_h),
                              11.5f, true, false, status_accent_color(opt.id, pal_), DWRITE_TEXT_ALIGNMENT_CENTER);
                } else {
                    draw_text(dc, opt.hint, D2D1::RectF(rrc.x + 148.0f, rrc.y, rrc.x + rrc.w - 8.0f, rrc.y + row_h),
                              9.5f, false, false, pal_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
                }

                std::string chosen_id = opt.id;
                actions_.push_back({ rrc, [this, chosen_id] {
                    hub_.set_user_status(chosen_id);
                    auth_status_menu_open_ = false;
                    float nw = width_dip_, nh = height_dip_;
                    compute_bubble_size(nw, nh);
                    position_window(nw, nh);
                    render();
                }});
                ry += row_h + 1.5f;
            }
            y += menu_h + 8.0f;
        }

        // 2-Column Bento Status Grid (gap = 8px, h = 52)
        float col_w = (inner_w - 8.0f) * 0.5f;
        D2D1_RECT_F left_bento  = D2D1::RectF(14.0f, y, 14.0f + col_w, y + 52.0f);
        D2D1_RECT_F right_bento = D2D1::RectF(14.0f + col_w + 8.0f, y, w - 14.0f, y + 52.0f);

        brush_->SetColor(argb_to_d2d(pal_.bg_card));
        dc->FillRoundedRectangle(D2D1::RoundedRect(left_bento, 9.0f, 9.0f), brush_.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(right_bento, 9.0f, 9.0f), brush_.Get());
        brush_->SetColor(argb_to_d2d(pal_.border));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(left_bento, 9.0f, 9.0f), brush_.Get(), 1.0f);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(right_bento, 9.0f, 9.0f), brush_.Get(), 1.0f);

        std::string tr_val = snap.bridge_connected ? "Local Bridge"
                           : (snap.rpc_connected ? "Local RPC"
                           : (snap.wasapi_available ? "WASAPI" : "Отключён"));
        uint32_t tr_col = (snap.bridge_connected || snap.rpc_connected) ? pal_.green
                        : (snap.wasapi_available ? pal_.amber : pal_.text_muted);

        draw_text(dc, "Транспорт", D2D1::RectF(left_bento.left + 10.0f, left_bento.top + 7.0f, left_bento.right - 10.0f, left_bento.top + 22.0f),
                  9.8f, false, false, pal_.text_muted);
        draw_text(dc, tr_val, D2D1::RectF(left_bento.left + 10.0f, left_bento.top + 24.0f, left_bento.right - 10.0f, left_bento.bottom - 6.0f),
                  12.0f, true, false, tr_col);

        draw_text(dc, "Права RPC", D2D1::RectF(right_bento.left + 10.0f, right_bento.top + 7.0f, right_bento.right - 10.0f, right_bento.top + 22.0f),
                  9.8f, false, false, pal_.text_muted);
        draw_text(dc, auth_rpc_scopes_ ? "Голос + Каналы" : "Базовые",
                  D2D1::RectF(right_bento.left + 10.0f, right_bento.top + 24.0f, right_bento.right - 10.0f, right_bento.bottom - 6.0f),
                  12.0f, true, false, pal_.text_primary);

        // Bottom 2-Button Row (h = 32, gap = 8px)
        const float by = h - 46.0f;
        if (snap.oauth_logged_in) {
            float lw = (inner_w - 8.0f) * 0.58f;
            HitRect ref_btn{ 14.0f, by, lw, 32.0f };
            bool rh = ref_btn.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(rh ? pal_.bg_hover : pal_.bg_elevated));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(ref_btn.x, ref_btn.y, ref_btn.x + ref_btn.w, ref_btn.y + ref_btn.h), 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(rh ? pal_.border_strong : pal_.border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(ref_btn.x, ref_btn.y, ref_btn.x + ref_btn.w, ref_btn.y + ref_btn.h), 8.0f, 8.0f), brush_.Get(), 1.0f);
            draw_text(dc, "Обновить токен", D2D1::RectF(ref_btn.x, ref_btn.y, ref_btn.x + ref_btn.w, ref_btn.y + ref_btn.h),
                      11.0f, true, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ ref_btn, [this] {
                hub_.trigger_rpc_authorize();
            }});

            HitRect out_btn{ ref_btn.x + ref_btn.w + 8.0f, by, w - 14.0f - (ref_btn.x + ref_btn.w + 8.0f), 32.0f };
            bool oh = out_btn.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(oh ? pal_.red_dark : pal_.red_soft));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(out_btn.x, out_btn.y, out_btn.x + out_btn.w, out_btn.y + out_btn.h), 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(pal_.red_border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(out_btn.x, out_btn.y, out_btn.x + out_btn.w, out_btn.y + out_btn.h), 8.0f, 8.0f), brush_.Get(), 1.0f);
            draw_text(dc, "Выйти", D2D1::RectF(out_btn.x, out_btn.y, out_btn.x + out_btn.w, out_btn.y + out_btn.h),
                      11.0f, true, false, oh ? 0xFFFFFFFF : pal_.red, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ out_btn, [this] {
                hub_.logout_discord();
                hide(false);
            }});
        } else {
            float lw = (inner_w - 8.0f) * 0.44f;
            HitRect cfg_btn{ 14.0f, by, lw, 32.0f };
            bool ch = cfg_btn.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(ch ? pal_.bg_hover : pal_.bg_elevated));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(cfg_btn.x, cfg_btn.y, cfg_btn.x + cfg_btn.w, cfg_btn.y + cfg_btn.h), 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(argb_to_d2d(ch ? pal_.border_strong : pal_.border));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(cfg_btn.x, cfg_btn.y, cfg_btn.x + cfg_btn.w, cfg_btn.y + cfg_btn.h), 8.0f, 8.0f), brush_.Get(), 1.0f);
            draw_text(dc, "Настроить API", D2D1::RectF(cfg_btn.x, cfg_btn.y, cfg_btn.x + cfg_btn.w, cfg_btn.y + cfg_btn.h),
                      11.0f, true, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ cfg_btn, [switch_auth_tab] {
                switch_auth_tab(true);
            }});

            HitRect login_btn{ cfg_btn.x + cfg_btn.w + 8.0f, by, w - 14.0f - (cfg_btn.x + cfg_btn.w + 8.0f), 32.0f };
            bool lh = login_btn.contains(hover_x_, hover_y_);
            brush_->SetColor(argb_to_d2d(lh ? pal_.accent_hover : pal_.accent));
            dc->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(login_btn.x, login_btn.y, login_btn.x + login_btn.w, login_btn.y + login_btn.h), 8.0f, 8.0f), brush_.Get());
            draw_text(dc, "Войти через Discord", D2D1::RectF(login_btn.x, login_btn.y, login_btn.x + login_btn.w, login_btn.y + login_btn.h),
                      11.2f, true, false, 0xFFFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
            actions_.push_back({ login_btn, [this, switch_auth_tab] {
                if (!auth_client_id_.empty()) submit_auth_login();
                else switch_auth_tab(true);
            }});
        }
        return;
    }

    // ==================== TAB 2: НАСТРОЙКА API ====================
    // Client ID label + recessed input box + Paste button
    draw_text(dc, "Client ID приложения Discord", D2D1::RectF(14.0f, y, w - 14.0f, y + 16.0f),
              10.5f, true, false, pal_.text_secondary);
    y += 19.0f;

    const float paste_w = 78.0f;
    const float field_h = 32.0f;
    auth_input_rect_ = { 14.0f, y, inner_w - paste_w - 6.0f, field_h };
    hover_rects_.push_back(auth_input_rect_);

    bool in_hov = auth_input_rect_.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(pal_.bg_input));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(auth_input_rect_.x, auth_input_rect_.y, auth_input_rect_.x + auth_input_rect_.w, auth_input_rect_.y + auth_input_rect_.h),
        8.0f, 8.0f), brush_.Get());

    uint32_t in_brd = !auth_validation_err_.empty() ? pal_.red
                    : (auth_input_focused_ ? pal_.accent : (in_hov ? pal_.border_strong : pal_.border));
    brush_->SetColor(argb_to_d2d(in_brd));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(auth_input_rect_.x + 0.5f, auth_input_rect_.y + 0.5f,
                    auth_input_rect_.x + auth_input_rect_.w - 0.5f, auth_input_rect_.y + auth_input_rect_.h - 0.5f),
        8.0f, 8.0f), brush_.Get(), auth_input_focused_ ? 1.5f : 1.0f);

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
                3.0f, 3.0f), brush_.Get());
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

    // 1-click Paste button
    HitRect paste_btn{ auth_input_rect_.x + auth_input_rect_.w + 6.0f, y, paste_w, field_h };
    bool phov = paste_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(phov ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(paste_btn.x, paste_btn.y, paste_btn.x + paste_btn.w, paste_btn.y + paste_btn.h), 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(phov ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(paste_btn.x + 0.5f, paste_btn.y + 0.5f, paste_btn.x + paste_btn.w - 0.5f, paste_btn.y + paste_btn.h - 0.5f),
        8.0f, 8.0f), brush_.Get(), 1.0f);
    draw_text(dc, "Вставить", D2D1::RectF(paste_btn.x, paste_btn.y, paste_btn.x + paste_btn.w, paste_btn.y + paste_btn.h),
              11.0f, true, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ paste_btn, [this] {
        auth_select_all_ = !auth_client_id_.empty();
        auth_paste_clipboard();
    }});
    y += field_h + 10.0f;

    // Redirect URI row + "Копир." button (2s green "✓ Скопир." confirmation)
    draw_text(dc, "Redirect URI (OAuth2 → Redirects)", D2D1::RectF(14.0f, y, w - 14.0f, y + 16.0f),
              10.5f, true, false, pal_.text_secondary);
    y += 19.0f;

    const float copy_w = 82.0f;
    const float uri_h = 28.0f;
    D2D1_RECT_F uri_rc = D2D1::RectF(14.0f, y, w - 14.0f - copy_w - 6.0f, y + uri_h);
    brush_->SetColor(argb_to_d2d(pal_.bg_input));
    dc->FillRoundedRectangle(D2D1::RoundedRect(uri_rc, 7.0f, 7.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(uri_rc, 7.0f, 7.0f), brush_.Get(), 1.0f);
    draw_text(dc, OAuthPkceClient::kRedirectUri,
              D2D1::RectF(uri_rc.left + 8.0f, uri_rc.top, uri_rc.right - 6.0f, uri_rc.bottom),
              10.2f, false, true, pal_.text_secondary);

    bool copied_now = (auth_copied_until_sec_ > monotonic_sec());
    HitRect copy_btn{ uri_rc.right + 6.0f, y, copy_w, uri_h };
    bool cpy_hov = copy_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(copied_now ? pal_.green_soft : (cpy_hov ? pal_.bg_hover : pal_.bg_elevated)));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(copy_btn.x, copy_btn.y, copy_btn.x + copy_btn.w, copy_btn.y + copy_btn.h), 7.0f, 7.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(copied_now ? pal_.green_border : (cpy_hov ? pal_.border_strong : pal_.border)));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(copy_btn.x + 0.5f, copy_btn.y + 0.5f, copy_btn.x + copy_btn.w - 0.5f, copy_btn.y + copy_btn.h - 0.5f),
        7.0f, 7.0f), brush_.Get(), 1.0f);
    draw_text(dc, copied_now ? "✓ Скопир." : "Копир.",
              D2D1::RectF(copy_btn.x, copy_btn.y, copy_btn.x + copy_btn.w, copy_btn.y + copy_btn.h),
              10.2f, true, false, copied_now ? pal_.green : pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ copy_btn, [this] {
        auth_copy_clipboard(OAuthPkceClient::kRedirectUri);
        auth_copied_until_sec_ = monotonic_sec() + 2.0;
        set_timer_interval(250);
        render();
    }});
    y += uri_h + 10.0f;

    // Checkbox: Request RPC voice scopes
    HitRect chk_row{ 14.0f, y, inner_w, 24.0f };
    bool chk_hov = chk_row.contains(hover_x_, hover_y_);
    if (chk_hov) {
        brush_->SetColor(argb_to_d2d(with_alpha(pal_.bg_hover, 0x80)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(chk_row.x - 4.0f, chk_row.y, chk_row.x + chk_row.w + 4.0f, chk_row.y + chk_row.h), 6.0f, 6.0f), brush_.Get());
    }
    D2D1_RECT_F box = D2D1::RectF(chk_row.x, chk_row.y + 4.0f, chk_row.x + 16.0f, chk_row.y + 20.0f);
    brush_->SetColor(argb_to_d2d(auth_rpc_scopes_ ? pal_.accent : pal_.bg_card));
    dc->FillRoundedRectangle(D2D1::RoundedRect(box, 4.0f, 4.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(auth_rpc_scopes_ ? pal_.accent : pal_.border_strong));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 4.0f, 4.0f), brush_.Get(), 1.1f);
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
    y += 26.0f;

    // Compact hint
    draw_text(dc, "Public Client (PKCE), Client Secret не требуется.",
              D2D1::RectF(14.0f, y, w - 14.0f, y + 16.0f), 9.8f, false, false, pal_.text_muted);
    y += 18.0f;

    // Inline validation error (if any)
    if (!auth_validation_err_.empty()) {
        draw_text(dc, auth_validation_err_, D2D1::RectF(14.0f, y, w - 14.0f, y + 18.0f),
                  10.5f, true, false, pal_.red);
    }

    // Bottom buttons: Dev Portal ↗ | Сохранить и войти
    const float by = h - 46.0f;
    HitRect portal_btn{ 14.0f, by, 126.0f, 32.0f };
    bool bh1 = portal_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(bh1 ? pal_.bg_hover : pal_.bg_elevated));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(portal_btn.x, portal_btn.y, portal_btn.x + portal_btn.w, portal_btn.y + portal_btn.h), 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(argb_to_d2d(bh1 ? pal_.border_strong : pal_.border));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(portal_btn.x + 0.5f, portal_btn.y + 0.5f, portal_btn.x + portal_btn.w - 0.5f, portal_btn.y + portal_btn.h - 0.5f),
        8.0f, 8.0f), brush_.Get(), 1.0f);
    draw_text(dc, "Dev Portal ↗", D2D1::RectF(portal_btn.x, portal_btn.y, portal_btn.x + portal_btn.w, portal_btn.y + portal_btn.h),
              11.0f, false, false, pal_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
    actions_.push_back({ portal_btn, [] {
        ShellExecuteW(nullptr, L"open", L"https://discord.com/developers/applications", nullptr, nullptr, SW_SHOWNORMAL);
    }});

    HitRect login_btn{ portal_btn.x + portal_btn.w + 8.0f, by, w - 14.0f - (portal_btn.x + portal_btn.w + 8.0f), 32.0f };
    bool bh2 = login_btn.contains(hover_x_, hover_y_);
    brush_->SetColor(argb_to_d2d(bh2 ? pal_.accent_hover : pal_.accent));
    dc->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(login_btn.x, login_btn.y, login_btn.x + login_btn.w, login_btn.y + login_btn.h), 8.0f, 8.0f), brush_.Get());
    draw_text(dc, "Сохранить и войти", D2D1::RectF(login_btn.x, login_btn.y, login_btn.x + login_btn.w, login_btn.y + login_btn.h),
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
                if (hub_.wasapi().state().muted && val > 0.01f) {
                    hub_.toggle_wasapi_mute();
                }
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
            } else if (kind_ == BubbleKind::Channels && hover_x_ < 60.0f && max_guild_scroll_y_ > 0.0f) {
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
