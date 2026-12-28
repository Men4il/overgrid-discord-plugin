#pragma once

#include "core/config_store.hpp"
#include "core/json.hpp"
#include "core/models.hpp"

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <windows.h>

namespace ogd {

struct RpcStateData {
    bool connected = false;
    bool pipe_found = false;
    bool authorizing = false;
    bool needs_setup = false;
    std::string error_text;

    std::string self_user_id;
    std::string self_username;

    bool in_voice = false;
    std::string guild_id;
    std::string guild_name;
    std::string channel_id;
    std::string channel_name;

    bool self_mute = false;
    bool self_deaf = false;
    float output_volume = 100.0f;
    float input_volume = 100.0f;

    PingTelemetry ping;
    std::vector<VoiceMember> members;
    std::vector<GuildInfo> guilds;
};

class RpcClient {
public:
    using StateCallback = std::function<void(const RpcStateData&)>;
    using LogCallback   = std::function<void(bool is_error, const std::string& msg)>;

    explicit RpcClient(ConfigStore& config);
    ~RpcClient();

    void start(StateCallback on_state, LogCallback on_log);
    void stop();

    void reconnect_and_authorize();
    void reload_config();

    void set_mute(bool mute);
    void set_deaf(bool deaf);
    void set_output_volume(float vol_0_200);
    void set_input_volume(float vol_0_100);
    void select_voice_channel(const std::string& channel_id); // empty = disconnect
    void set_user_voice_settings(const std::string& user_id, float volume_0_200, bool local_mute);
    void request_guild_channels(const std::string& guild_id);

private:
    void worker_loop();
    HANDLE open_discord_pipe();
    bool write_frame(HANDLE pipe, uint32_t opcode, const std::string& payload);
    bool read_frame_async(HANDLE pipe, OVERLAPPED& ov, uint32_t& out_opcode, std::string& out_payload);

    void enqueue_cmd(const std::string& cmd, Json args, const std::string& evt = {});
    void send_queued(HANDLE pipe);
    void handle_frame(HANDLE pipe, uint32_t opcode, const std::string& payload);
    void handle_dispatch(HANDLE pipe, const std::string& evt, const Json& data);
    void handle_response(HANDLE pipe, const std::string& cmd, const std::string& nonce, const Json& data, const Json* err);

    void subscribe_channel_events(HANDLE pipe, const std::string& old_ch, const std::string& new_ch);
    void parse_voice_channel(const Json& data);
    void upsert_voice_state(const Json& vs);
    void remove_voice_state(const std::string& user_id);
    void emit_state();

    bool exchange_oauth_code(const std::string& code, std::string& out_access, std::string& out_refresh, int64_t& out_exp, std::string& out_err);
    bool refresh_oauth_token(const std::string& refresh_tok, std::string& out_access, std::string& out_refresh, int64_t& out_exp, std::string& out_err);
    bool http_post_form(const std::wstring& host, const std::wstring& path, const std::string& body, std::string& out_resp, int& out_status);

    static std::string make_avatar_url(const std::string& uid, const std::string& hash);

    ConfigStore& config_;
    StateCallback on_state_;
    LogCallback on_log_;

    std::atomic<bool> running_{false};
    std::atomic<bool> force_reconnect_{false};
    std::atomic<bool> want_authorize_{false};
    HANDLE wake_event_ = nullptr;
    std::thread worker_;

    std::mutex out_mu_;
    std::deque<std::string> out_queue_;
    std::atomic<uint64_t> nonce_seq_{1};

    RpcStateData state_;
    std::string subscribed_channel_id_;
    bool authenticated_ = false;
    std::map<std::string, std::string> pending_guild_channels_nonce_;
    int pending_channel_details_ = 0;
};

} // namespace ogd
