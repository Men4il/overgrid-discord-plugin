#include "ui/rpc_setup_dialog.hpp"
#include "core/utf8.hpp"
#include "discord/oauth_pkce.hpp"

#include <dwmapi.h>
#include <shellapi.h>
#include <string>

namespace ogd {

static constexpr int IDC_CLIENT_ID    = 1001;
static constexpr int IDC_REDIRECT_RO  = 1002;
static constexpr int IDC_CHK_RPC      = 1003;
static constexpr int IDC_BTN_COPY_URI = 1004;
static constexpr int IDC_BTN_PORTAL   = 1005;
static constexpr int IDC_BTN_LOGIN    = 1006;
static constexpr int IDC_BTN_LOGOUT   = 1007;

static HWND g_dlg_hwnd = nullptr;
static HBRUSH g_bg_brush = nullptr;
static HBRUSH g_edit_brush = nullptr;
static HFONT g_font = nullptr;
static HFONT g_font_bold = nullptr;
static DiscordHub* g_hub = nullptr;

static std::string get_ctrl_utf8(HWND parent, int id) {
    HWND h = GetDlgItem(parent, id);
    if (!h) return {};
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring ws(static_cast<size_t>(len), L'\0');
    GetWindowTextW(h, ws.data(), len + 1);
    while (!ws.empty() && (ws.front() == L' ' || ws.front() == L'\t' || ws.front() == L'\r' || ws.front() == L'\n')) ws.erase(ws.begin());
    while (!ws.empty() && (ws.back() == L' ' || ws.back() == L'\t' || ws.back() == L'\r' || ws.back() == L'\n')) ws.pop_back();
    return wide_to_utf8(ws);
}

static void copy_text_to_clipboard(HWND owner, const wchar_t* text) {
    if (!text) return;
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* dst = GlobalLock(mem);
        if (dst) {
            memcpy(dst, text, bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
    }
    CloseClipboard();
}

static LRESULT CALLBACK rpc_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CTLCOLORDLG:
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, RGB(232, 235, 240));
            SetBkColor(hdc, RGB(22, 24, 31));
            return reinterpret_cast<LRESULT>(g_bg_brush);
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, RGB(242, 243, 245));
            SetBkColor(hdc, RGB(34, 37, 47));
            return reinterpret_cast<LRESULT>(g_edit_brush);
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == IDC_BTN_PORTAL) {
                ShellExecuteW(hwnd, L"open", L"https://discord.com/developers/applications", nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            if (id == IDC_BTN_COPY_URI) {
                std::wstring wuri = utf8_to_wide(OAuthPkceClient::kRedirectUri);
                copy_text_to_clipboard(hwnd, wuri.c_str());
                SetDlgItemTextW(hwnd, IDC_BTN_COPY_URI, L"Скопировано ✓");
                return 0;
            }
            if (id == IDC_BTN_LOGOUT && g_hub) {
                g_hub->logout_discord();
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == IDC_BTN_LOGIN && g_hub) {
                std::string cid = get_ctrl_utf8(hwnd, IDC_CLIENT_ID);
                if (cid.empty()) {
                    MessageBoxW(hwnd,
                                L"Введите Client ID вашего приложения Discord (Client Secret больше не нужен — используется OAuth2 PKCE).",
                                L"Overgrid Discord", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
                    return 0;
                }
                bool rpc_scopes = (IsDlgButtonChecked(hwnd, IDC_CHK_RPC) == BST_CHECKED);
                g_hub->start_discord_login(cid, rpc_scopes);
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            g_dlg_hwnd = nullptr;
            if (g_bg_brush)   { DeleteObject(g_bg_brush); g_bg_brush = nullptr; }
            if (g_edit_brush) { DeleteObject(g_edit_brush); g_edit_brush = nullptr; }
            if (g_font)       { DeleteObject(g_font); g_font = nullptr; }
            if (g_font_bold)  { DeleteObject(g_font_bold); g_font_bold = nullptr; }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HMODULE rpc_dlg_dll_module() {
    HMODULE hm = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&rpc_dlg_dll_module),
        &hm);
    return hm ? hm : GetModuleHandleW(nullptr);
}

static const wchar_t* kRpcDlgClass = L"OvergridDiscordOAuthDlg";

void RpcSetupDialog::show(DiscordHub& hub) {
    if (g_dlg_hwnd && IsWindow(g_dlg_hwnd)) {
        SetForegroundWindow(g_dlg_hwnd);
        return;
    }
    g_hub = &hub;

    HINSTANCE hinst = rpc_dlg_dll_module();
    UnregisterClassW(kRpcDlgClass, hinst);
    UnregisterClassW(kRpcDlgClass, GetModuleHandleW(nullptr));
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = rpc_dlg_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kRpcDlgClass;
    RegisterClassExW(&wc);

    g_bg_brush = CreateSolidBrush(RGB(22, 24, 31));
    g_edit_brush = CreateSolidBrush(RGB(34, 37, 47));
    g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    g_font_bold = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    auto snap = hub.snapshot();
    auto cfg = hub.config().get();
    bool logged_in = snap->oauth_logged_in;

    int w = 468, h = logged_in ? 332 : 300;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    g_dlg_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_DLGMODALFRAME,
        kRpcDlgClass, L"Overgrid Discord — Авторизация (OAuth2 PKCE)",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        sx, sy, w, h, nullptr, nullptr, hinst, nullptr);
    if (!g_dlg_hwnd) return;

    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_dlg_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));

    auto add_lbl = [&](const std::wstring& txt, int x, int y, int cw, int ch, bool bold = false) {
        HWND c = CreateWindowExW(0, L"STATIC", txt.c_str(), WS_CHILD | WS_VISIBLE, x, y, cw, ch, g_dlg_hwnd, nullptr, hinst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_font_bold : g_font), TRUE);
    };
    auto add_edit = [&](int id, const std::string& val, int x, int y, int cw, int ch, bool ro = false) {
        DWORD st = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | (ro ? ES_READONLY : 0);
        HWND c = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", utf8_to_wide(val).c_str(), st, x, y, cw, ch, g_dlg_hwnd,
                                 reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), hinst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    };
    auto add_btn = [&](int id, const wchar_t* txt, int x, int y, int cw, int ch, bool def = false) {
        DWORD st = WS_CHILD | WS_VISIBLE | WS_TABSTOP | (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON);
        HWND c = CreateWindowExW(0, L"BUTTON", txt, st, x, y, cw, ch, g_dlg_hwnd,
                                 reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), hinst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    };

    int y = 14;
    add_lbl(L"Авторизация через браузер Discord (без Client Secret)", 18, y, 424, 22, true);
    y += 26;

    if (logged_in) {
        std::wstring who = snap->self_username.empty()
            ? L"Статус: вход выполнен"
            : (L"Аккаунт: @" + utf8_to_wide(snap->self_username));
        add_lbl(who, 18, y, 290, 22, false);
        add_btn(IDC_BTN_LOGOUT, L"Выйти", 334, y - 3, 108, 26);
        y += 32;
    }

    add_lbl(L"Укажите Client ID приложения Discord один раз (OAuth2 → Public Client),\nзатем нажмите «Войти через Discord» — браузер выполнит вход в 1 клик:", 18, y, 428, 36);
    y += 44;

    add_lbl(L"Client ID приложения Discord:", 18, y, 240, 18);
    y += 20;
    add_edit(IDC_CLIENT_ID, cfg.rpc_client_id, 18, y, 424, 26);
    y += 34;

    add_lbl(L"Redirect URI (добавьте в OAuth2 → Redirects):", 18, y, 320, 18);
    y += 20;
    add_edit(IDC_REDIRECT_RO, OAuthPkceClient::kRedirectUri, 18, y, 304, 26, true);
    add_btn(IDC_BTN_COPY_URI, L"Копировать", 330, y, 112, 26);
    y += 36;

    HWND chk = CreateWindowExW(0, L"BUTTON", L"Запросить права управления голосом (RPC)",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                               18, y, 360, 22, g_dlg_hwnd,
                               reinterpret_cast<HMENU>(static_cast<intptr_t>(IDC_CHK_RPC)), hinst, nullptr);
    SendMessageW(chk, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    CheckDlgButton(g_dlg_hwnd, IDC_CHK_RPC, cfg.request_rpc_scopes ? BST_CHECKED : BST_UNCHECKED);
    y += 34;

    add_btn(IDC_BTN_PORTAL, L"Developer Portal...", 18, y, 146, 32);
    add_btn(IDC_BTN_LOGIN,  L"Войти через Discord", 232, y, 210, 32, true);

    ShowWindow(g_dlg_hwnd, SW_SHOW);
    UpdateWindow(g_dlg_hwnd);
}

void RpcSetupDialog::close_if_open() {
    if (g_dlg_hwnd && IsWindow(g_dlg_hwnd)) {
        DestroyWindow(g_dlg_hwnd);
    }
    g_dlg_hwnd = nullptr;
    g_hub = nullptr;
    UnregisterClassW(kRpcDlgClass, rpc_dlg_dll_module());
}

} // namespace ogd
