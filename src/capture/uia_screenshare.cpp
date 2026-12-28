#include "capture/uia_screenshare.hpp"
#include "core/utf8.hpp"

#include <windows.h>
#include <ole2.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace ogd {

struct ManagedWorker {
    std::thread th;
    std::atomic<bool> done{ false };
};

static std::mutex g_worker_mu;
static std::vector<std::unique_ptr<ManagedWorker>> g_workers;
static std::atomic<bool> g_shutting_down{ false };
static HANDLE g_stop_event = nullptr;
static std::atomic<uint64_t> g_last_prewarm_ms{ 0 };

static bool sleep_cancelable(DWORD ms) {
    if (g_shutting_down.load(std::memory_order_acquire)) return false;
    HANDLE ev = g_stop_event;
    if (ev) {
        return WaitForSingleObject(ev, ms) == WAIT_TIMEOUT && !g_shutting_down.load(std::memory_order_acquire);
    }
    Sleep(ms);
    return !g_shutting_down.load(std::memory_order_acquire);
}

static void reap_finished_workers_locked() {
    auto it = g_workers.begin();
    while (it != g_workers.end()) {
        if ((*it)->done.load(std::memory_order_acquire)) {
            if ((*it)->th.joinable()) (*it)->th.join();
            it = g_workers.erase(it);
        } else {
            ++it;
        }
    }
}

static void launch_managed_worker(std::function<void()> fn) {
    std::lock_guard lk(g_worker_mu);
    reap_finished_workers_locked();
    if (g_shutting_down.load(std::memory_order_acquire)) return;
    auto w = std::make_unique<ManagedWorker>();
    ManagedWorker* raw = w.get();
    w->th = std::thread([raw, task = std::move(fn)] {
        task();
        raw->done.store(true, std::memory_order_release);
    });
    g_workers.push_back(std::move(w));
}

void UiaScreenShare::init() {
    std::lock_guard lk(g_worker_mu);
    g_shutting_down.store(false, std::memory_order_release);
    g_last_prewarm_ms.store(0, std::memory_order_relaxed);
    if (!g_stop_event) {
        g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(g_stop_event);
    }
}

void UiaScreenShare::shutdown() {
    g_shutting_down.store(true, std::memory_order_release);
    if (g_stop_event) SetEvent(g_stop_event);

    std::vector<std::unique_ptr<ManagedWorker>> to_join;
    {
        std::lock_guard lk(g_worker_mu);
        to_join.swap(g_workers);
    }
    for (auto& w : to_join) {
        if (w && w->th.joinable()) w->th.join();
    }

    std::lock_guard lk(g_worker_mu);
    if (g_stop_event) {
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
    }
}

static std::wstring to_lower_wide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) out.push_back(static_cast<wchar_t>(std::towlower(c)));
    return out;
}

HWND UiaScreenShare::find_discord_main_window() {
    struct Candidate {
        HWND hwnd = nullptr;
        int score = -1;
    };
    struct FindCtx {
        Candidate best{};
    } ctx{};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<FindCtx*>(lp);
        if (!IsWindow(hwnd)) return TRUE;

        wchar_t cls[64]{};
        GetClassNameW(hwnd, cls, 64);
        if (wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (!pid) return TRUE;
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hp) return TRUE;
        wchar_t pbuf[MAX_PATH]{};
        DWORD psz = MAX_PATH;
        bool is_disc = false;
        if (QueryFullProcessImageNameW(hp, 0, pbuf, &psz)) {
            std::wstring p = to_lower_wide(std::wstring_view(pbuf, psz));
            if (p.ends_with(L"\\discord.exe") || p.ends_with(L"\\discordptb.exe") ||
                p.ends_with(L"\\discordcanary.exe") || p.ends_with(L"\\vesktop.exe")) {
                is_disc = true;
            }
        }
        CloseHandle(hp);
        if (!is_disc) return TRUE;

        int len = GetWindowTextLengthW(hwnd);
        if (len <= 0) return TRUE;
        std::wstring title(static_cast<size_t>(len), L'\0');
        GetWindowTextW(hwnd, title.data(), len + 1);
        std::wstring low = to_lower_wide(title);

        if (low.find(L"discord overlay") != std::wstring::npos ||
            low.find(L"discord updater") != std::wstring::npos ||
            low.find(L"input trap") != std::wstring::npos) {
            return TRUE;
        }

        RECT rc{};
        GetWindowRect(hwnd, &rc);
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;

        int score = 0;
        if (IsWindowVisible(hwnd)) score += 100;
        if (low.find(L" - discord") != std::wstring::npos || low == L"discord") score += 60;
        if (w >= 400 && h >= 300) score += 40;
        if (!IsIconic(hwnd)) score += 10;

        if (score > c->best.score) {
            c->best = { hwnd, score };
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return ctx.best.hwnd;
}

bool UiaScreenShare::is_discord_running() {
    return find_discord_main_window() != nullptr;
}

static void force_foreground(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    else ShowWindow(hwnd, SW_SHOW);

    HWND fg = GetForegroundWindow();
    DWORD cur_tid = GetCurrentThreadId();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD dst_tid = GetWindowThreadProcessId(hwnd, nullptr);

    if (fg_tid && fg_tid != cur_tid) AttachThreadInput(cur_tid, fg_tid, TRUE);
    if (dst_tid && dst_tid != cur_tid && dst_tid != fg_tid) AttachThreadInput(cur_tid, dst_tid, TRUE);

    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);

    if (dst_tid && dst_tid != cur_tid && dst_tid != fg_tid) AttachThreadInput(cur_tid, dst_tid, FALSE);
    if (fg_tid && fg_tid != cur_tid) AttachThreadInput(cur_tid, fg_tid, FALSE);
}

void UiaScreenShare::focus_discord_window() {
    force_foreground(find_discord_main_window());
}

void UiaScreenShare::prewarm_accessibility_async() {
    if (g_shutting_down.load(std::memory_order_acquire)) return;
    uint64_t now = GetTickCount64();
    uint64_t prev = g_last_prewarm_ms.load(std::memory_order_relaxed);
    if (prev != 0 && (now - prev) < 20000ULL) return;
    if (!g_last_prewarm_ms.compare_exchange_strong(prev, now)) return;

    launch_managed_worker([] {
        if (g_shutting_down.load(std::memory_order_acquire)) return;
        HWND hwnd = find_discord_main_window();
        if (!hwnd || g_shutting_down.load(std::memory_order_acquire)) return;
        DWORD_PTR res = 0;
        SendMessageTimeoutW(hwnd, WM_GETOBJECT, 0, static_cast<LPARAM>(OBJID_CLIENT), SMTO_ABORTIFHUNG, 250, &res);
    });
}

std::string UiaScreenShare::format_keybind(uint32_t vk, uint32_t mods) {
    std::string out;
    if (mods & (1u << 1)) out += "Ctrl+";
    if (mods & (1u << 2)) out += "Alt+";
    if (mods & (1u << 0)) out += "Shift+";

    if (vk >= VK_F1 && vk <= VK_F24) {
        out += "F" + std::to_string(static_cast<int>(vk - VK_F1 + 1));
    } else if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        out.push_back(static_cast<char>(vk));
    } else {
        UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        wchar_t buf[32]{};
        if (sc && GetKeyNameTextW(static_cast<LONG>(sc << 16), buf, 32) > 0) {
            out += wide_to_utf8(buf);
        } else {
            out += "VK_" + std::to_string(vk);
        }
    }
    return out;
}

static bool send_key_combo(uint32_t vk, uint32_t mods) {
    if (vk == 0) return false;

    auto make_key_input = [](WORD key_vk, bool key_up) -> INPUT {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = key_vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(key_vk, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = key_up ? KEYEVENTF_KEYUP : 0;
        return in;
    };

    std::vector<WORD> mod_vks;
    if (mods & (1u << 1)) mod_vks.push_back(VK_LCONTROL);
    if (mods & (1u << 2)) mod_vks.push_back(VK_LMENU);
    if (mods & (1u << 0)) mod_vks.push_back(VK_LSHIFT);

    std::vector<INPUT> downs;
    for (WORD m : mod_vks) downs.push_back(make_key_input(m, false));
    downs.push_back(make_key_input(static_cast<WORD>(vk), false));

    UINT sent_down = SendInput(static_cast<UINT>(downs.size()), downs.data(), sizeof(INPUT));
    Sleep(35);

    std::vector<INPUT> ups;
    ups.push_back(make_key_input(static_cast<WORD>(vk), true));
    for (auto it = mod_vks.rbegin(); it != mod_vks.rend(); ++it) {
        ups.push_back(make_key_input(*it, true));
    }
    UINT sent_up = SendInput(static_cast<UINT>(ups.size()), ups.data(), sizeof(INPUT));
    return sent_down == downs.size() && sent_up == ups.size();
}

void UiaScreenShare::trigger_discord_keybind_async(uint32_t vk, uint32_t mods, uintptr_t focus_target, ResultCallback on_done) {
    launch_managed_worker([vk, mods, focus_target, cb = std::move(on_done)] {
        if (g_shutting_down.load(std::memory_order_acquire)) return;
        if (focus_target != 0) {
            HWND target_hwnd = reinterpret_cast<HWND>(focus_target);
            if (IsWindow(target_hwnd)) {
                force_foreground(target_hwnd);
                if (!sleep_cancelable(65)) return;
            }
        }
        bool ok = send_key_combo(vk, mods);
        if (cb && !g_shutting_down.load(std::memory_order_acquire)) {
            std::string lbl = format_keybind(vk, mods);
            cb(ok, ok ? ("Отправлен хоткей Discord (" + lbl + ")") : ("Не удалось отправить " + lbl));
        }
    });
}

void UiaScreenShare::send_bind_key_after_delay_async(uint32_t vk, uint32_t mods, int delay_sec,
                                                     CountdownCallback on_tick, ResultCallback on_done) {
    int total = std::clamp(delay_sec, 1, 10);
    launch_managed_worker([vk, mods, total, tick = std::move(on_tick), cb = std::move(on_done)] {
        for (int s = total; s >= 1; --s) {
            if (g_shutting_down.load(std::memory_order_acquire)) return;
            if (tick) tick(s);
            if (!sleep_cancelable(1000)) return;
        }
        if (g_shutting_down.load(std::memory_order_acquire)) return;
        if (tick) tick(0);
        bool ok = send_key_combo(vk, mods);
        if (cb && !g_shutting_down.load(std::memory_order_acquire)) {
            std::string lbl = format_keybind(vk, mods);
            cb(ok, ok ? ("Клавиша " + lbl + " отправлена — сохраните бинд в Discord!")
                      : ("Не удалось отправить " + lbl));
        }
    });
}

static bool click_rect_real(const RECT& rc) {
    if (rc.right <= rc.left || rc.bottom <= rc.top) return false;
    int cx = (rc.left + rc.right) / 2;
    int cy = (rc.top + rc.bottom) / 2;
    POINT old_pt{};
    GetCursorPos(&old_pt);

    SetCursorPos(cx, cy);
    Sleep(20);
    INPUT in[2]{};
    in[0].type = INPUT_MOUSE;
    in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    in[1].type = INPUT_MOUSE;
    in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(2, in, sizeof(INPUT));
    Sleep(30);

    SetCursorPos(old_pt.x, old_pt.y);
    return true;
}

// Prefer UIA InvokePattern / SelectionItemPattern / LegacyIAccessible over mouse-cursor hijacking
// so topmost overlays and Per-Monitor DPI scaling never intercept or offset the click.
static bool invoke_element_smart(IUIAutomationElement* el) {
    if (!el) return false;

    ComPtr<IUIAutomationInvokePattern> inv;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&inv))) && inv) {
        if (SUCCEEDED(inv->Invoke())) return true;
    }

    ComPtr<IUIAutomationSelectionItemPattern> sel;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(&sel))) && sel) {
        if (SUCCEEDED(sel->Select())) return true;
    }

    ComPtr<IUIAutomationLegacyIAccessiblePattern> legacy;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_PPV_ARGS(&legacy))) && legacy) {
        if (SUCCEEDED(legacy->DoDefaultAction())) return true;
    }

    RECT rc{};
    if (SUCCEEDED(el->get_CurrentBoundingRectangle(&rc)) && rc.right > rc.left && rc.bottom > rc.top) {
        return click_rect_real(rc);
    }
    return false;
}

static ComPtr<IUIAutomationElement> find_modal_root(IUIAutomation* uia, IUIAutomationElement* root) {
    VARIANT vrole{};
    vrole.vt = VT_BSTR;
    vrole.bstrVal = SysAllocString(L"dialog");
    ComPtr<IUIAutomationCondition> cond;
    HRESULT hr = uia->CreatePropertyCondition(UIA_AriaRolePropertyId, vrole, &cond);
    SysFreeString(vrole.bstrVal);
    if (FAILED(hr) || !cond) return nullptr;

    ComPtr<IUIAutomationElementArray> arr;
    if (SUCCEEDED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) && arr) {
        int count = 0;
        arr->get_Length(&count);
        for (int i = count - 1; i >= 0; --i) {
            ComPtr<IUIAutomationElement> dlg;
            if (FAILED(arr->GetElement(i, &dlg)) || !dlg) continue;
            RECT rc{};
            if (SUCCEEDED(dlg->get_CurrentBoundingRectangle(&rc)) &&
                (rc.right - rc.left) >= 300 && (rc.bottom - rc.top) >= 220) {
                return dlg;
            }
        }
    }
    return nullptr;
}

static ComPtr<IUIAutomationElement> find_in_stream_modal(
    IUIAutomation* uia,
    IUIAutomationElement* root,
    const RECT& win_rc,
    const std::vector<std::wstring>& needles,
    CONTROLTYPEID required_type /* 0 = any */,
    bool exact_match = false) {

    ComPtr<IUIAutomationElement> scope = find_modal_root(uia, root);
    bool have_dialog = (scope != nullptr);
    if (!scope) scope = root;

    ComPtr<IUIAutomationCondition> cond;
    if (required_type != 0) {
        VARIANT vt{};
        vt.vt = VT_I4;
        vt.lVal = required_type;
        if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &cond)) || !cond) return nullptr;
    } else {
        if (FAILED(uia->CreateTrueCondition(&cond)) || !cond) return nullptr;
    }

    ComPtr<IUIAutomationElementArray> arr;
    if (FAILED(scope->FindAll(TreeScope_Descendants, cond.Get(), &arr)) || !arr) return nullptr;

    int count = 0;
    arr->get_Length(&count);
    for (int i = count - 1; i >= 0; --i) {
        ComPtr<IUIAutomationElement> el;
        if (FAILED(arr->GetElement(i, &el)) || !el) continue;

        RECT rc{};
        if (FAILED(el->get_CurrentBoundingRectangle(&rc)) || rc.right <= rc.left || rc.bottom <= rc.top) continue;

        if (!have_dialog) {
            if (rc.left < win_rc.left + 300 || rc.bottom > win_rc.bottom - 85 || rc.top < win_rc.top + 45) {
                continue;
            }
        }

        BSTR name_bstr = nullptr;
        if (SUCCEEDED(el->get_CurrentName(&name_bstr)) && name_bstr) {
            std::wstring name = to_lower_wide(name_bstr);
            SysFreeString(name_bstr);
            if (name.find(L"профиль") != std::wstring::npos || name.find(L"profile") != std::wstring::npos) {
                continue;
            }
            for (const auto& needle : needles) {
                if (needle.empty()) continue;
                bool matched = exact_match ? (name == needle) : (name.find(needle) != std::wstring::npos);
                if (matched) return el;
            }
        }
    }
    return nullptr;
}

struct ButtonEntry {
    ComPtr<IUIAutomationElement> el;
    std::wstring name_low;
    RECT rc{};
};

static std::vector<ButtonEntry> collect_buttons(IUIAutomation* uia, IUIAutomationElement* root, HWND hwnd) {
    DWORD_PTR res = 0;
    SendMessageTimeoutW(hwnd, WM_GETOBJECT, 0, static_cast<LPARAM>(OBJID_CLIENT), SMTO_ABORTIFHUNG, 400, &res);

    ComPtr<IUIAutomationCondition> cond;
    VARIANT vt{};
    vt.vt = VT_I4;
    vt.lVal = UIA_ButtonControlTypeId;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &cond)) || !cond) return {};

    std::vector<ButtonEntry> out;
    for (int attempt = 0; attempt < 6; ++attempt) {
        out.clear();
        ComPtr<IUIAutomationElementArray> arr;
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) && arr) {
            int count = 0;
            arr->get_Length(&count);
            out.reserve(static_cast<size_t>(count));
            for (int i = 0; i < count; ++i) {
                ComPtr<IUIAutomationElement> el;
                if (FAILED(arr->GetElement(i, &el)) || !el) continue;
                ButtonEntry be;
                be.el = el;
                BSTR bname = nullptr;
                if (SUCCEEDED(el->get_CurrentName(&bname)) && bname) {
                    be.name_low = to_lower_wide(bname);
                    SysFreeString(bname);
                }
                el->get_CurrentBoundingRectangle(&be.rc);
                out.push_back(std::move(be));
            }
        }
        if (out.size() >= 12) break;
        if (attempt == 1 || attempt == 3) {
            SendMessageTimeoutW(hwnd, WM_GETOBJECT, 0, static_cast<LPARAM>(OBJID_CLIENT), SMTO_ABORTIFHUNG, 300, &res);
        }
        if (!sleep_cancelable(140)) break;
    }
    return out;
}

static ComPtr<IUIAutomationElement> locate_screen_share_button(
    const std::vector<ButtonEntry>& btns,
    const CaptureSource* target,
    bool& out_direct_game_stream) {

    out_direct_game_stream = false;

    // 1. Direct 1-click "Транслировать <App>" / "Stream <App>" button in Discord's activity bar
    if (target && !target->is_monitor && !target->title.empty()) {
        std::wstring app_low = to_lower_wide(utf8_to_wide(target->title));
        std::wstring exe_low = to_lower_wide(utf8_to_wide(target->subtitle));
        if (auto dot = exe_low.rfind(L".exe"); dot != std::wstring::npos) exe_low.resize(dot);

        for (const auto& b : btns) {
            std::wstring game_name;
            if (b.name_low.starts_with(L"транслировать ")) game_name = b.name_low.substr(14);
            else if (b.name_low.starts_with(L"stream ")) game_name = b.name_low.substr(7);
            if (game_name.size() < 3) continue;

            if ((!app_low.empty() && (app_low.find(game_name) != std::wstring::npos || game_name.find(app_low) != std::wstring::npos)) ||
                (!exe_low.empty() && (exe_low.find(game_name) != std::wstring::npos || game_name.find(exe_low) != std::wstring::npos))) {
                out_direct_game_stream = true;
                return b.el;
            }
        }
    }

    // 2. Explicit accessible name match for the voice-bar "Share Your Screen" button
    static const wchar_t* kNames[] = {
        L"share your screen",
        L"демонстрация экрана",
        L"поделиться экраном",
        L"поделиться своим экраном",
        L"показать экран"
    };
    for (const auto& b : btns) {
        for (const wchar_t* n : kNames) {
            if (b.name_low.find(n) != std::wstring::npos) return b.el;
        }
    }

    // 3. Structural match for modern Discord voice action row:
    //    [0] Camera, [1] Screen Share, [2] Activities, [3] "Открыть звуковую панель" / "Open Soundboard"
    const ButtonEntry* soundboard = nullptr;
    const ButtonEntry* disconnect = nullptr;
    for (const auto& b : btns) {
        if (!soundboard && (b.name_low.find(L"звуковую панель") != std::wstring::npos ||
                            b.name_low.find(L"soundboard") != std::wstring::npos)) {
            soundboard = &b;
        }
        if (!disconnect && (b.name_low == L"отключиться" || b.name_low == L"disconnect" ||
                            b.name_low.find(L"отключиться") != std::wstring::npos)) {
            disconnect = &b;
        }
    }

    std::vector<const ButtonEntry*> row;
    if (soundboard && (soundboard->rc.bottom > soundboard->rc.top)) {
        for (const auto& b : btns) {
            if (&b == soundboard) continue;
            int bh = b.rc.bottom - b.rc.top;
            int bw = b.rc.right - b.rc.left;
            if (bh >= 20 && bh <= 52 && bw >= 36 && bw <= 120 &&
                std::abs(b.rc.top - soundboard->rc.top) <= 8 &&
                b.rc.right <= soundboard->rc.left + 12) {
                row.push_back(&b);
            }
        }
    } else if (disconnect && (disconnect->rc.bottom > disconnect->rc.top)) {
        for (const auto& b : btns) {
            if (&b == disconnect) continue;
            int bh = b.rc.bottom - b.rc.top;
            int bw = b.rc.right - b.rc.left;
            if (bh >= 20 && bh <= 52 && bw >= 36 && bw <= 120 &&
                b.rc.top >= disconnect->rc.bottom + 2 &&
                b.rc.top <= disconnect->rc.bottom + 36 &&
                b.rc.right <= disconnect->rc.right + 16) {
                row.push_back(&b);
            }
        }
    }

    if (row.size() >= 2) {
        std::sort(row.begin(), row.end(), [](const ButtonEntry* a, const ButtonEntry* b) {
            return a->rc.left < b->rc.left;
        });
        return row[1]->el;
    }

    return nullptr;
}

static void run_smart_uia_open(const CaptureSource* target, const StreamSettings* settings, UiaScreenShare::ResultCallback cb) {
    CaptureSource tgt_copy{};
    StreamSettings cfg_copy{};
    bool has_target = (target != nullptr);
    if (has_target) tgt_copy = *target;
    if (settings) cfg_copy = *settings;

    launch_managed_worker([has_target, tgt_copy = std::move(tgt_copy), cfg_copy, cb = std::move(cb)] {
        if (g_shutting_down.load(std::memory_order_acquire)) return;
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HWND hwnd = UiaScreenShare::find_discord_main_window();
        if (!hwnd) {
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(false, "Главное окно Discord не найдено");
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        HWND prev_fg = GetForegroundWindow();
        bool was_minimized = IsIconic(hwnd) != FALSE;

        auto restore_user_focus = [&] {
            if (was_minimized) ShowWindow(hwnd, SW_MINIMIZE);
            if (prev_fg && prev_fg != hwnd && IsWindow(prev_fg)) force_foreground(prev_fg);
        };

        force_foreground(hwnd);
        if (!sleep_cancelable(160)) {
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        RECT win_rc{};
        GetWindowRect(hwnd, &win_rc);

        ComPtr<IUIAutomation> uia;
        ComPtr<IUIAutomationElement> root;
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia ||
            FAILED(uia->ElementFromHandle(hwnd, &root)) || !root) {
            restore_user_focus();
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(false, "Не удалось подключиться к UI Discord");
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        auto btns = collect_buttons(uia.Get(), root.Get(), hwnd);
        if (g_shutting_down.load(std::memory_order_acquire)) {
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }
        bool direct_stream = false;
        auto share_btn = locate_screen_share_button(btns, has_target ? &tgt_copy : nullptr, direct_stream);
        if (!share_btn || !invoke_element_smart(share_btn.Get())) {
            restore_user_focus();
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(false, "Кнопка «Демонстрация экрана» не найдена (подключитесь к голосовому каналу)");
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        if (direct_stream) {
            sleep_cancelable(120);
            restore_user_focus();
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(true, "Запущена трансляция: " + tgt_copy.title);
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        // If user only asked to open the picker (no specific target), stop here with Discord focused
        if (!has_target) {
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(true, "Выберите экран или окно в открывшемся окне Discord");
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        // Auto-select ANY specific chosen window or monitor inside Discord's Go Live modal using InvokePattern
        bool modal_ready = false;
        for (int w = 0; w < 15 && !g_shutting_down.load(std::memory_order_acquire); ++w) {
            if (find_modal_root(uia.Get(), root.Get()) != nullptr ||
                find_in_stream_modal(uia.Get(), root.Get(), win_rc,
                    { L"экраны", L"screens", L"приложения", L"applications", L"окна", L"windows" }, 0) != nullptr) {
                modal_ready = true;
                break;
            }
            if (!sleep_cancelable(100)) break;
        }

        bool started = false;
        if (modal_ready && !g_shutting_down.load(std::memory_order_acquire)) {
            if (tgt_copy.is_monitor) {
                auto tab = find_in_stream_modal(uia.Get(), root.Get(), win_rc, { L"экраны", L"screens" }, UIA_TabItemControlTypeId);
                if (!tab) tab = find_in_stream_modal(uia.Get(), root.Get(), win_rc, { L"экраны", L"screens" }, 0, true);
                if (tab) {
                    invoke_element_smart(tab.Get());
                    sleep_cancelable(220);
                }

                int idx = 1;
                if (tgt_copy.id.starts_with("screen:")) idx = std::atoi(tgt_copy.id.c_str() + 7) + 1;
                std::wstring s_ru = L"экран " + std::to_wstring(idx);
                std::wstring s_en = L"screen " + std::to_wstring(idx);
                auto item = find_in_stream_modal(uia.Get(), root.Get(), win_rc, { s_ru, s_en, L"экран", L"screen" }, 0);
                if (item) {
                    invoke_element_smart(item.Get());
                    sleep_cancelable(220);
                }
            } else {
                auto tab = find_in_stream_modal(uia.Get(), root.Get(), win_rc,
                    { L"приложения", L"applications", L"окна", L"windows" }, UIA_TabItemControlTypeId);
                if (!tab) tab = find_in_stream_modal(uia.Get(), root.Get(), win_rc,
                    { L"приложения", L"applications", L"окна", L"windows" }, 0, true);
                if (tab) {
                    invoke_element_smart(tab.Get());
                    sleep_cancelable(240);
                }

                std::wstring title_low = to_lower_wide(utf8_to_wide(tgt_copy.title));
                std::wstring title_short = title_low.substr(0, std::min<size_t>(22, title_low.size()));
                std::wstring sub_low = to_lower_wide(utf8_to_wide(tgt_copy.subtitle));
                if (auto dot = sub_low.rfind(L".exe"); dot != std::wstring::npos) sub_low.resize(dot);

                // Retry briefly while Discord populates WGC window thumbnails
                ComPtr<IUIAutomationElement> item;
                for (int r = 0; r < 5 && !item && !g_shutting_down.load(std::memory_order_acquire); ++r) {
                    item = find_in_stream_modal(uia.Get(), root.Get(), win_rc, { title_low, title_short, sub_low }, 0);
                    if (!item) sleep_cancelable(120);
                }
                if (item) {
                    invoke_element_smart(item.Get());
                    sleep_cancelable(220);
                }
            }

            // Apply resolution/FPS preset if present
            if (cfg_copy.resolution == 720 || cfg_copy.resolution == 1080) {
                std::wstring res_s = std::to_wstring(cfg_copy.resolution) + L"p";
                if (auto rb = find_in_stream_modal(uia.Get(), root.Get(), win_rc, { res_s }, UIA_ButtonControlTypeId)) {
                    invoke_element_smart(rb.Get());
                    sleep_cancelable(60);
                }
            }
            if (cfg_copy.fps == 30 || cfg_copy.fps == 60) {
                std::wstring fps_s = std::to_wstring(cfg_copy.fps);
                if (auto fb = find_in_stream_modal(uia.Get(), root.Get(), win_rc, { fps_s + L" fps", fps_s }, UIA_ButtonControlTypeId, true)) {
                    invoke_element_smart(fb.Get());
                    sleep_cancelable(60);
                }
            }

            // Click "Прямой эфир" / "Go Live"
            for (int t = 0; t < 6 && !started && !g_shutting_down.load(std::memory_order_acquire); ++t) {
                auto go_live = find_in_stream_modal(uia.Get(), root.Get(), win_rc, {
                    L"прямой эфир",
                    L"go live",
                    L"начать стрим",
                    L"начать трансляцию",
                    L"поделиться"
                }, UIA_ButtonControlTypeId);
                if (go_live && invoke_element_smart(go_live.Get())) {
                    started = true;
                    break;
                }
                sleep_cancelable(100);
            }
        }

        if (started) {
            sleep_cancelable(120);
            restore_user_focus();
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(true, "Демонстрация запущена: " + tgt_copy.title);
        } else {
            // Safe fallback: leave Discord focused right on the open Go Live picker so user finishes in 1 click!
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) {
                cb(true, "Выберите «" + tgt_copy.title + "» в открывшемся окне Discord");
            }
        }

        if (SUCCEEDED(hr)) CoUninitialize();
    });
}

void UiaScreenShare::start_stream_smart_async(const CaptureSource& target, const StreamSettings& settings, ResultCallback on_done) {
    run_smart_uia_open(&target, &settings, std::move(on_done));
}

void UiaScreenShare::open_picker_async(ResultCallback on_done) {
    run_smart_uia_open(nullptr, nullptr, std::move(on_done));
}

void UiaScreenShare::stop_stream_async(ResultCallback on_done) {
    launch_managed_worker([cb = std::move(on_done)] {
        if (g_shutting_down.load(std::memory_order_acquire)) return;
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HWND hwnd = find_discord_main_window();
        if (!hwnd) {
            if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(false, "Главное окно Discord не найдено");
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        HWND prev_fg = GetForegroundWindow();
        bool was_minimized = IsIconic(hwnd) != FALSE;

        force_foreground(hwnd);
        if (!sleep_cancelable(160)) {
            if (SUCCEEDED(hr)) CoUninitialize();
            return;
        }

        ComPtr<IUIAutomation> uia;
        ComPtr<IUIAutomationElement> root;
        bool stopped = false;
        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) && uia &&
            SUCCEEDED(uia->ElementFromHandle(hwnd, &root)) && root) {
            auto btns = collect_buttons(uia.Get(), root.Get(), hwnd);
            for (const auto& b : btns) {
                if (b.name_low.find(L"прекратить стрим") != std::wstring::npos ||
                    b.name_low.find(L"остановить стрим") != std::wstring::npos ||
                    b.name_low.find(L"прекратить трансляцию") != std::wstring::npos ||
                    b.name_low.find(L"остановить трансляцию") != std::wstring::npos ||
                    b.name_low.find(L"остановить демонстрацию") != std::wstring::npos ||
                    b.name_low.find(L"stop streaming") != std::wstring::npos) {
                    stopped = invoke_element_smart(b.el.Get());
                    if (stopped) break;
                }
            }
        }

        sleep_cancelable(100);
        if (was_minimized) ShowWindow(hwnd, SW_MINIMIZE);
        if (prev_fg && prev_fg != hwnd && IsWindow(prev_fg)) force_foreground(prev_fg);

        if (cb && !g_shutting_down.load(std::memory_order_acquire)) cb(stopped, stopped ? "Демонстрация остановлена" : "Активный стрим не найден");
        if (SUCCEEDED(hr)) CoUninitialize();
    });
}

} // namespace ogd
