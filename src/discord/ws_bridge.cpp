#include "discord/ws_bridge.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ogd {

WsBridgeServer::WsBridgeServer() = default;

WsBridgeServer::~WsBridgeServer() {
    stop();
}

void WsBridgeServer::start(uint16_t port, StateCallback on_state, LogCallback on_log, StreamResultCallback on_stream_result) {
    if (running_.exchange(true)) return;
    port_ = port;
    on_state_ = std::move(on_state);
    on_log_ = std::move(on_log);
    on_stream_result_ = std::move(on_stream_result);
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    worker_ = std::thread([this] { worker_loop(); });
}

void WsBridgeServer::stop() {
    if (!running_.exchange(false)) return;
    if (wake_event_) SetEvent(wake_event_);
    if (worker_.joinable()) worker_.join();
    if (wake_event_) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
}

void WsBridgeServer::send_command(const Json& cmd_obj) {
    if (!client_connected_.load(std::memory_order_relaxed)) return;
    {
        std::lock_guard lk(out_mu_);
        out_queue_.push_back(cmd_obj.dump());
    }
    if (wake_event_) SetEvent(wake_event_);
}

std::string WsBridgeServer::compute_accept_key(const std::string& client_key) {
    std::string combined = client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    BCRYPT_ALG_HANDLE alg = nullptr;
    uint8_t digest[20]{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) == 0) {
        BCRYPT_HASH_HANDLE hash = nullptr;
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            BCryptHashData(hash, reinterpret_cast<PUCHAR>(combined.data()), static_cast<ULONG>(combined.size()), 0);
            BCryptFinishHash(hash, digest, sizeof(digest), 0);
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }

    DWORD b64_len = 0;
    CryptBinaryToStringA(digest, sizeof(digest), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &b64_len);
    std::string out(b64_len, '\0');
    CryptBinaryToStringA(digest, sizeof(digest), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &b64_len);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

bool WsBridgeServer::perform_handshake(uintptr_t client_sock_u, std::string& leftover) {
    SOCKET s = static_cast<SOCKET>(client_sock_u);
    std::string req;
    req.reserve(1024);

    // Detach inherited WSAEventSelect from listen_sock before switching to blocking mode!
    WSAEventSelect(s, nullptr, 0);
    u_long nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    DWORD timeout_ms = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        req.append(buf, static_cast<size_t>(n));
    }

    size_t hdr_end = req.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return false;
    leftover = req.substr(hdr_end + 4);

    // Extract Sec-WebSocket-Key (case-insensitive header name)
    std::string key;
    size_t pos = 0;
    while (pos < hdr_end) {
        size_t eol = req.find("\r\n", pos);
        if (eol == std::string::npos || eol > hdr_end) eol = hdr_end;
        std::string_view line(req.data() + pos, eol - pos);
        size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string name(line.substr(0, colon));
            for (char& c : name) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (name == "sec-websocket-key") {
                std::string_view val = line.substr(colon + 1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
                while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
                key = std::string(val);
                break;
            }
        }
        pos = eol + 2;
    }
    if (key.empty()) return false;

    std::string accept = compute_accept_key(key);
    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";

    int sent = send(s, resp.data(), static_cast<int>(resp.size()), 0);
    return sent == static_cast<int>(resp.size());
}

bool WsBridgeServer::send_ws_frame(uintptr_t client_sock_u, uint8_t opcode, const uint8_t* data, size_t len) {
    SOCKET s = static_cast<SOCKET>(client_sock_u);
    std::vector<uint8_t> frame;
    frame.reserve(len + 10);
    frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0F)));
    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(len));
    } else if (len <= 0xFFFF) {
        frame.push_back(126);
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(len & 0xFF));
    } else {
        frame.push_back(127);
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<uint8_t>((len >> (i * 8)) & 0xFF));
        }
    }
    if (len > 0 && data) frame.insert(frame.end(), data, data + len);

    size_t total = 0;
    while (total < frame.size()) {
        int n = send(s, reinterpret_cast<const char*>(frame.data() + total),
                     static_cast<int>(frame.size() - total), 0);
        if (n <= 0) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                Sleep(1);
                continue;
            }
            return false;
        }
        total += static_cast<size_t>(n);
    }
    return true;
}

bool WsBridgeServer::send_ws_text(uintptr_t client_sock_u, const std::string& text) {
    return send_ws_frame(client_sock_u, 0x01, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

void WsBridgeServer::flush_outgoing(uintptr_t client_sock_u) {
    std::deque<std::string> local;
    {
        std::lock_guard lk(out_mu_);
        local.swap(out_queue_);
    }
    for (const auto& msg : local) {
        if (!send_ws_text(client_sock_u, msg)) break;
    }
}

void WsBridgeServer::handle_text_message(const std::string& text) {
    Json root;
    if (!Json::parse(text, root) || !root.is_object()) return;

    std::string type = root.get("type").as_string();
    if (type == "stream_result") {
        bool ok = root.get("ok").as_bool(false);
        std::string action = root.get("action").as_string("start");
        std::string msg = root.get("message").as_string();
        if (on_stream_result_) on_stream_result_(ok, action, msg);
        return;
    }

    if (type == "sources") {
        state_.desktop_sources.clear();
        for (const auto& js : root.get("sources").as_array()) {
            CaptureSource cs;
            cs.id = js.get("id").as_string();
            cs.title = js.get("name").as_string();
            cs.is_monitor = js.get("is_monitor").as_bool(cs.id.starts_with("screen:"));
            cs.subtitle = cs.is_monitor ? "Discord Screen" : "Discord Window";
            if (!cs.id.empty() && !cs.title.empty()) {
                state_.desktop_sources.push_back(std::move(cs));
            }
        }
        if (on_state_) on_state_(state_);
        return;
    }

    if (type != "state" && type != "hello") return;

    state_.connected = true;
    state_.self_user_id = root.get("self_user_id").as_string(state_.self_user_id);
    state_.self_username = root.get("self_username").as_string(state_.self_username);
    state_.self_avatar_url = root.get("self_avatar_url").as_string(state_.self_avatar_url);
    state_.self_status = root.get("self_status").as_string(state_.self_status);

    state_.in_voice = root.get("in_voice").as_bool(false);
    state_.guild_id = root.get("guild_id").as_string();
    state_.guild_name = root.get("guild_name").as_string();
    state_.channel_id = root.get("channel_id").as_string();
    state_.channel_name = root.get("channel_name").as_string();

    state_.self_mute = root.get("self_mute").as_bool(false);
    state_.self_deaf = root.get("self_deaf").as_bool(false);
    state_.streaming = root.get("streaming").as_bool(false);
    state_.streaming_target = root.get("streaming_target").as_string();
    state_.streaming_source_id = root.get("streaming_source_id").as_string();
    state_.output_volume = static_cast<float>(root.get("output_volume").as_double(100.0));
    state_.input_volume = static_cast<float>(root.get("input_volume").as_double(100.0));

    if (const Json* p = root.find("ping"); p && p->is_object()) {
        state_.ping.state = p->get("state").as_string();
        state_.ping.hostname = p->get("hostname").as_string();
        state_.ping.last_ping = p->get("last").as_int(0);
        state_.ping.average_ping = p->get("avg").as_int(state_.ping.last_ping);
        state_.ping.history.clear();
        for (const auto& v : p->get("history").as_array()) {
            state_.ping.history.push_back(v.as_int(0));
        }
        if (state_.ping.history.empty() && state_.ping.last_ping > 0) {
            state_.ping.history.push_back(state_.ping.last_ping);
        }
    }

    if (const Json* mems = root.find("members"); mems && mems->is_array()) {
        state_.members.clear();
        for (const auto& jm : mems->as_array()) {
            VoiceMember m;
            m.user_id = jm.get("user_id").as_string();
            m.username = jm.get("username").as_string();
            m.display_name = jm.get("display_name").as_string(m.username);
            m.avatar_url = jm.get("avatar_url").as_string();
            m.is_self = jm.get("is_self").as_bool(m.user_id == state_.self_user_id);
            m.speaking = jm.get("speaking").as_bool(false);
            m.self_mute = jm.get("self_mute").as_bool(false);
            m.self_deaf = jm.get("self_deaf").as_bool(false);
            m.server_mute = jm.get("server_mute").as_bool(false);
            m.server_deaf = jm.get("server_deaf").as_bool(false);
            m.streaming = jm.get("streaming").as_bool(false);
            m.video = jm.get("video").as_bool(false);
            m.local_mute = jm.get("local_mute").as_bool(false);
            m.local_volume = static_cast<float>(jm.get("local_volume").as_double(100.0));
            if (!m.user_id.empty()) state_.members.push_back(std::move(m));
        }
    }

    if (const Json* gs = root.find("guilds"); gs && gs->is_array()) {
        state_.guilds.clear();
        for (const auto& jg : gs->as_array()) {
            GuildInfo g;
            g.id = jg.get("id").as_string();
            g.name = jg.get("name").as_string();
            g.icon_url = jg.get("icon_url").as_string();
            if (g.icon_url.empty()) {
                std::string icon = jg.get("icon").as_string();
                if (!g.id.empty() && !icon.empty()) {
                    g.icon_url = "https://cdn.discordapp.com/icons/" + g.id + "/" + icon + ".png?size=64";
                }
            }
            for (const auto& jc : jg.get("channels").as_array()) {
                ChannelInfo c;
                c.id = jc.get("id").as_string();
                c.guild_id = g.id;
                c.name = jc.get("name").as_string();
                c.type = jc.get("type").as_int(2);
                c.position = jc.get("position").as_int(0);
                c.user_count = jc.get("user_count").as_int(0);
                c.user_limit = jc.get("user_limit").as_int(0);
                if (!c.id.empty()) g.voice_channels.push_back(std::move(c));
            }
            g.channels_loaded = true;
            if (!g.id.empty()) state_.guilds.push_back(std::move(g));
        }
    }

    if (on_state_) on_state_(state_);
}

void WsBridgeServer::worker_loop() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;

    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock == INVALID_SOCKET) {
        WSACleanup();
        return;
    }

    int reuse = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 127.0.0.1 strictly local!
    addr.sin_port = htons(port_);

    if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listen_sock, 4) == SOCKET_ERROR) {
        if (on_log_) on_log_(true, "WS Bridge failed to bind 127.0.0.1:" + std::to_string(port_));
        closesocket(listen_sock);
        WSACleanup();
        return;
    }

    WSAEVENT accept_evt = WSACreateEvent();
    WSAEventSelect(listen_sock, accept_evt, FD_ACCEPT);

    while (running_.load(std::memory_order_relaxed)) {
        HANDLE waits[2] = { accept_evt, wake_event_ };
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (!running_.load(std::memory_order_relaxed)) break;
        if (wr != WAIT_OBJECT_0) continue;

        WSANETWORKEVENTS ne{};
        WSAEnumNetworkEvents(listen_sock, accept_evt, &ne);
        if (!(ne.lNetworkEvents & FD_ACCEPT)) continue;

        SOCKET client = accept(listen_sock, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;

        std::string leftover;
        if (!perform_handshake(static_cast<uintptr_t>(client), leftover)) {
            closesocket(client);
            continue;
        }

        client_connected_.store(true, std::memory_order_relaxed);
        state_ = {};
        state_.connected = true;
        if (on_log_) on_log_(false, "Discord Local Bridge connected on 127.0.0.1:" + std::to_string(port_));
        if (on_state_) on_state_(state_);

        WSAEVENT client_evt = WSACreateEvent();
        WSAEventSelect(client, client_evt, FD_READ | FD_CLOSE);

        std::vector<uint8_t> rx(leftover.begin(), leftover.end());
        std::string frag_msg;

        auto process_rx = [&]() -> bool {
            while (rx.size() >= 2) {
                bool fin = (rx[0] & 0x80) != 0;
                uint8_t op = rx[0] & 0x0F;
                bool masked = (rx[1] & 0x80) != 0;
                uint64_t plen = rx[1] & 0x7F;
                size_t hdr = 2;
                if (plen == 126) {
                    if (rx.size() < 4) return true;
                    plen = (static_cast<uint64_t>(rx[2]) << 8) | rx[3];
                    hdr = 4;
                } else if (plen == 127) {
                    if (rx.size() < 10) return true;
                    plen = 0;
                    for (int i = 0; i < 8; ++i) plen = (plen << 8) | rx[2 + i];
                    hdr = 10;
                }
                if (plen > 8 * 1024 * 1024) return false;
                size_t mask_bytes = masked ? 4 : 0;
                if (rx.size() < hdr + mask_bytes + plen) return true;

                uint8_t mask[4]{};
                if (masked) memcpy(mask, rx.data() + hdr, 4);
                std::string payload(static_cast<size_t>(plen), '\0');
                for (size_t i = 0; i < plen; ++i) {
                    uint8_t b = rx[hdr + mask_bytes + i];
                    if (masked) b ^= mask[i & 3];
                    payload[i] = static_cast<char>(b);
                }
                rx.erase(rx.begin(), rx.begin() + static_cast<ptrdiff_t>(hdr + mask_bytes + plen));

                if (op == 0x08) { // Close
                    send_ws_frame(static_cast<uintptr_t>(client), 0x08, nullptr, 0);
                    return false;
                } else if (op == 0x09) { // Ping -> Pong
                    send_ws_frame(static_cast<uintptr_t>(client), 0x0A,
                                  reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
                } else if (op == 0x01 || op == 0x00) {
                    frag_msg += payload;
                    if (fin) {
                        handle_text_message(frag_msg);
                        frag_msg.clear();
                    }
                }
            }
            return true;
        };

        bool alive = process_rx();
        while (alive && running_.load(std::memory_order_relaxed)) {
            flush_outgoing(static_cast<uintptr_t>(client));
            HANDLE cwaits[2] = { client_evt, wake_event_ };
            DWORD cwr = WaitForMultipleObjects(2, cwaits, FALSE, INFINITE);
            if (!running_.load(std::memory_order_relaxed)) break;
            if (cwr == WAIT_OBJECT_0 + 1) {
                flush_outgoing(static_cast<uintptr_t>(client));
                continue;
            }
            if (cwr != WAIT_OBJECT_0) break;

            WSANETWORKEVENTS cne{};
            WSAEnumNetworkEvents(client, client_evt, &cne);
            if (cne.lNetworkEvents & FD_READ) {
                char buf[8192];
                for (;;) {
                    int n = recv(client, buf, sizeof(buf), 0);
                    if (n > 0) {
                        rx.insert(rx.end(), reinterpret_cast<uint8_t*>(buf), reinterpret_cast<uint8_t*>(buf) + n);
                    } else {
                        if (n == 0) alive = false;
                        break;
                    }
                }
                if (alive && !process_rx()) alive = false;
            }
            if (cne.lNetworkEvents & FD_CLOSE) {
                alive = false;
            }
        }

        WSACloseEvent(client_evt);
        closesocket(client);
        client_connected_.store(false, std::memory_order_relaxed);
        state_ = {};
        if (on_state_) on_state_(state_);
        if (on_log_) on_log_(false, "Discord Local Bridge disconnected.");
    }

    WSACloseEvent(accept_evt);
    closesocket(listen_sock);
    WSACleanup();
}

} // namespace ogd
