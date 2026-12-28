#include "capture/source_enum.hpp"
#include "core/utf8.hpp"

#include <windows.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace ogd {

static uint64_t hash_u64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (x & 0x00FFFFFFFFFFFFFFULL) | 0x5C00000000000000ULL;
}

static bool extract_hicon_to_bgra(IWICImagingFactory* wic, HICON hicon, int size,
                                  std::vector<uint8_t>& out_bgra, int& out_w, int& out_h) {
    if (!wic || !hicon) return false;
    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateBitmapFromHICON(hicon, &bmp))) return false;

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
    if (FAILED(scaler->Initialize(bmp.Get(), size, size, WICBitmapInterpolationModeFant))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out_w = size;
    out_h = size;
    out_bgra.resize(static_cast<size_t>(size) * size * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(size * 4),
                                      static_cast<UINT>(out_bgra.size()), out_bgra.data()));
}

static HICON get_window_icon(HWND hwnd, const std::wstring& exe_path, bool& out_destroy) {
    out_destroy = false;
    HICON hicon = nullptr;
    DWORD_PTR res = 0;
    if (SendMessageTimeoutW(hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 35, &res) && res) {
        hicon = reinterpret_cast<HICON>(res);
    }
    if (!hicon && SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 35, &res) && res) {
        hicon = reinterpret_cast<HICON>(res);
    }
    if (!hicon) {
        hicon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
    }
    if (!hicon) {
        hicon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
    }
    if (!hicon && !exe_path.empty()) {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(exe_path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
            hicon = sfi.hIcon;
            out_destroy = true;
        }
    }
    return hicon;
}

std::vector<CaptureSource> SourceEnumerator::enumerate_monitors() {
    std::vector<CaptureSource> out;
    struct Ctx {
        std::vector<CaptureSource>* list;
        int index = 0;
    } ctx{ &out, 0 };

    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hmon, &mi)) return TRUE;

        int idx = c->index++;
        int w = mi.rcMonitor.right - mi.rcMonitor.left;
        int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        bool primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;

        CaptureSource s;
        s.is_monitor = true;
        s.id = "screen:" + std::to_string(idx) + ":0";
        char title[128];
        std::snprintf(title, sizeof(title), "Экран %d (%dx%d)", idx + 1, w, h);
        s.title = title;
        s.subtitle = primary ? "Основной монитор" : wide_to_utf8(mi.szDevice);
        s.width = w;
        s.height = h;
        s.hwnd = reinterpret_cast<uintptr_t>(hmon);
        s.icon_cache_key = hash_u64(static_cast<uint64_t>(idx + 1));
        c->list->push_back(std::move(s));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return out;
}

std::vector<CaptureSource> SourceEnumerator::enumerate_windows() {
    std::vector<CaptureSource> out;
    DWORD self_pid = GetCurrentProcessId();

    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));

    struct Ctx {
        std::vector<CaptureSource>* list;
        DWORD self_pid;
        IWICImagingFactory* wic;
    } ctx{ &out, self_pid, wic.Get() };

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(hwnd)) return TRUE;
        if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;

        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (ex & WS_EX_TOOLWINDOW) return TRUE;

        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
            return TRUE;
        }

        int len = GetWindowTextLengthW(hwnd);
        if (len <= 0) return TRUE;

        RECT rc{};
        if (!GetWindowRect(hwnd, &rc)) return TRUE;
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w < 120 || h < 80) return TRUE;

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == c->self_pid) return TRUE;

        wchar_t cls[64]{};
        GetClassNameW(hwnd, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"ApplicationFrameWindow") == 0) {
            if (wcscmp(cls, L"ApplicationFrameWindow") != 0) return TRUE;
        }

        std::wstring title(static_cast<size_t>(len), L'\0');
        GetWindowTextW(hwnd, title.data(), len + 1);

        std::wstring exe_path;
        std::wstring exe_name;
        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t pbuf[MAX_PATH]{};
            DWORD psz = MAX_PATH;
            if (QueryFullProcessImageNameW(hp, 0, pbuf, &psz)) {
                exe_path.assign(pbuf, psz);
                size_t sl = exe_path.find_last_of(L"\\/");
                exe_name = (sl == std::wstring::npos) ? exe_path : exe_path.substr(sl + 1);
            }
            CloseHandle(hp);
        }

        // Skip Overgrid itself
        std::string exe_utf8 = wide_to_utf8(exe_name);
        std::string exe_low = to_lower_ascii(exe_utf8);
        if (exe_low == "gridoverlay.exe" || exe_low == "textinputhost.exe" || exe_low == "searchhost.exe") {
            return TRUE;
        }

        CaptureSource s;
        s.is_monitor = false;
        s.id = "window:" + std::to_string(reinterpret_cast<uintptr_t>(hwnd)) + ":0";
        s.title = wide_to_utf8(title);
        s.subtitle = exe_utf8;
        s.pid = pid;
        s.hwnd = reinterpret_cast<uintptr_t>(hwnd);
        s.width = w;
        s.height = h;
        s.icon_cache_key = hash_u64(reinterpret_cast<uint64_t>(hwnd) ^ (static_cast<uint64_t>(pid) << 16));

        bool destroy_icon = false;
        HICON hicon = get_window_icon(hwnd, exe_path, destroy_icon);
        if (hicon) {
            extract_hicon_to_bgra(c->wic, hicon, 32, s.icon_bgra, s.icon_w, s.icon_h);
            if (destroy_icon) DestroyIcon(hicon);
        }

        c->list->push_back(std::move(s));
        return c->list->size() < 32 ? TRUE : FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return out;
}

std::vector<CaptureSource> SourceEnumerator::enumerate_all() {
    auto mons = enumerate_monitors();
    auto wins = enumerate_windows();
    mons.insert(mons.end(), std::make_move_iterator(wins.begin()), std::make_move_iterator(wins.end()));
    return mons;
}

} // namespace ogd
