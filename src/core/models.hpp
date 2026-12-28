#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ogd {

enum class TransportKind : uint8_t {
    None = 0,
    WasapiOnly = 1,
    LocalRpc = 2,
    LocalBridge = 3
};

enum class ScreenShareMode : uint8_t {
    SmartUia = 0,
    Keybind = 1,
    Bridge = 2
};

enum class ConnectionPhase : uint8_t {
    Disconnected = 0,
    DiscordNotRunning = 1,
    NeedsRpcSetup = 2,
    Authorizing = 3,
    Connected = 4,
    Error = 5
};

struct VoiceMember {
    std::string user_id;
    std::string username;
    std::string display_name;
    std::string avatar_hash;
    std::string avatar_url;
    uint64_t    avatar_cache_key = 0;

    bool is_self = false;
    bool speaking = false;
    bool self_mute = false;
    bool self_deaf = false;
    bool server_mute = false;
    bool server_deaf = false;
    bool streaming = false;
    bool video = false;
    bool local_mute = false;
    float local_volume = 100.0f; // 0..200
};

struct ChannelInfo {
    std::string id;
    std::string guild_id;
    std::string name;
    int type = 2; // 2 = GUILD_VOICE, 13 = STAGE
    int position = 0;
    int user_count = 0;
    int user_limit = 0;
};

struct GuildInfo {
    std::string id;
    std::string name;
    std::string icon_url;
    bool is_favorite = false;
    bool channels_loaded = false;
    std::vector<ChannelInfo> voice_channels;
};

struct PingTelemetry {
    std::string state;    // RTC_CONNECTED, RTC_CONNECTING, DISCONNECTED
    std::string hostname; // vip422.discord.media
    int last_ping = 0;
    int average_ping = 0;
    std::vector<int> history; // last ~24 samples
};

struct CaptureSource {
    bool is_monitor = false;
    std::string id;       // screen:0:0 or window:<hwnd>
    std::string title;    // Display 1 (2560x1440) or App Title
    std::string subtitle; // Process name or Primary
    uint32_t pid = 0;
    uintptr_t hwnd = 0;
    int width = 0;
    int height = 0;
    uint64_t icon_cache_key = 0;
    std::vector<uint8_t> icon_bgra;
    int icon_w = 0;
    int icon_h = 0;
};

struct StreamSettings {
    int resolution = 1080; // 720, 1080, 0 (source)
    int fps = 60;          // 15, 30, 60
    bool include_audio = true;
};

struct DiscordSnapshot {
    uint64_t revision = 0;

    TransportKind transport = TransportKind::None;
    ConnectionPhase phase = ConnectionPhase::Disconnected;
    bool discord_running = false;
    bool bridge_connected = false;
    bool rpc_connected = false;
    std::string status_text;
    std::string error_text;

    // Self user
    bool oauth_logged_in = false;
    bool auth_in_progress = false;
    std::string self_user_id;
    std::string self_username;
    std::string self_avatar_url;
    std::string self_status = "online"; // online, idle, dnd, invisible

    // Active voice channel
    bool in_voice = false;
    std::string guild_id;
    std::string guild_name;
    std::string channel_id;
    std::string channel_name;

    // Voice controls
    bool self_mute = false;
    bool self_deaf = false;
    bool streaming = false;
    std::string streaming_target;
    std::string streaming_source_id;
    ScreenShareMode screenshare_mode = ScreenShareMode::SmartUia;
    bool stream_keybind_enabled = false;
    uint32_t stream_keybind_vk = 0x82; // VK_F19
    uint32_t stream_keybind_mods = 0;
    int keybind_bind_countdown = 0;
    std::string last_stream_source_id;
    std::string last_stream_source_title;
    bool last_stream_is_monitor = true;
    std::vector<CaptureSource> bridge_sources;
    float output_volume = 100.0f; // 0..200 (RPC/Bridge output)
    float input_volume = 100.0f;  // 0..100

    // CoreAudio WASAPI Discord process master volume
    bool wasapi_available = false;
    float wasapi_volume = 1.0f; // 0.0..1.0
    bool wasapi_muted = false;
    float wasapi_peak = 0.0f;   // 0.0..1.0

    // Telemetry & lists
    PingTelemetry ping;
    std::vector<VoiceMember> members;
    std::vector<GuildInfo> guilds;
    std::string selected_guild_id; // for Channels bubble filter
};

struct PluginConfig {
    std::string rpc_client_id;
    std::string rpc_client_secret;
    std::string rpc_redirect_uri = "http://127.0.0.1:17493/callback";
    bool        request_rpc_scopes = true;
    std::string rpc_access_token;
    std::string rpc_refresh_token;
    int64_t     rpc_token_expires_at = 0;
    std::string oauth_user_id;
    std::string oauth_username;
    std::string oauth_avatar_url;
    uint16_t    bridge_port = 17492;
    bool        bridge_enabled = true;
    StreamSettings stream_defaults;
    bool        stream_keybind_enabled = false;
    uint32_t    stream_keybind_vk = 0x82; // VK_F19 (zero conflicts with games)
    uint32_t    stream_keybind_mods = 0;  // OvergridModifiers bitmask
    std::string last_stream_source_id;
    std::string last_stream_source_title;
    bool        last_stream_is_monitor = true;
    std::vector<std::string> favorite_guild_ids;
};

} // namespace ogd
