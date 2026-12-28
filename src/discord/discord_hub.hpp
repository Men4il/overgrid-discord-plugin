#pragma once

#include "audio/wasapi_controller.hpp"
#include "core/config_store.hpp"
#include "core/models.hpp"
#include "discord/avatar_cache.hpp"
#include "discord/oauth_pkce.hpp"
#include "discord/rpc_client.hpp"
#include "discord/ws_bridge.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace ogd {

// Unified hybrid Discord controller:
// Priority: Local WebSocket Bridge (zero-focus full control) > Discord Local RPC > CoreAudio WASAPI + UIA
class DiscordHub {
public:
    using SnapshotCallback = std::function<void()>;
    using LogCallback      = std::function<void(bool is_error, const std::string& msg)>;
    using NotifyCallback   = std::function<void(const std::string& title, const std::string& msg, const std::string& icon)>;
    using EvictCallback    = std::function<void(uint64_t cache_key)>;

    DiscordHub();
    ~DiscordHub();

    void start(const std::string& data_dir,
               SnapshotCallback on_update,
               LogCallback on_log,
               NotifyCallback on_notify,
               EvictCallback on_evict_image);
    void stop();

    // Lock-free atomic snapshot read for 125Hz render thread
    std::shared_ptr<const DiscordSnapshot> snapshot() const;

    // Accessors
    ConfigStore& config() { return config_; }
    AvatarCache& avatars() { return avatars_; }
    WasapiController& wasapi() { return wasapi_; }

    // High-level user actions (routed automatically to active transport)
    void toggle_mute();
    void toggle_deaf();
    void set_output_volume(float vol_0_200);
    void set_input_volume(float vol_0_100);
    void adjust_master_volume(float delta_0_1); // WASAPI / Output
    void set_wasapi_volume(float vol_0_1);
    void toggle_wasapi_mute();

    void select_voice_channel(const std::string& channel_id); // empty = disconnect
    void disconnect_voice();
    void request_guild_channels(const std::string& guild_id);
    void set_selected_guild_filter(const std::string& guild_id);
    void toggle_favorite_guild(const std::string& guild_id);

    void set_member_volume(const std::string& user_id, float volume_0_200, bool local_mute);

    void start_screen_share(const CaptureSource& source, const StreamSettings& settings);
    void stop_screen_share();
    void quick_toggle_screen_share();
    void open_discord_stream_picker();
    void request_bridge_sources();
    void set_stream_keybind(bool enabled, uint32_t vk, uint32_t mods);
    void start_keybind_bind_helper();

    void start_discord_login(const std::string& client_id, bool request_rpc_scopes);
    void logout_discord();
    void trigger_rpc_authorize();
    void set_user_status(const std::string& status); // "online", "idle", "dnd", "invisible"

private:
    void rebuild_snapshot();

    ConfigStore config_;
    WasapiController wasapi_;
    OAuthPkceClient oauth_;
    RpcClient rpc_;
    WsBridgeServer bridge_;
    AvatarCache avatars_;

    SnapshotCallback on_update_;
    LogCallback on_log_;
    NotifyCallback on_notify_;

    mutable std::mutex merge_mu_;
    WasapiState last_wasapi_{};
    RpcStateData last_rpc_{};
    BridgeStateData last_bridge_{};
    bool oauth_logged_in_ = false;
    bool auth_in_progress_ = false;
    std::string oauth_error_;
    std::string oauth_user_id_;
    std::string oauth_username_;
    std::string oauth_avatar_url_;
    std::string self_status_ = "online";
    std::vector<GuildInfo> oauth_guilds_;
    std::thread startup_profile_worker_;
    std::string selected_guild_id_;
    bool uia_streaming_hint_ = false;
    std::string uia_streaming_target_;
    int keybind_bind_countdown_ = 0;
    uint64_t rev_ = 1;
    std::atomic<uint64_t> last_proc_check_ms_{0};
    std::atomic<bool> cached_discord_running_{false};
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    mutable std::mutex snap_mu_;
    std::shared_ptr<const DiscordSnapshot> snap_;
};

} // namespace ogd
