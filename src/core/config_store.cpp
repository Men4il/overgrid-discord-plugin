#include "core/config_store.hpp"
#include "core/json.hpp"
#include "core/utf8.hpp"

#include <windows.h>
#include <wincrypt.h>
#include <filesystem>
#include <fstream>
#include <vector>

namespace ogd {

namespace fs = std::filesystem;

static std::string base64_encode(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    DWORD out_len = 0;
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &out_len)) {
        return {};
    }
    std::string out(out_len, '\0');
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &out_len)) {
        return {};
    }
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

static std::vector<uint8_t> base64_decode(const std::string& b64) {
    if (b64.empty()) return {};
    DWORD out_len = 0;
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr, &out_len, nullptr, nullptr)) {
        return {};
    }
    std::vector<uint8_t> out(out_len);
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, out.data(), &out_len, nullptr, nullptr)) {
        return {};
    }
    out.resize(out_len);
    return out;
}

std::string ConfigStore::dpapi_encrypt_b64(const std::string& plain) {
    if (plain.empty()) return {};
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    in.cbData = static_cast<DWORD>(plain.size());
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"OvergridDiscord", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return {};
    }
    std::string encoded = base64_encode(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return encoded;
}

std::string ConfigStore::dpapi_decrypt_b64(const std::string& b64) {
    if (b64.empty()) return {};
    auto raw = base64_decode(b64);
    if (raw.empty()) return {};
    DATA_BLOB in{};
    in.pbData = raw.data();
    in.cbData = static_cast<DWORD>(raw.size());
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return {};
    }
    std::string plain(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plain;
}

void ConfigStore::init(const std::string& data_dir_utf8) {
    std::lock_guard lk(mu_);
    data_dir_ = data_dir_utf8;
    std::error_code ec;
    fs::create_directories(fs::path(utf8_to_wide(data_dir_)), ec);
    config_path_ = data_dir_ + "\\discord_config.json";
    load_locked();
}

PluginConfig ConfigStore::get() const {
    std::lock_guard lk(mu_);
    return cfg_;
}

void ConfigStore::update(const PluginConfig& cfg) {
    std::lock_guard lk(mu_);
    cfg_ = cfg;
    save_locked();
}

void ConfigStore::update_tokens(const std::string& access_token,
                                const std::string& refresh_token,
                                int64_t expires_at) {
    std::lock_guard lk(mu_);
    cfg_.rpc_access_token = access_token;
    if (!refresh_token.empty()) cfg_.rpc_refresh_token = refresh_token;
    cfg_.rpc_token_expires_at = expires_at;
    save_locked();
}

void ConfigStore::update_oauth_session(const std::string& client_id,
                                       bool request_rpc_scopes,
                                       const std::string& access_token,
                                       const std::string& refresh_token,
                                       int64_t expires_at,
                                       const std::string& user_id,
                                       const std::string& username,
                                       const std::string& avatar_url) {
    std::lock_guard lk(mu_);
    if (!client_id.empty()) cfg_.rpc_client_id = client_id;
    cfg_.request_rpc_scopes = request_rpc_scopes;
    cfg_.rpc_access_token = access_token;
    if (!refresh_token.empty()) cfg_.rpc_refresh_token = refresh_token;
    cfg_.rpc_token_expires_at = expires_at;
    if (!user_id.empty()) cfg_.oauth_user_id = user_id;
    if (!username.empty()) cfg_.oauth_username = username;
    if (!avatar_url.empty()) cfg_.oauth_avatar_url = avatar_url;
    save_locked();
}

void ConfigStore::clear_tokens() {
    std::lock_guard lk(mu_);
    cfg_.rpc_access_token.clear();
    cfg_.rpc_refresh_token.clear();
    cfg_.rpc_token_expires_at = 0;
    cfg_.oauth_user_id.clear();
    cfg_.oauth_username.clear();
    cfg_.oauth_avatar_url.clear();
    save_locked();
}

bool ConfigStore::toggle_favorite_guild(const std::string& guild_id) {
    if (guild_id.empty()) return false;
    std::lock_guard lk(mu_);
    auto it = std::find(cfg_.favorite_guild_ids.begin(), cfg_.favorite_guild_ids.end(), guild_id);
    bool added = false;
    if (it != cfg_.favorite_guild_ids.end()) {
        cfg_.favorite_guild_ids.erase(it);
    } else {
        cfg_.favorite_guild_ids.push_back(guild_id);
        added = true;
    }
    save_locked();
    return added;
}

std::string ConfigStore::config_path() const {
    std::lock_guard lk(mu_);
    return config_path_;
}

std::string ConfigStore::data_dir() const {
    std::lock_guard lk(mu_);
    return data_dir_;
}

bool ConfigStore::load_locked() {
    std::ifstream ifs(fs::path(utf8_to_wide(config_path_)), std::ios::binary);
    if (!ifs.is_open()) return false;
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    Json root;
    if (!Json::parse(content, root) || !root.is_object()) return false;

    cfg_.rpc_client_id = root.get("rpc_client_id").as_string();
    cfg_.rpc_client_secret = dpapi_decrypt_b64(root.get("rpc_client_secret_enc").as_string());
    if (cfg_.rpc_client_secret.empty()) {
        // Optional plaintext migration if user edited json manually
        cfg_.rpc_client_secret = root.get("rpc_client_secret").as_string();
    }
    auto redir = root.get("rpc_redirect_uri").as_string();
    if (!redir.empty()) cfg_.rpc_redirect_uri = redir;
    cfg_.request_rpc_scopes = root.get("request_rpc_scopes").as_bool(true);

    cfg_.rpc_access_token = dpapi_decrypt_b64(root.get("rpc_access_token_enc").as_string());
    cfg_.rpc_refresh_token = dpapi_decrypt_b64(root.get("rpc_refresh_token_enc").as_string());
    cfg_.rpc_token_expires_at = root.get("rpc_token_expires_at").as_i64(0);
    cfg_.oauth_user_id = root.get("oauth_user_id").as_string();
    cfg_.oauth_username = root.get("oauth_username").as_string();
    cfg_.oauth_avatar_url = root.get("oauth_avatar_url").as_string();
    cfg_.bridge_port = static_cast<uint16_t>(root.get("bridge_port").as_int(17492));
    cfg_.bridge_enabled = root.get("bridge_enabled").as_bool(true);
    cfg_.stream_defaults.resolution = root.get("stream_resolution").as_int(1080);
    cfg_.stream_defaults.fps = root.get("stream_fps").as_int(60);
    cfg_.stream_defaults.include_audio = root.get("stream_audio").as_bool(true);
    cfg_.stream_keybind_enabled = root.get("stream_keybind_enabled").as_bool(false);
    cfg_.stream_keybind_vk = static_cast<uint32_t>(root.get("stream_keybind_vk").as_int(0x82));
    cfg_.stream_keybind_mods = static_cast<uint32_t>(root.get("stream_keybind_mods").as_int(0));
    cfg_.last_stream_source_id = root.get("last_stream_source_id").as_string();
    cfg_.last_stream_source_title = root.get("last_stream_source_title").as_string();
    cfg_.last_stream_is_monitor = root.get("last_stream_is_monitor").as_bool(true);
    cfg_.favorite_guild_ids.clear();
    for (const auto& fid : root.get("favorite_guild_ids").as_array()) {
        std::string s = fid.as_string();
        if (!s.empty()) cfg_.favorite_guild_ids.push_back(std::move(s));
    }
    return true;
}

bool ConfigStore::save_locked() const {
    if (config_path_.empty()) return false;
    Json root = Json::object();
    root["rpc_client_id"] = cfg_.rpc_client_id;
    root["rpc_client_secret_enc"] = dpapi_encrypt_b64(cfg_.rpc_client_secret);
    root["rpc_redirect_uri"] = cfg_.rpc_redirect_uri;
    root["request_rpc_scopes"] = cfg_.request_rpc_scopes;
    root["rpc_access_token_enc"] = dpapi_encrypt_b64(cfg_.rpc_access_token);
    root["rpc_refresh_token_enc"] = dpapi_encrypt_b64(cfg_.rpc_refresh_token);
    root["rpc_token_expires_at"] = cfg_.rpc_token_expires_at;
    root["oauth_user_id"] = cfg_.oauth_user_id;
    root["oauth_username"] = cfg_.oauth_username;
    root["oauth_avatar_url"] = cfg_.oauth_avatar_url;
    root["bridge_port"] = static_cast<int>(cfg_.bridge_port);
    root["bridge_enabled"] = cfg_.bridge_enabled;
    root["stream_resolution"] = cfg_.stream_defaults.resolution;
    root["stream_fps"] = cfg_.stream_defaults.fps;
    root["stream_audio"] = cfg_.stream_defaults.include_audio;
    root["stream_keybind_enabled"] = cfg_.stream_keybind_enabled;
    root["stream_keybind_vk"] = static_cast<int>(cfg_.stream_keybind_vk);
    root["stream_keybind_mods"] = static_cast<int>(cfg_.stream_keybind_mods);
    root["last_stream_source_id"] = cfg_.last_stream_source_id;
    root["last_stream_source_title"] = cfg_.last_stream_source_title;
    root["last_stream_is_monitor"] = cfg_.last_stream_is_monitor;
    Json favs = Json::array();
    for (const auto& fid : cfg_.favorite_guild_ids) {
        favs.mut_array().push_back(fid);
    }
    root["favorite_guild_ids"] = std::move(favs);

    std::wstring tmp_w = utf8_to_wide(config_path_ + ".tmp");
    std::wstring dst_w = utf8_to_wide(config_path_);
    {
        std::ofstream ofs(fs::path(tmp_w), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        std::string payload = root.dump();
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.flush();
        if (!ofs.good()) return false;
    }
    MoveFileExW(tmp_w.c_str(), dst_w.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    return true;
}

} // namespace ogd
