#include "discord/rpc_client.hpp"
#include "discord/oauth_pkce.hpp"
#include "core/utf8.hpp"

#include <winhttp.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace ogd {

static constexpr uint32_t kOpHandshake = 0;
static constexpr uint32_t kOpFrame     = 1;
static constexpr uint32_t kOpClose     = 2;
static constexpr uint32_t kOpPing      = 3;
static constexpr uint32_t kOpPong      = 4;

static int64_t unix_now_sec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

static std::string url_encode(std::string_view s) {
    std::string out;
    out.reserve(s.size() * 3 / 2);
    static const char hex[] = "0123456789ABCDEF";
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

std::string RpcClient::make_avatar_url(const std::string& uid, const std::string& hash) {
    if (uid.empty() || hash.empty()) return {};
    return "https://cdn.discordapp.com/avatars/" + uid + "/" + hash + ".png?size=64";
}

RpcClient::RpcClient(ConfigStore& config) : config_(config) {}

RpcClient::~RpcClient() {
    stop();
}

void RpcClient::start(StateCallback on_state, LogCallback on_log) {
    if (running_.exchange(true)) return;
    on_state_ = std::move(on_state);
    on_log_ = std::move(on_log);
    wake_event_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    worker_ = std::thread([this] { worker_loop(); });
}

void RpcClient::stop() {
    if (!running_.exchange(false)) return;
    if (wake_event_) SetEvent(wake_event_);
    if (worker_.joinable()) worker_.join();
    if (wake_event_) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
}

void RpcClient::reconnect_and_authorize() {
    want_authorize_.store(true, std::memory_order_relaxed);
    force_reconnect_.store(true, std::memory_order_relaxed);
    if (wake_event_) SetEvent(wake_event_);
}

void RpcClient::reload_config() {
    force_reconnect_.store(true, std::memory_order_relaxed);
    if (wake_event_) SetEvent(wake_event_);
}

void RpcClient::enqueue_cmd(const std::string& cmd, Json args, const std::string& evt) {
    Json frame = Json::object();
    frame["cmd"] = cmd;
    if (!evt.empty()) frame["evt"] = evt;
    if (!args.is_null()) frame["args"] = std::move(args);
    frame["nonce"] = std::to_string(nonce_seq_.fetch_add(1, std::memory_order_relaxed));
    {
        std::lock_guard lk(out_mu_);
        out_queue_.push_back(frame.dump());
    }
    if (wake_event_) SetEvent(wake_event_);
}

void RpcClient::set_mute(bool mute) {
    Json args = Json::object();
    args["mute"] = mute;
    enqueue_cmd("SET_VOICE_SETTINGS", std::move(args));
}

void RpcClient::set_deaf(bool deaf) {
    Json args = Json::object();
    args["deaf"] = deaf;
    enqueue_cmd("SET_VOICE_SETTINGS", std::move(args));
}

void RpcClient::set_output_volume(float vol_0_200) {
    vol_0_200 = std::clamp(vol_0_200, 0.0f, 200.0f);
    Json out = Json::object();
    out["volume"] = static_cast<double>(vol_0_200);
    Json args = Json::object();
    args["output"] = std::move(out);
    enqueue_cmd("SET_VOICE_SETTINGS", std::move(args));
}

void RpcClient::set_input_volume(float vol_0_100) {
    vol_0_100 = std::clamp(vol_0_100, 0.0f, 100.0f);
    Json in = Json::object();
    in["volume"] = static_cast<double>(vol_0_100);
    Json args = Json::object();
    args["input"] = std::move(in);
    enqueue_cmd("SET_VOICE_SETTINGS", std::move(args));
}

void RpcClient::select_voice_channel(const std::string& channel_id) {
    Json args = Json::object();
    if (channel_id.empty()) {
        args["channel_id"] = nullptr;
    } else {
        args["channel_id"] = channel_id;
        args["force"] = true;
    }
    enqueue_cmd("SELECT_VOICE_CHANNEL", std::move(args));
}

void RpcClient::set_user_voice_settings(const std::string& user_id, float volume_0_200, bool local_mute) {
    if (user_id.empty()) return;
    Json args = Json::object();
    args["user_id"] = user_id;
    args["volume"] = static_cast<double>(std::clamp(volume_0_200, 0.0f, 200.0f));
    args["mute"] = local_mute;
    enqueue_cmd("SET_USER_VOICE_SETTINGS", std::move(args));
}

void RpcClient::request_guild_channels(const std::string& guild_id) {
    if (guild_id.empty()) return;
    std::string nonce = "gch_" + std::to_string(nonce_seq_.fetch_add(1, std::memory_order_relaxed));
    Json args = Json::object();
    args["guild_id"] = guild_id;
    Json frame = Json::object();
    frame["cmd"] = "GET_CHANNELS";
    frame["args"] = std::move(args);
    frame["nonce"] = nonce;
    {
        std::lock_guard lk(out_mu_);
        pending_guild_channels_nonce_[nonce] = guild_id;
        out_queue_.push_back(frame.dump());
    }
    if (wake_event_) SetEvent(wake_event_);
}

HANDLE RpcClient::open_discord_pipe() {
    for (int i = 0; i < 10; ++i) {
        wchar_t path[64];
        swprintf_s(path, L"\\\\.\\pipe\\discord-ipc-%d", i);
        HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
    }
    return INVALID_HANDLE_VALUE;
}

bool RpcClient::write_frame(HANDLE pipe, uint32_t opcode, const std::string& payload) {
    if (pipe == INVALID_HANDLE_VALUE) return false;
    uint32_t header[2] = { opcode, static_cast<uint32_t>(payload.size()) };
    std::vector<uint8_t> buf(8 + payload.size());
    memcpy(buf.data(), header, 8);
    if (!payload.empty()) memcpy(buf.data() + 8, payload.data(), payload.size());

    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;

    DWORD written = 0;
    BOOL ok = WriteFile(pipe, buf.data(), static_cast<DWORD>(buf.size()), &written, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            HANDLE waits[2] = { ov.hEvent, wake_event_ };
            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 3000);
            if (wr == WAIT_OBJECT_0) {
                ok = GetOverlappedResult(pipe, &ov, &written, FALSE);
            } else {
                CancelIoEx(pipe, &ov);
                ok = FALSE;
            }
        }
    }
    CloseHandle(ov.hEvent);
    return ok && written == buf.size();
}

static bool read_exact_overlapped(HANDLE pipe, OVERLAPPED& ov, void* dst, size_t n, HANDLE wake_evt,
                                  const std::atomic<bool>& running, const std::atomic<bool>& force_reconnect,
                                  const std::function<void()>& on_wake) {
    size_t got = 0;
    uint8_t* p = static_cast<uint8_t*>(dst);
    while (got < n && running.load(std::memory_order_relaxed) && !force_reconnect.load(std::memory_order_relaxed)) {
        ResetEvent(ov.hEvent);
        DWORD rd = 0;
        BOOL ok = ReadFile(pipe, p + got, static_cast<DWORD>(n - got), &rd, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) return false;

            while (running.load(std::memory_order_relaxed) && !force_reconnect.load(std::memory_order_relaxed)) {
                HANDLE waits[2] = { ov.hEvent, wake_evt };
                DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0) {
                    if (!GetOverlappedResult(pipe, &ov, &rd, FALSE)) return false;
                    break;
                } else if (wr == WAIT_OBJECT_0 + 1) {
                    if (on_wake) on_wake();
                    if (!running.load(std::memory_order_relaxed) || force_reconnect.load(std::memory_order_relaxed)) {
                        CancelIoEx(pipe, &ov);
                        return false;
                    }
                } else {
                    CancelIoEx(pipe, &ov);
                    return false;
                }
            }
        }
        if (rd == 0) return false;
        got += rd;
    }
    return got == n;
}

bool RpcClient::read_frame_async(HANDLE pipe, OVERLAPPED& ov, uint32_t& out_opcode, std::string& out_payload) {
    uint32_t header[2] = {0, 0};
    auto on_wake = [this, pipe] { send_queued(pipe); };
    if (!read_exact_overlapped(pipe, ov, header, 8, wake_event_, running_, force_reconnect_, on_wake)) {
        return false;
    }
    out_opcode = header[0];
    uint32_t len = header[1];
    if (len > 4 * 1024 * 1024) return false; // sanity 4MB limit
    out_payload.resize(len);
    if (len > 0) {
        if (!read_exact_overlapped(pipe, ov, out_payload.data(), len, wake_event_, running_, force_reconnect_, on_wake)) {
            return false;
        }
    }
    return true;
}

void RpcClient::send_queued(HANDLE pipe) {
    std::deque<std::string> local;
    {
        std::lock_guard lk(out_mu_);
        local.swap(out_queue_);
    }
    for (const auto& s : local) {
        if (!write_frame(pipe, kOpFrame, s)) break;
    }
}

void RpcClient::emit_state() {
    if (on_state_) on_state_(state_);
}

void RpcClient::subscribe_channel_events(HANDLE pipe, const std::string& old_ch, const std::string& new_ch) {
    static const char* kEvts[] = {
        "VOICE_STATE_CREATE",
        "VOICE_STATE_UPDATE",
        "VOICE_STATE_DELETE",
        "SPEAKING_START",
        "SPEAKING_STOP"
    };
    if (!old_ch.empty() && old_ch != new_ch) {
        for (const char* e : kEvts) {
            Json f = Json::object();
            f["cmd"] = "UNSUBSCRIBE";
            f["evt"] = e;
            Json a = Json::object();
            a["channel_id"] = old_ch;
            f["args"] = std::move(a);
            f["nonce"] = std::to_string(nonce_seq_.fetch_add(1));
            write_frame(pipe, kOpFrame, f.dump());
        }
    }
    if (!new_ch.empty() && old_ch != new_ch) {
        for (const char* e : kEvts) {
            Json f = Json::object();
            f["cmd"] = "SUBSCRIBE";
            f["evt"] = e;
            Json a = Json::object();
            a["channel_id"] = new_ch;
            f["args"] = std::move(a);
            f["nonce"] = std::to_string(nonce_seq_.fetch_add(1));
            write_frame(pipe, kOpFrame, f.dump());
        }
    }
}

void RpcClient::upsert_voice_state(const Json& vs) {
    const Json& user = vs.get("user");
    std::string uid = user.get("id").as_string();
    if (uid.empty()) return;

    auto it = std::find_if(state_.members.begin(), state_.members.end(),
                           [&](const VoiceMember& m) { return m.user_id == uid; });
    VoiceMember* m = nullptr;
    if (it == state_.members.end()) {
        state_.members.emplace_back();
        m = &state_.members.back();
        m->user_id = uid;
    } else {
        m = &(*it);
    }

    m->username = user.get("username").as_string(m->username);
    std::string nick = vs.get("nick").as_string();
    std::string gname = user.get("global_name").as_string();
    if (!nick.empty()) m->display_name = nick;
    else if (!gname.empty()) m->display_name = gname;
    else if (m->display_name.empty()) m->display_name = m->username;

    std::string av = user.get("avatar").as_string();
    if (!av.empty()) {
        m->avatar_hash = av;
        m->avatar_url = make_avatar_url(uid, av);
    }
    m->is_self = (!state_.self_user_id.empty() && uid == state_.self_user_id);

    const Json& voice_state = vs.get("voice_state");
    if (voice_state.is_object()) {
        m->self_mute   = voice_state.get("self_mute").as_bool(m->self_mute);
        m->self_deaf   = voice_state.get("self_deaf").as_bool(m->self_deaf);
        m->server_mute = voice_state.get("mute").as_bool(m->server_mute);
        m->server_deaf = voice_state.get("deaf").as_bool(m->server_deaf);
    }
    if (const Json* vol = vs.find("volume")) {
        m->local_volume = static_cast<float>(vol->as_double(100.0));
    }
    if (const Json* lm = vs.find("mute")) {
        m->local_mute = lm->as_bool(false);
    }
}

void RpcClient::remove_voice_state(const std::string& user_id) {
    state_.members.erase(
        std::remove_if(state_.members.begin(), state_.members.end(),
                       [&](const VoiceMember& m) { return m.user_id == user_id; }),
        state_.members.end());
}

void RpcClient::parse_voice_channel(const Json& data) {
    if (data.is_null() || !data.is_object() || data.get("id").as_string().empty()) {
        state_.in_voice = false;
        state_.channel_id.clear();
        state_.channel_name.clear();
        state_.guild_id.clear();
        state_.guild_name.clear();
        state_.members.clear();
        state_.ping = {};
        return;
    }
    state_.in_voice = true;
    state_.channel_id = data.get("id").as_string();
    state_.channel_name = data.get("name").as_string();
    state_.guild_id = data.get("guild_id").as_string();
    for (const auto& g : state_.guilds) {
        if (g.id == state_.guild_id) {
            state_.guild_name = g.name;
            break;
        }
    }
    state_.members.clear();
    for (const auto& vs : data.get("voice_states").as_array()) {
        upsert_voice_state(vs);
    }
}

void RpcClient::handle_dispatch(HANDLE pipe, const std::string& evt, const Json& data) {
    if (evt == "READY") {
        const Json& u = data.get("user");
        if (u.is_object()) {
            state_.self_user_id = u.get("id").as_string();
            state_.self_username = u.get("username").as_string();
        }
        PluginConfig cfg = config_.get();
        int64_t now = unix_now_sec();
        std::string access = cfg.rpc_access_token;

        if ((access.empty() || (cfg.rpc_token_expires_at > 0 && now >= cfg.rpc_token_expires_at - 120)) &&
            !cfg.rpc_refresh_token.empty() && !cfg.rpc_client_id.empty()) {
            std::string new_acc, new_ref, err;
            int64_t new_exp = 0;
            bool ok = cfg.rpc_client_secret.empty()
                ? OAuthPkceClient::refresh_public_token(cfg.rpc_client_id, cfg.rpc_refresh_token, new_acc, new_ref, new_exp, err)
                : refresh_oauth_token(cfg.rpc_refresh_token, new_acc, new_ref, new_exp, err);
            if (ok) {
                config_.update_tokens(new_acc, new_ref, new_exp);
                access = new_acc;
            }
        }

        if (!access.empty()) {
            Json f = Json::object();
            f["cmd"] = "AUTHENTICATE";
            Json a = Json::object();
            a["access_token"] = access;
            f["args"] = std::move(a);
            f["nonce"] = "auth_init";
            write_frame(pipe, kOpFrame, f.dump());
        } else {
            state_.needs_setup = true;
            emit_state();
        }
        return;
    }

    if (evt == "VOICE_SETTINGS_UPDATE") {
        state_.self_mute = data.get("mute").as_bool(state_.self_mute);
        state_.self_deaf = data.get("deaf").as_bool(state_.self_deaf);
        if (const Json* out = data.find("output"); out && out->is_object()) {
            state_.output_volume = static_cast<float>(out->get("volume").as_double(state_.output_volume));
        }
        if (const Json* in = data.find("input"); in && in->is_object()) {
            state_.input_volume = static_cast<float>(in->get("volume").as_double(state_.input_volume));
        }
        emit_state();
        return;
    }

    if (evt == "VOICE_CHANNEL_SELECT") {
        std::string new_ch = data.get("channel_id").as_string();
        std::string old_ch = subscribed_channel_id_;
        subscribe_channel_events(pipe, old_ch, new_ch);
        subscribed_channel_id_ = new_ch;
        if (new_ch.empty()) {
            parse_voice_channel(Json(nullptr));
            emit_state();
        } else {
            Json f = Json::object();
            f["cmd"] = "GET_SELECTED_VOICE_CHANNEL";
            f["nonce"] = "get_sel_ch";
            write_frame(pipe, kOpFrame, f.dump());
        }
        return;
    }

    if (evt == "VOICE_CONNECTION_STATUS") {
        state_.ping.state = data.get("state").as_string();
        state_.ping.hostname = data.get("hostname").as_string();
        state_.ping.average_ping = static_cast<int>(std::round(data.get("average_ping").as_double(0.0)));
        state_.ping.last_ping = static_cast<int>(std::round(data.get("last_ping").as_double(0.0)));
        if (const Json* pings = data.find("pings"); pings && pings->is_array()) {
            state_.ping.history.clear();
            for (const auto& p : pings->as_array()) {
                int v = p.is_object() ? static_cast<int>(std::round(p.get("value").as_double(0.0)))
                                      : static_cast<int>(std::round(p.as_double(0.0)));
                if (v > 0) state_.ping.history.push_back(v);
            }
            if (state_.ping.history.size() > 24) {
                state_.ping.history.erase(state_.ping.history.begin(),
                                          state_.ping.history.end() - 24);
            }
        } else if (state_.ping.last_ping > 0) {
            state_.ping.history.push_back(state_.ping.last_ping);
            if (state_.ping.history.size() > 24) state_.ping.history.erase(state_.ping.history.begin());
        }
        emit_state();
        return;
    }

    if (evt == "VOICE_STATE_CREATE" || evt == "VOICE_STATE_UPDATE") {
        upsert_voice_state(data);
        emit_state();
        return;
    }

    if (evt == "VOICE_STATE_DELETE") {
        std::string uid = data.get("user").get("id").as_string();
        if (!uid.empty()) {
            remove_voice_state(uid);
            emit_state();
        }
        return;
    }

    if (evt == "SPEAKING_START" || evt == "SPEAKING_STOP") {
        std::string uid = data.get("user_id").as_string();
        bool spk = (evt == "SPEAKING_START");
        for (auto& m : state_.members) {
            if (m.user_id == uid) {
                m.speaking = spk;
                emit_state();
                break;
            }
        }
        return;
    }
}

void RpcClient::handle_response(HANDLE pipe, const std::string& cmd, const std::string& nonce,
                                const Json& data, const Json* err) {
    if (err) {
        std::string msg = err->get("message").as_string("RPC error");
        int code = err->get("code").as_int(0);
        if (on_log_) on_log_(true, "Discord RPC [" + cmd + "] error " + std::to_string(code) + ": " + msg);

        if (cmd == "GET_CHANNEL") {
            if (pending_channel_details_ > 0) --pending_channel_details_;
            return;
        }
        if (cmd == "AUTHENTICATE") {
            state_.connected = false;
            state_.authorizing = false;
            state_.needs_setup = false;
            state_.error_text = msg;
            emit_state();
        } else if (cmd == "AUTHORIZE") {
            state_.authorizing = false;
            state_.error_text = msg;
            emit_state();
        }
        return;
    }

    if (cmd == "AUTHORIZE") {
        state_.authorizing = false;
        std::string code = data.get("code").as_string();
        if (code.empty()) {
            state_.error_text = "Пустой OAuth код от Discord";
            emit_state();
            return;
        }
        std::string acc, ref, err_str;
        int64_t exp = 0;
        if (exchange_oauth_code(code, acc, ref, exp, err_str)) {
            config_.update_tokens(acc, ref, exp);
            Json f = Json::object();
            f["cmd"] = "AUTHENTICATE";
            Json a = Json::object();
            a["access_token"] = acc;
            f["args"] = std::move(a);
            f["nonce"] = "auth_after_code";
            write_frame(pipe, kOpFrame, f.dump());
        } else {
            state_.error_text = "Ошибка обмена токена: " + err_str;
            if (on_log_) on_log_(true, state_.error_text);
            emit_state();
        }
        return;
    }

    if (cmd == "AUTHENTICATE") {
        authenticated_ = true;
        state_.connected = true;
        state_.authorizing = false;
        state_.needs_setup = false;
        state_.error_text.clear();

        if (const Json* u = data.find("user"); u && u->is_object()) {
            state_.self_user_id = u->get("id").as_string(state_.self_user_id);
            state_.self_username = u->get("username").as_string(state_.self_username);
        }

        if (on_log_) {
            on_log_(false, "Discord RPC AUTHENTICATE OK (user=" + state_.self_username + ")");
        }

        // Subscribe to global voice events
        static const char* kGlobalEvts[] = {
            "VOICE_SETTINGS_UPDATE",
            "VOICE_CHANNEL_SELECT",
            "VOICE_CONNECTION_STATUS"
        };
        for (const char* e : kGlobalEvts) {
            Json f = Json::object();
            f["cmd"] = "SUBSCRIBE";
            f["evt"] = e;
            f["args"] = Json::object();
            f["nonce"] = std::string("sub_") + e;
            write_frame(pipe, kOpFrame, f.dump());
        }

        // Fetch initial snapshots (include explicit empty args object for strict IPC validation)
        for (const char* c : { "GET_VOICE_SETTINGS", "GET_SELECTED_VOICE_CHANNEL", "GET_GUILDS" }) {
            Json f = Json::object();
            f["cmd"] = c;
            f["args"] = Json::object();
            f["nonce"] = std::string("init_") + c;
            write_frame(pipe, kOpFrame, f.dump());
        }
        emit_state();
        return;
    }

    if (cmd == "GET_VOICE_SETTINGS" || cmd == "SET_VOICE_SETTINGS") {
        state_.self_mute = data.get("mute").as_bool(state_.self_mute);
        state_.self_deaf = data.get("deaf").as_bool(state_.self_deaf);
        if (const Json* out = data.find("output"); out && out->is_object()) {
            state_.output_volume = static_cast<float>(out->get("volume").as_double(state_.output_volume));
        }
        if (const Json* in = data.find("input"); in && in->is_object()) {
            state_.input_volume = static_cast<float>(in->get("volume").as_double(state_.input_volume));
        }
        emit_state();
        return;
    }

    if (cmd == "GET_SELECTED_VOICE_CHANNEL" || cmd == "SELECT_VOICE_CHANNEL") {
        std::string old_ch = subscribed_channel_id_;
        parse_voice_channel(data);
        subscribe_channel_events(pipe, old_ch, state_.channel_id);
        subscribed_channel_id_ = state_.channel_id;
        if (!state_.guild_id.empty()) {
            bool loaded = false;
            for (const auto& g : state_.guilds) {
                if (g.id == state_.guild_id) { loaded = g.channels_loaded; break; }
            }
            if (!loaded) request_guild_channels(state_.guild_id);
        }
        emit_state();
        return;
    }

    if (cmd == "GET_GUILDS") {
        std::vector<GuildInfo> guilds;
        for (const auto& g : data.get("guilds").as_array()) {
            GuildInfo gi;
            gi.id = g.get("id").as_string();
            gi.name = g.get("name").as_string();
            gi.icon_url = g.get("icon_url").as_string();
            if (gi.icon_url.empty()) {
                std::string icon = g.get("icon").as_string();
                if (!gi.id.empty() && !icon.empty()) {
                    gi.icon_url = "https://cdn.discordapp.com/icons/" + gi.id + "/" + icon + ".png?size=64";
                }
            } else {
                size_t wp = gi.icon_url.find(".webp");
                if (wp != std::string::npos) {
                    gi.icon_url.replace(wp, 5, ".png");
                }
            }
            // Preserve previously fetched voice channels
            for (const auto& old : state_.guilds) {
                if (old.id == gi.id) {
                    gi.channels_loaded = old.channels_loaded;
                    gi.voice_channels = old.voice_channels;
                    break;
                }
            }
            if (!gi.id.empty()) guilds.push_back(std::move(gi));
        }
        state_.guilds = std::move(guilds);
        if (on_log_) {
            on_log_(false, "Discord RPC GET_GUILDS: " + std::to_string(state_.guilds.size()) + " guilds");
        }
        if (!state_.guild_id.empty()) {
            for (const auto& g : state_.guilds) {
                if (g.id == state_.guild_id) {
                    state_.guild_name = g.name;
                    break;
                }
            }
        }
        // Pre-fetch channels for active guild, first favorite guild, or first guild
        if (!state_.guild_id.empty()) {
            request_guild_channels(state_.guild_id);
        } else if (!state_.guilds.empty()) {
            auto favs = config_.get().favorite_guild_ids;
            std::string initial_gid = state_.guilds.front().id;
            for (const auto& fid : favs) {
                for (const auto& g : state_.guilds) {
                    if (g.id == fid) { initial_gid = g.id; break; }
                }
                if (initial_gid == fid) break;
            }
            request_guild_channels(initial_gid);
        }
        emit_state();
        return;
    }

    if (cmd == "GET_CHANNELS") {
        std::string gid;
        {
            std::lock_guard lk(out_mu_);
            auto it = pending_guild_channels_nonce_.find(nonce);
            if (it != pending_guild_channels_nonce_.end()) {
                gid = it->second;
                pending_guild_channels_nonce_.erase(it);
            }
        }

        // Preserve previously known position/counts while refreshing
        std::map<std::string, ChannelInfo> prev_map;
        for (const auto& g : state_.guilds) {
            if (g.id == gid) {
                for (const auto& c : g.voice_channels) prev_map[c.id] = c;
                break;
            }
        }

        std::vector<ChannelInfo> vcs;
        int fallback_pos = 10000;
        for (const auto& ch : data.get("channels").as_array()) {
            int type = ch.get("type").as_int(0);
            if (type == 2 || type == 13) {
                ChannelInfo ci;
                ci.id = ch.get("id").as_string();
                ci.guild_id = ch.get("guild_id").as_string(gid);
                ci.name = ch.get("name").as_string();
                ci.type = type;
                ci.position = fallback_pos++;
                if (auto pit = prev_map.find(ci.id); pit != prev_map.end()) {
                    ci.position = pit->second.position;
                    ci.user_count = pit->second.user_count;
                    ci.user_limit = pit->second.user_limit;
                }
                if (gid.empty()) gid = ci.guild_id;
                vcs.push_back(std::move(ci));
            }
        }

        std::stable_sort(vcs.begin(), vcs.end(), [](const ChannelInfo& a, const ChannelInfo& b) {
            if (a.position != b.position) return a.position < b.position;
            return a.id < b.id;
        });

        for (auto& g : state_.guilds) {
            if (g.id == gid) {
                g.channels_loaded = true;
                g.voice_channels = vcs;
                break;
            }
        }
        if (on_log_) {
            on_log_(false, "Discord RPC GET_CHANNELS(" + gid + "): " + std::to_string(vcs.size()) + " voice channels");
        }

        // Pipeline GET_CHANNEL for each voice channel to fetch exact server `position`,
        // live `voice_states` participant count, and `user_limit` (<10ms over local pipe!)
        const size_t max_fetch = std::min<size_t>(vcs.size(), 48);
        pending_channel_details_ = static_cast<int>(max_fetch);
        for (size_t i = 0; i < max_fetch; ++i) {
            Json f = Json::object();
            f["cmd"] = "GET_CHANNEL";
            Json a = Json::object();
            a["channel_id"] = vcs[i].id;
            f["args"] = std::move(a);
            f["nonce"] = "chd_" + std::to_string(nonce_seq_.fetch_add(1, std::memory_order_relaxed));
            write_frame(pipe, kOpFrame, f.dump());
        }

        emit_state();
        return;
    }

    if (cmd == "GET_CHANNEL") {
        std::string cid = data.get("id").as_string();
        std::string gid = data.get("guild_id").as_string();
        int pos = data.get("position").as_int(0);
        int limit = data.get("user_limit").as_int(0);
        int users = static_cast<int>(data.get("voice_states").as_array().size());

        bool updated = false;
        for (auto& g : state_.guilds) {
            if (!gid.empty() && g.id != gid) continue;
            for (auto& ch : g.voice_channels) {
                if (ch.id == cid) {
                    ch.position = pos;
                    ch.user_limit = limit;
                    ch.user_count = users;
                    updated = true;
                    break;
                }
            }
            if (updated) {
                std::stable_sort(g.voice_channels.begin(), g.voice_channels.end(),
                                 [](const ChannelInfo& a, const ChannelInfo& b) {
                                     if (a.position != b.position) return a.position < b.position;
                                     return a.id < b.id;
                                 });
                break;
            }
        }
        if (pending_channel_details_ > 0) --pending_channel_details_;
        if (updated && (pending_channel_details_ <= 0 || (pending_channel_details_ % 8) == 0)) {
            emit_state();
        }
        return;
    }

    if (cmd == "SET_USER_VOICE_SETTINGS") {
        std::string uid = data.get("user_id").as_string();
        for (auto& m : state_.members) {
            if (m.user_id == uid) {
                m.local_volume = static_cast<float>(data.get("volume").as_double(m.local_volume));
                m.local_mute = data.get("mute").as_bool(m.local_mute);
                emit_state();
                break;
            }
        }
        return;
    }
}

void RpcClient::handle_frame(HANDLE pipe, uint32_t opcode, const std::string& payload) {
    if (opcode == kOpPing) {
        write_frame(pipe, kOpPong, payload);
        return;
    }
    if (opcode == kOpClose) {
        force_reconnect_.store(true, std::memory_order_relaxed);
        return;
    }
    if (opcode != kOpFrame) return;

    Json root;
    if (!Json::parse(payload, root) || !root.is_object()) return;

    std::string cmd = root.get("cmd").as_string();
    std::string evt = root.get("evt").as_string();
    std::string nonce = root.get("nonce").as_string();
    const Json& data = root.get("data");

    if (evt == "ERROR") {
        handle_response(pipe, cmd, nonce, Json(nullptr), &data);
        return;
    }
    if (cmd == "DISPATCH") {
        handle_dispatch(pipe, evt, data);
    } else {
        handle_response(pipe, cmd, nonce, data, nullptr);
    }
}

bool RpcClient::http_post_form(const std::wstring& host, const std::wstring& path,
                               const std::string& body, std::string& out_resp, int& out_status) {
    out_resp.clear();
    out_status = 0;

    HINTERNET session = WinHttpOpen(L"OvergridDiscord/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    WinHttpSetTimeouts(session, 5000, 5000, 8000, 8000);

    HINTERNET conn = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) { WinHttpCloseHandle(session); return false; }

    HINTERNET req = WinHttpOpenRequest(conn, L"POST", path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); WinHttpCloseHandle(session); return false; }

    const wchar_t* hdr = L"Content-Type: application/x-www-form-urlencoded\r\n";
    BOOL sent = WinHttpSendRequest(req, hdr, static_cast<DWORD>(-1),
                                   const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()), 0);
    bool ok = false;
    if (sent && WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        out_status = static_cast<int>(status);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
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
    WinHttpCloseHandle(session);
    return ok;
}

bool RpcClient::exchange_oauth_code(const std::string& code, std::string& out_access,
                                    std::string& out_refresh, int64_t& out_exp, std::string& out_err) {
    PluginConfig cfg = config_.get();
    std::string body = "client_id=" + url_encode(cfg.rpc_client_id) +
                       "&client_secret=" + url_encode(cfg.rpc_client_secret) +
                       "&grant_type=authorization_code" +
                       "&code=" + url_encode(code) +
                       "&redirect_uri=" + url_encode(cfg.rpc_redirect_uri);
    std::string resp;
    int status = 0;
    if (!http_post_form(L"discord.com", L"/api/oauth2/token", body, resp, status)) {
        out_err = "HTTP " + std::to_string(status) + " " + resp.substr(0, 120);
        return false;
    }
    Json j;
    if (!Json::parse(resp, j) || !j.is_object()) {
        out_err = "Invalid JSON response";
        return false;
    }
    out_access = j.get("access_token").as_string();
    out_refresh = j.get("refresh_token").as_string();
    int64_t expires_in = j.get("expires_in").as_i64(604800);
    out_exp = unix_now_sec() + expires_in;
    return !out_access.empty();
}

bool RpcClient::refresh_oauth_token(const std::string& refresh_tok, std::string& out_access,
                                    std::string& out_refresh, int64_t& out_exp, std::string& out_err) {
    PluginConfig cfg = config_.get();
    std::string body = "client_id=" + url_encode(cfg.rpc_client_id) +
                       "&client_secret=" + url_encode(cfg.rpc_client_secret) +
                       "&grant_type=refresh_token" +
                       "&refresh_token=" + url_encode(refresh_tok);
    std::string resp;
    int status = 0;
    if (!http_post_form(L"discord.com", L"/api/oauth2/token", body, resp, status)) {
        out_err = "HTTP " + std::to_string(status);
        return false;
    }
    Json j;
    if (!Json::parse(resp, j) || !j.is_object()) {
        out_err = "Invalid JSON";
        return false;
    }
    out_access = j.get("access_token").as_string();
    out_refresh = j.get("refresh_token").as_string();
    int64_t expires_in = j.get("expires_in").as_i64(604800);
    out_exp = unix_now_sec() + expires_in;
    return !out_access.empty();
}

void RpcClient::worker_loop() {
    while (running_.load(std::memory_order_relaxed)) {
        force_reconnect_.store(false, std::memory_order_relaxed);
        authenticated_ = false;
        subscribed_channel_id_.clear();

        PluginConfig cfg = config_.get();
        HANDLE pipe = open_discord_pipe();
        if (pipe == INVALID_HANDLE_VALUE) {
            state_.connected = false;
            state_.pipe_found = false;
            state_.authorizing = false;
            state_.needs_setup = cfg.rpc_client_id.empty();
            emit_state();
            WaitForSingleObject(wake_event_, 4000);
            continue;
        }

        state_.pipe_found = true;
        if (cfg.rpc_client_id.empty() || cfg.rpc_access_token.empty()) {
            CloseHandle(pipe);
            state_.connected = false;
            state_.needs_setup = true;
            emit_state();
            WaitForSingleObject(wake_event_, 5000);
            continue;
        }

        state_.needs_setup = false;
        Json hs = Json::object();
        hs["v"] = 1;
        hs["client_id"] = cfg.rpc_client_id;
        if (!write_frame(pipe, kOpHandshake, hs.dump())) {
            CloseHandle(pipe);
            WaitForSingleObject(wake_event_, 3000);
            continue;
        }

        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        while (running_.load(std::memory_order_relaxed) && !force_reconnect_.load(std::memory_order_relaxed)) {
            uint32_t op = 0;
            std::string payload;
            if (!read_frame_async(pipe, ov, op, payload)) {
                break;
            }
            handle_frame(pipe, op, payload);
            send_queued(pipe);
        }

        CloseHandle(ov.hEvent);
        CloseHandle(pipe);

        state_.connected = false;
        state_.authorizing = false;
        state_.in_voice = false;
        state_.members.clear();
        state_.ping = {};
        emit_state();

        if (running_.load(std::memory_order_relaxed) && !force_reconnect_.load(std::memory_order_relaxed)) {
            WaitForSingleObject(wake_event_, 3000);
        }
    }
}

} // namespace ogd
