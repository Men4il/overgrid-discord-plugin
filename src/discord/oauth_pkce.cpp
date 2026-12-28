#include "discord/oauth_pkce.hpp"
#include "core/json.hpp"
#include "core/utf8.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <chrono>
#include <cstdio>
#include <cstring>

namespace ogd {

static int64_t oauth_unix_now() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

OAuthPkceClient::OAuthPkceClient() = default;

OAuthPkceClient::~OAuthPkceClient() {
    cancel();
}

void OAuthPkceClient::cancel() {
    cancel_req_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
    active_.store(false, std::memory_order_relaxed);
}

std::string OAuthPkceClient::base64url_encode(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    DWORD b64_len = 0;
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &b64_len)) {
        return {};
    }
    std::string s(b64_len, '\0');
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, s.data(), &b64_len)) {
        return {};
    }
    while (!s.empty() && s.back() == '\0') s.pop_back();
    for (char& c : s) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}

std::string OAuthPkceClient::generate_code_verifier() {
    uint8_t rnd[32]{};
    BCryptGenRandom(nullptr, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return base64url_encode(rnd, sizeof(rnd));
}

std::string OAuthPkceClient::compute_code_challenge_s256(const std::string& verifier) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    uint8_t digest[32]{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        BCRYPT_HASH_HANDLE hash = nullptr;
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(verifier.data())),
                           static_cast<ULONG>(verifier.size()), 0);
            BCryptFinishHash(hash, digest, sizeof(digest), 0);
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return base64url_encode(digest, sizeof(digest));
}

std::string OAuthPkceClient::url_encode(std::string_view s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3 / 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

std::string OAuthPkceClient::url_decode(std::string_view s) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

bool OAuthPkceClient::http_request(const std::wstring& method,
                                   const std::wstring& host,
                                   const std::wstring& path,
                                   const std::wstring& extra_headers,
                                   const std::string& body,
                                   std::string& out_resp,
                                   int& out_status) {
    out_resp.clear();
    out_status = 0;

    HINTERNET sess = WinHttpOpen(L"OvergridDiscord/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess) return false;
    WinHttpSetTimeouts(sess, 6000, 6000, 10000, 10000);

    HINTERNET conn = WinHttpConnect(sess, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) { WinHttpCloseHandle(sess); return false; }

    HINTERNET req = WinHttpOpenRequest(conn, method.c_str(), path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); WinHttpCloseHandle(sess); return false; }

    LPCWSTR hdrs = extra_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extra_headers.c_str();
    DWORD hdr_len = extra_headers.empty() ? 0 : static_cast<DWORD>(extra_headers.size());
    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    DWORD body_len = static_cast<DWORD>(body.size());

    bool ok = false;
    if (WinHttpSendRequest(req, hdrs, hdr_len, body_ptr, body_len, body_len, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        out_status = static_cast<int>(status);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0 && out_resp.size() < 4 * 1024 * 1024) {
            size_t prev = out_resp.size();
            out_resp.resize(prev + avail);
            DWORD rd = 0;
            if (!WinHttpReadData(req, out_resp.data() + prev, avail, &rd)) break;
            out_resp.resize(prev + rd);
        }
        ok = (out_status >= 200 && out_status < 300);
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(sess);
    return ok;
}

bool OAuthPkceClient::refresh_public_token(const std::string& client_id,
                                           const std::string& refresh_token,
                                           std::string& out_access,
                                           std::string& out_refresh,
                                           int64_t& out_expires_at,
                                           std::string& out_err) {
    if (client_id.empty() || refresh_token.empty()) return false;
    std::string body = "client_id=" + url_encode(client_id) +
                       "&grant_type=refresh_token" +
                       "&refresh_token=" + url_encode(refresh_token);
    std::string resp;
    int status = 0;
    if (!http_request(L"POST", L"discord.com", L"/api/oauth2/token",
                      L"Content-Type: application/x-www-form-urlencoded\r\n", body, resp, status)) {
        out_err = "HTTP " + std::to_string(status);
        return false;
    }
    Json j;
    if (!Json::parse(resp, j) || !j.is_object()) {
        out_err = "Invalid token JSON";
        return false;
    }
    out_access = j.get("access_token").as_string();
    out_refresh = j.get("refresh_token").as_string();
    out_expires_at = oauth_unix_now() + j.get("expires_in").as_i64(604800);
    return !out_access.empty();
}

bool OAuthPkceClient::fetch_user_profile_and_guilds(const std::string& access_token,
                                                    OAuthSessionResult& io_res) {
    if (access_token.empty()) return false;
    std::wstring auth_hdr = L"Authorization: Bearer " + utf8_to_wide(access_token) + L"\r\n";

    std::string resp;
    int status = 0;
    if (!http_request(L"GET", L"discord.com", L"/api/v10/users/@me", auth_hdr, {}, resp, status)) {
        return false;
    }
    Json u;
    if (Json::parse(resp, u) && u.is_object()) {
        io_res.user_id = u.get("id").as_string();
        io_res.username = u.get("username").as_string();
        std::string gname = u.get("global_name").as_string();
        io_res.display_name = gname.empty() ? io_res.username : gname;
        std::string av = u.get("avatar").as_string();
        if (!io_res.user_id.empty() && !av.empty()) {
            io_res.avatar_url = "https://cdn.discordapp.com/avatars/" + io_res.user_id + "/" + av + ".png?size=64";
        }
    }

    // Fetch guilds list if `guilds` scope was granted
    std::string gresp;
    int gstatus = 0;
    if (http_request(L"GET", L"discord.com", L"/api/v10/users/@me/guilds", auth_hdr, {}, gresp, gstatus)) {
        Json arr;
        if (Json::parse(gresp, arr) && arr.is_array()) {
            io_res.guilds.clear();
            for (const auto& jg : arr.as_array()) {
                GuildInfo gi;
                gi.id = jg.get("id").as_string();
                gi.name = jg.get("name").as_string();
                std::string icon = jg.get("icon").as_string();
                if (!gi.id.empty() && !icon.empty()) {
                    gi.icon_url = "https://cdn.discordapp.com/icons/" + gi.id + "/" + icon + ".png?size=64";
                }
                if (!gi.id.empty()) io_res.guilds.push_back(std::move(gi));
            }
        }
    }
    return !io_res.user_id.empty();
}

static std::string extract_query_param(std::string_view query, std::string_view key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        std::string_view pair = query.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
            return std::string(pair.substr(eq + 1));
        }
        pos = amp + 1;
    }
    return {};
}

static void send_html_response(SOCKET s, bool ok, const std::string& title, const std::string& desc) {
    std::string accent = ok ? "#23A55A" : "#F23F43";
    std::string body =
        "<!doctype html><html lang='ru'><head><meta charset='utf-8'><title>Overgrid Discord</title>"
        "<style>body{margin:0;background:#111318;color:#f2f3f5;font-family:'Segoe UI',sans-serif;"
        "display:flex;align-items:center;justify-content:center;height:100vh;}"
        ".card{background:#1a1d26;border:1px solid rgba(255,255,255,.12);border-radius:16px;"
        "padding:28px 34px;max-width:420px;text-align:center;box-shadow:0 16px 40px rgba(0,0,0,.45);}"
        ".dot{width:14px;height:14px;border-radius:50%;background:" + accent + ";display:inline-block;margin-bottom:12px;}"
        "h2{margin:0 0 10px;font-size:19px;}p{margin:0;color:#9aa2b1;font-size:14px;line-height:1.5;}</style>"
        "</head><body><div class='card'><div class='dot'></div><h2>" + title + "</h2><p>" + desc + "</p></div></body></html>";

    std::string resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    send(s, resp.data(), static_cast<int>(resp.size()), 0);
}

void OAuthPkceClient::start_browser_login(const std::string& client_id, bool request_rpc_scopes, DoneCallback on_done) {
    cancel();
    if (client_id.empty()) {
        if (on_done) {
            OAuthSessionResult r{};
            r.error = "Укажите Client ID приложения Discord";
            on_done(r);
        }
        return;
    }

    active_.store(true, std::memory_order_relaxed);
    cancel_req_.store(false, std::memory_order_relaxed);

    worker_ = std::thread([this, client_id, request_rpc_scopes, cb = std::move(on_done)] {
        OAuthSessionResult res{};

        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            res.error = "Ошибка инициализации сети (WSAStartup)";
            active_.store(false);
            if (cb) cb(res);
            return;
        }

        SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock == INVALID_SOCKET) {
            res.error = "Не удалось открыть локальный сокет авторизации";
            WSACleanup();
            active_.store(false);
            if (cb) cb(res);
            return;
        }

        int reuse = 1;
        setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(kCallbackPort);

        if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
            listen(listen_sock, 2) == SOCKET_ERROR) {
            res.error = "Порт 127.0.0.1:17493 занят. Попробуйте ещё раз.";
            closesocket(listen_sock);
            WSACleanup();
            active_.store(false);
            if (cb) cb(res);
            return;
        }

        // Generate PKCE verifier + S256 challenge + CSRF state
        std::string verifier = generate_code_verifier();
        std::string challenge = compute_code_challenge_s256(verifier);
        std::string state = generate_code_verifier().substr(0, 22);

        std::string scopes = request_rpc_scopes
            ? "identify guilds rpc rpc.voice.read rpc.voice.write"
            : "identify guilds";

        std::string auth_url =
            "https://discord.com/oauth2/authorize?response_type=code"
            "&client_id=" + url_encode(client_id) +
            "&scope=" + url_encode(scopes) +
            "&redirect_uri=" + url_encode(kRedirectUri) +
            "&code_challenge=" + url_encode(challenge) +
            "&code_challenge_method=S256" +
            "&state=" + url_encode(state) +
            "&prompt=consent";

        std::wstring wurl = utf8_to_wide(auth_url);
        ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);

        // Wait up to 180 seconds for browser callback on 127.0.0.1:17493
        std::string auth_code;
        std::string cb_error;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);

        while (!cancel_req_.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listen_sock, &rfds);
            timeval tv{ 0, 250000 }; // 250ms poll only while waiting for login
            int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) continue;

            SOCKET client = accept(listen_sock, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;

            DWORD rto = 2000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
            char buf[4096]{};
            int n = recv(client, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                std::string_view req(buf, static_cast<size_t>(n));
                size_t line_end = req.find("\r\n");
                std::string_view first_line = (line_end == std::string_view::npos) ? req : req.substr(0, line_end);

                // Ignore favicon.ico
                if (first_line.find("/callback") == std::string_view::npos) {
                    const char* nf = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
                    send(client, nf, static_cast<int>(strlen(nf)), 0);
                    closesocket(client);
                    continue;
                }

                size_t qpos = first_line.find('?');
                size_t sp2 = first_line.rfind(' ');
                std::string_view query;
                if (qpos != std::string_view::npos && sp2 != std::string_view::npos && sp2 > qpos) {
                    query = first_line.substr(qpos + 1, sp2 - qpos - 1);
                }

                std::string got_err = url_decode(extract_query_param(query, "error"));
                std::string got_desc = url_decode(extract_query_param(query, "error_description"));
                std::string got_state = url_decode(extract_query_param(query, "state"));
                std::string got_code = url_decode(extract_query_param(query, "code"));

                if (!got_err.empty()) {
                    cb_error = got_desc.empty() ? got_err : got_desc;
                    send_html_response(client, false, "Авторизация отменена", cb_error);
                } else if (got_state != state) {
                    cb_error = "Неверный OAuth state (защита CSRF)";
                    send_html_response(client, false, "Ошибка безопасности", cb_error);
                } else if (got_code.empty()) {
                    cb_error = "Discord не вернул код авторизации";
                    send_html_response(client, false, "Ошибка авторизации", cb_error);
                } else {
                    auth_code = got_code;
                    send_html_response(client, true, "Вход в Discord выполнен",
                                       "Авторизация Overgrid Discord завершена. Эту вкладку можно закрыть.");
                }
                closesocket(client);
                break;
            }
            closesocket(client);
        }

        closesocket(listen_sock);
        WSACleanup();

        if (cancel_req_.load(std::memory_order_relaxed)) {
            active_.store(false);
            return;
        }
        if (!cb_error.empty()) {
            res.error = cb_error;
            active_.store(false);
            if (cb) cb(res);
            return;
        }
        if (auth_code.empty()) {
            res.error = "Истекло время ожидания авторизации в браузере";
            active_.store(false);
            if (cb) cb(res);
            return;
        }

        // Exchange authorization code with PKCE code_verifier (NO client_secret!)
        std::string body = "client_id=" + url_encode(client_id) +
                           "&grant_type=authorization_code" +
                           "&code=" + url_encode(auth_code) +
                           "&redirect_uri=" + url_encode(kRedirectUri) +
                           "&code_verifier=" + url_encode(verifier);

        std::string resp;
        int status = 0;
        if (!http_request(L"POST", L"discord.com", L"/api/oauth2/token",
                          L"Content-Type: application/x-www-form-urlencoded\r\n", body, resp, status)) {
            Json ej;
            std::string detail;
            if (Json::parse(resp, ej) && ej.is_object()) {
                detail = ej.get("error_description").as_string(ej.get("error").as_string());
            }
            res.error = "Ошибка обмена токена (HTTP " + std::to_string(status) +
                        (detail.empty() ? ")" : ("): " + detail));
            active_.store(false);
            if (cb) cb(res);
            return;
        }

        Json tj;
        if (!Json::parse(resp, tj) || !tj.is_object() || tj.get("access_token").as_string().empty()) {
            res.error = "Discord вернул некорректный токен";
            active_.store(false);
            if (cb) cb(res);
            return;
        }

        res.access_token = tj.get("access_token").as_string();
        res.refresh_token = tj.get("refresh_token").as_string();
        res.expires_at = oauth_unix_now() + tj.get("expires_in").as_i64(604800);

        fetch_user_profile_and_guilds(res.access_token, res);
        res.ok = true;
        active_.store(false);
        if (cb) cb(res);
    });
}

} // namespace ogd
