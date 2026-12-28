#pragma once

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

struct BridgeStateData {
    bool connected = false;

    std::string self_user_id;
    std::string self_username;
    std::string self_avatar_url;
    std::string self_status;

    bool in_voice = false;
    std::string guild_id;
    std::string guild_name;
    std::string channel_id;
    std::string channel_name;

    bool self_mute = false;
    bool self_deaf = false;
    bool streaming = false;
    std::string streaming_target;
    std::string streaming_source_id;
    float output_volume = 100.0f;
    float input_volume = 100.0f;

    PingTelemetry ping;
    std::vector<VoiceMember> members;
    std::vector<GuildInfo> guilds;
    std::vector<CaptureSource> desktop_sources;
};

// RFC 6455 loopback-only (127.0.0.1) ultra-lightweight WebSocket server
// Zero CPU at idle (WSAEventSelect + WaitForMultipleObjects).
class WsBridgeServer {
public:
    using StateCallback        = std::function<void(const BridgeStateData&)>;
    using LogCallback          = std::function<void(bool is_error, const std::string& msg)>;
    using StreamResultCallback = std::function<void(bool ok, const std::string& action, const std::string& msg)>;

    WsBridgeServer();
    ~WsBridgeServer();

    void start(uint16_t port, StateCallback on_state, LogCallback on_log, StreamResultCallback on_stream_result = {});
    void stop();

    bool is_connected() const { return client_connected_.load(std::memory_order_relaxed); }

    void send_command(const Json& cmd_obj);

private:
    void worker_loop();
    void handle_text_message(const std::string& text);
    bool perform_handshake(uintptr_t client_sock, std::string& leftover);
    bool send_ws_text(uintptr_t client_sock, const std::string& text);
    bool send_ws_frame(uintptr_t client_sock, uint8_t opcode, const uint8_t* data, size_t len);
    void flush_outgoing(uintptr_t client_sock);

    static std::string compute_accept_key(const std::string& client_key);

    uint16_t port_ = 17492;
    StateCallback on_state_;
    LogCallback on_log_;
    StreamResultCallback on_stream_result_;

    std::atomic<bool> running_{false};
    std::atomic<bool> client_connected_{false};
    HANDLE wake_event_ = nullptr;
    std::thread worker_;

    std::mutex out_mu_;
    std::deque<std::string> out_queue_;
    BridgeStateData state_;
};

} // namespace ogd
