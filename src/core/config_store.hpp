#pragma once

#include "core/models.hpp"
#include <mutex>
#include <string>

namespace ogd {

class ConfigStore {
public:
    void init(const std::string& data_dir_utf8);

    PluginConfig get() const;
    void update(const PluginConfig& cfg);

    void update_tokens(const std::string& access_token,
                       const std::string& refresh_token,
                       int64_t expires_at);
    void update_oauth_session(const std::string& client_id,
                              bool request_rpc_scopes,
                              const std::string& access_token,
                              const std::string& refresh_token,
                              int64_t expires_at,
                              const std::string& user_id,
                              const std::string& username,
                              const std::string& avatar_url);
    void clear_tokens();
    bool toggle_favorite_guild(const std::string& guild_id);

    std::string config_path() const;
    std::string data_dir() const;

private:
    bool load_locked();
    bool save_locked() const;

    static std::string dpapi_encrypt_b64(const std::string& plain);
    static std::string dpapi_decrypt_b64(const std::string& b64);

    mutable std::mutex mu_;
    std::string data_dir_;
    std::string config_path_;
    PluginConfig cfg_;
};

} // namespace ogd
