#pragma once

#include "core/models.hpp"
#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace ogd {

struct OAuthSessionResult {
    bool ok = false;
    std::string error;
    std::string access_token;
    std::string refresh_token;
    int64_t expires_at = 0;

    std::string user_id;
    std::string username;
    std::string display_name;
    std::string avatar_url;
    std::vector<GuildInfo> guilds;
};

// Native RFC 7636 OAuth2 PKCE (S256 via Windows CNG BCrypt) + ephemeral loopback
// HTTP callback server (127.0.0.1:17493). Zero Client Secret required, 0% idle CPU.
class OAuthPkceClient {
public:
    static constexpr uint16_t kCallbackPort = 17493;
    static constexpr const char* kRedirectUri = "http://127.0.0.1:17493/callback";

    using DoneCallback = std::function<void(const OAuthSessionResult&)>;

    OAuthPkceClient();
    ~OAuthPkceClient();

    void start_browser_login(const std::string& client_id, bool request_rpc_scopes, DoneCallback on_done);
    void cancel();

    static bool refresh_public_token(const std::string& client_id,
                                     const std::string& refresh_token,
                                     std::string& out_access,
                                     std::string& out_refresh,
                                     int64_t& out_expires_at,
                                     std::string& out_err);

    static bool fetch_user_profile_and_guilds(const std::string& access_token,
                                              OAuthSessionResult& io_res);

private:
    static std::string base64url_encode(const uint8_t* data, size_t len);
    static std::string generate_code_verifier();
    static std::string compute_code_challenge_s256(const std::string& verifier);
    static std::string url_encode(std::string_view s);
    static std::string url_decode(std::string_view s);

    static bool http_request(const std::wstring& method,
                             const std::wstring& host,
                             const std::wstring& path,
                             const std::wstring& extra_headers,
                             const std::string& body,
                             std::string& out_resp,
                             int& out_status);

    std::atomic<bool> active_{false};
    std::atomic<bool> cancel_req_{false};
    std::thread worker_;
};

} // namespace ogd
