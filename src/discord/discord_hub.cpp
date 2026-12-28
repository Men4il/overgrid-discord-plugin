#include "discord/discord_hub.hpp"
#include "capture/uia_screenshare.hpp"

#include <algorithm>
#include <cmath>

namespace ogd {

DiscordHub::DiscordHub()
    : rpc_(config_) {
    snap_ = std::make_shared<DiscordSnapshot>();
}

DiscordHub::~DiscordHub() {
    stop();
}

void DiscordHub::start(const std::string& data_dir,
                       SnapshotCallback on_update,
                       LogCallback on_log,
                       NotifyCallback on_notify,
                       EvictCallback on_evict_image) {
    on_update_ = std::move(on_update);
    on_log_ = std::move(on_log);
    on_notify_ = std::move(on_notify);

    config_.init(data_dir);
    auto cfg = config_.get();
    {
        std::lock_guard lk(merge_mu_);
        oauth_logged_in_ = !cfg.rpc_access_token.empty();
        oauth_user_id_ = cfg.oauth_user_id;
        oauth_username_ = cfg.oauth_username;
        oauth_avatar_url_ = cfg.oauth_avatar_url;
    }

    avatars_.start(
        [this] { if (on_update_) on_update_(); },
        std::move(on_evict_image));

    wasapi_.start([this](const WasapiState& ws) {
        {
            std::lock_guard lk(merge_mu_);
            last_wasapi_ = ws;
        }
        rebuild_snapshot();
    });

    if (cfg.bridge_enabled) {
        bridge_.start(
            cfg.bridge_port,
            [this](const BridgeStateData& bs) {
                {
                    std::lock_guard lk(merge_mu_);
                    last_bridge_ = bs;
                }
                rebuild_snapshot();
            },
            on_log_,
            [this](bool ok, const std::string& /*action*/, const std::string& msg) {
                if (!ok && on_log_) on_log_(true, "Bridge stream error: " + msg);
                if (on_notify_ && !msg.empty()) {
                    on_notify_("Discord Стрим", msg, ok ? "🖥" : "⚠");
                }
            });
    }

    rpc_.start(
        [this](const RpcStateData& rs) {
            {
                std::lock_guard lk(merge_mu_);
                last_rpc_ = rs;
                if (!rs.in_voice) {
                    uia_streaming_hint_ = false;
                    uia_streaming_target_.clear();
                }
            }
            rebuild_snapshot();
        },
        on_log_);

    UiaScreenShare::prewarm_accessibility_async();
    rebuild_snapshot();

    // Hydrate OAuth guild icons & profile avatar on startup if a token is already stored
    if (!cfg.rpc_access_token.empty()) {
        std::string token = cfg.rpc_access_token;
        auto alive = alive_;
        startup_profile_worker_ = std::thread([this, alive, token] {
            OAuthSessionResult res{};
            if (OAuthPkceClient::fetch_user_profile_and_guilds(token, res) &&
                alive && alive->load(std::memory_order_relaxed)) {
                {
                    std::lock_guard lk(merge_mu_);
                    if (!res.user_id.empty()) oauth_user_id_ = res.user_id;
                    if (!res.display_name.empty()) oauth_username_ = res.display_name;
                    else if (!res.username.empty()) oauth_username_ = res.username;
                    if (!res.avatar_url.empty()) oauth_avatar_url_ = res.avatar_url;
                    if (!res.guilds.empty()) oauth_guilds_ = std::move(res.guilds);
                }
                rebuild_snapshot();
            }
        });
    }
}

void DiscordHub::stop() {
    if (alive_) alive_->store(false, std::memory_order_relaxed);
    if (startup_profile_worker_.joinable()) startup_profile_worker_.join();
    oauth_.cancel();
    rpc_.stop();
    bridge_.stop();
    wasapi_.stop();
    avatars_.stop();
}

std::shared_ptr<const DiscordSnapshot> DiscordHub::snapshot() const {
    std::lock_guard lk(snap_mu_);
    return snap_;
}

void DiscordHub::rebuild_snapshot() {
    auto next = std::make_shared<DiscordSnapshot>();
    auto cfg = config_.get();
    bool need_proc_probe = false;
    {
        std::lock_guard lk(merge_mu_);
        next->revision = ++rev_;

        // Always populate WASAPI audio session state
        next->wasapi_available = last_wasapi_.available;
        next->wasapi_volume = last_wasapi_.volume;
        next->wasapi_muted = last_wasapi_.muted;
        next->wasapi_peak = last_wasapi_.peak;

        next->bridge_connected = last_bridge_.connected;
        next->rpc_connected = last_rpc_.connected;
        next->oauth_logged_in = oauth_logged_in_ || last_rpc_.connected || last_bridge_.connected;
        next->auth_in_progress = auth_in_progress_;
        next->self_user_id = oauth_user_id_;
        next->self_username = oauth_username_;
        next->self_avatar_url = oauth_avatar_url_;
        next->self_status = self_status_.empty() ? "online" : self_status_;

        if (last_bridge_.connected || last_rpc_.pipe_found || last_wasapi_.available) {
            next->discord_running = true;
            cached_discord_running_.store(true, std::memory_order_relaxed);
        } else {
            uint64_t now_ms = GetTickCount64();
            uint64_t prev_ms = last_proc_check_ms_.load(std::memory_order_relaxed);
            if (prev_ms == 0 || (now_ms - prev_ms) >= 2500ULL) {
                need_proc_probe = true;
            }
            next->discord_running = cached_discord_running_.load(std::memory_order_relaxed);
        }

        if (last_bridge_.connected) {
            next->transport = TransportKind::LocalBridge;
            next->phase = ConnectionPhase::Connected;
            next->status_text = "Bridge активен";
            if (!last_bridge_.self_user_id.empty()) next->self_user_id = last_bridge_.self_user_id;
            if (!last_bridge_.self_username.empty()) next->self_username = last_bridge_.self_username;
            if (!last_bridge_.self_avatar_url.empty()) next->self_avatar_url = last_bridge_.self_avatar_url;
            if (!last_bridge_.self_status.empty()) {
                next->self_status = last_bridge_.self_status;
                self_status_ = last_bridge_.self_status;
            }
            next->in_voice = last_bridge_.in_voice;
            next->guild_id = last_bridge_.guild_id;
            next->guild_name = last_bridge_.guild_name;
            next->channel_id = last_bridge_.channel_id;
            next->channel_name = last_bridge_.channel_name;
            next->self_mute = last_bridge_.self_mute;
            next->self_deaf = last_bridge_.self_deaf;
            next->streaming = last_bridge_.streaming;
            next->streaming_target = last_bridge_.streaming_target;
            next->streaming_source_id = last_bridge_.streaming_source_id;
            next->output_volume = last_bridge_.output_volume;
            next->input_volume = last_bridge_.input_volume;
            next->ping = last_bridge_.ping;
            next->members = last_bridge_.members;
            next->guilds = last_bridge_.guilds;
        } else if (last_rpc_.connected) {
            next->transport = TransportKind::LocalRpc;
            next->phase = ConnectionPhase::Connected;
            next->status_text = next->self_username.empty() ? "Discord подключён" : ("@" + next->self_username);
            if (!last_rpc_.self_user_id.empty()) next->self_user_id = last_rpc_.self_user_id;
            if (!last_rpc_.self_username.empty()) next->self_username = last_rpc_.self_username;
            next->in_voice = last_rpc_.in_voice;
            next->guild_id = last_rpc_.guild_id;
            next->guild_name = last_rpc_.guild_name;
            next->channel_id = last_rpc_.channel_id;
            next->channel_name = last_rpc_.channel_name;
            next->self_mute = last_rpc_.self_mute;
            next->self_deaf = last_rpc_.self_deaf;
            next->streaming = uia_streaming_hint_ && last_rpc_.in_voice;
            next->streaming_target = uia_streaming_target_;
            next->output_volume = last_rpc_.output_volume;
            next->input_volume = last_rpc_.input_volume;
            next->ping = last_rpc_.ping;
            next->members = last_rpc_.members;
            next->guilds = last_rpc_.guilds.empty() ? oauth_guilds_ : last_rpc_.guilds;
        } else {
            next->transport = last_wasapi_.available ? TransportKind::WasapiOnly : TransportKind::None;
            next->guilds = oauth_guilds_;
            if (auth_in_progress_) {
                next->phase = ConnectionPhase::Authorizing;
                next->status_text = "Вход в браузере...";
            } else if (!oauth_error_.empty()) {
                next->phase = ConnectionPhase::Error;
                next->status_text = "Ошибка входа";
                next->error_text = oauth_error_;
            } else if (oauth_logged_in_) {
                next->phase = ConnectionPhase::Connected;
                next->status_text = next->self_username.empty() ? "Вход выполнен" : ("@" + next->self_username);
                if (!last_rpc_.error_text.empty()) next->error_text = last_rpc_.error_text;
            } else if (!next->discord_running) {
                next->phase = ConnectionPhase::DiscordNotRunning;
                next->status_text = "Войти в Discord";
            } else {
                next->phase = ConnectionPhase::NeedsRpcSetup;
                next->status_text = "Войти в Discord";
            }
        }

        // Mark and pin favorite guilds to the very top of the server list
        next->stream_keybind_enabled = cfg.stream_keybind_enabled;
        next->stream_keybind_vk = cfg.stream_keybind_vk;
        next->stream_keybind_mods = cfg.stream_keybind_mods;
        next->keybind_bind_countdown = keybind_bind_countdown_;
        next->last_stream_source_id = cfg.last_stream_source_id;
        next->last_stream_source_title = cfg.last_stream_source_title;
        next->last_stream_is_monitor = cfg.last_stream_is_monitor;
        next->bridge_sources = last_bridge_.desktop_sources;
        next->screenshare_mode = last_bridge_.connected
            ? ScreenShareMode::Bridge
            : (cfg.stream_keybind_enabled ? ScreenShareMode::Keybind : ScreenShareMode::SmartUia);

        // Backfill missing guild icon_urls from OAuth guilds list when RPC/Bridge omits them
        if (!oauth_guilds_.empty()) {
            for (auto& g : next->guilds) {
                if (g.icon_url.empty()) {
                    for (const auto& og : oauth_guilds_) {
                        if (og.id == g.id && !og.icon_url.empty()) {
                            g.icon_url = og.icon_url;
                            break;
                        }
                    }
                }
            }
        }

        auto& favs = cfg.favorite_guild_ids;
        for (auto& g : next->guilds) {
            g.is_favorite = (std::find(favs.begin(), favs.end(), g.id) != favs.end());
        }
        std::stable_sort(next->guilds.begin(), next->guilds.end(),
                         [](const GuildInfo& a, const GuildInfo& b) {
                             return a.is_favorite && !b.is_favorite;
                         });

        // Default guild selection for Channels bubble
        if (!selected_guild_id_.empty()) {
            next->selected_guild_id = selected_guild_id_;
        } else if (!next->guild_id.empty()) {
            next->selected_guild_id = next->guild_id;
        } else if (!next->guilds.empty()) {
            next->selected_guild_id = next->guilds.front().id;
        }
    }

    // Check Discord process outside merge_mu_ at most once every 2.5s when disconnected
    if (need_proc_probe) {
        bool running = UiaScreenShare::is_discord_running();
        cached_discord_running_.store(running, std::memory_order_relaxed);
        last_proc_check_ms_.store(GetTickCount64(), std::memory_order_relaxed);
        next->discord_running = running;
        if (!next->bridge_connected && !next->rpc_connected && !next->auth_in_progress &&
            next->error_text.empty() && !next->oauth_logged_in) {
            next->phase = running ? ConnectionPhase::NeedsRpcSetup : ConnectionPhase::DiscordNotRunning;
        }
    }

    // Pre-warm avatars & guild icons outside merge_mu_ to avoid nested lock contention
    if (!next->self_avatar_url.empty()) {
        avatars_.get_or_fetch(next->self_avatar_url);
    }
    for (auto& m : next->members) {
        if (!m.avatar_url.empty()) {
            m.avatar_cache_key = AvatarCache::hash_key(m.avatar_url);
            avatars_.get_or_fetch(m.avatar_url);
        }
    }
    for (const auto& g : next->guilds) {
        if (!g.icon_url.empty()) {
            avatars_.get_or_fetch(g.icon_url);
        }
    }

    {
        std::lock_guard lk(snap_mu_);
        snap_ = std::move(next);
    }

    if (on_update_) on_update_();
}

void DiscordHub::toggle_mute() {
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "toggle_mute";
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.set_mute(!s->self_mute);
    } else if (on_notify_) {
        on_notify_("Discord", "Настройте RPC или подключите Bridge для управления микрофоном.", "🎙");
    }
}

void DiscordHub::toggle_deaf() {
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "toggle_deaf";
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.set_deaf(!s->self_deaf);
    } else {
        toggle_wasapi_mute();
    }
}

void DiscordHub::set_output_volume(float vol_0_200) {
    vol_0_200 = std::clamp(vol_0_200, 0.0f, 200.0f);
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "set_output_volume";
        c["value"] = static_cast<double>(vol_0_200);
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.set_output_volume(vol_0_200);
    } else {
        wasapi_.set_volume(std::clamp(vol_0_200 / 100.0f, 0.0f, 1.0f));
    }
}

void DiscordHub::set_input_volume(float vol_0_100) {
    vol_0_100 = std::clamp(vol_0_100, 0.0f, 100.0f);
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "set_input_volume";
        c["value"] = static_cast<double>(vol_0_100);
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.set_input_volume(vol_0_100);
    }
}

void DiscordHub::adjust_master_volume(float delta_0_1) {
    auto s = snapshot();
    if (s->wasapi_available) {
        wasapi_.adjust_volume(delta_0_1);
    } else if (s->bridge_connected || s->rpc_connected) {
        set_output_volume(s->output_volume + delta_0_1 * 100.0f);
    }
}

void DiscordHub::set_wasapi_volume(float vol_0_1) {
    wasapi_.set_volume(vol_0_1);
}

void DiscordHub::toggle_wasapi_mute() {
    wasapi_.set_muted(!wasapi_.state().muted);
}

void DiscordHub::select_voice_channel(const std::string& channel_id) {
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "select_channel";
        if (channel_id.empty()) c["channel_id"] = nullptr;
        else c["channel_id"] = channel_id;
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.select_voice_channel(channel_id);
    } else if (on_notify_) {
        on_notify_("Discord", "Подключите Discord RPC или Bridge для смены голосового канала.", "🔊");
    }
}

void DiscordHub::disconnect_voice() {
    select_voice_channel({});
}

void DiscordHub::request_guild_channels(const std::string& guild_id) {
    set_selected_guild_filter(guild_id);
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "request_guilds";
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.request_guild_channels(guild_id);
    }
}

void DiscordHub::set_selected_guild_filter(const std::string& guild_id) {
    {
        std::lock_guard lk(merge_mu_);
        selected_guild_id_ = guild_id;
    }
    rebuild_snapshot();
}

void DiscordHub::toggle_favorite_guild(const std::string& guild_id) {
    config_.toggle_favorite_guild(guild_id);
    rebuild_snapshot();
}

void DiscordHub::set_member_volume(const std::string& user_id, float volume_0_200, bool local_mute) {
    volume_0_200 = std::clamp(volume_0_200, 0.0f, 200.0f);
    auto s = snapshot();
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "set_user_volume";
        c["user_id"] = user_id;
        c["volume"] = static_cast<double>(volume_0_200);
        c["mute"] = local_mute;
        bridge_.send_command(c);
    } else if (s->rpc_connected) {
        rpc_.set_user_voice_settings(user_id, volume_0_200, local_mute);
    }
}

void DiscordHub::start_screen_share(const CaptureSource& source, const StreamSettings& settings) {
    // Save preferred stream settings & last chosen source for 1-click Quick Start
    auto cfg = config_.get();
    cfg.stream_defaults = settings;
    if (!source.id.empty()) {
        cfg.last_stream_source_id = source.id;
        cfg.last_stream_source_title = source.title;
        cfg.last_stream_is_monitor = source.is_monitor;
    }
    config_.update(cfg);

    auto s = snapshot();
    auto alive = alive_;

    // Tier 1: Local WebSocket Bridge (Vencord / BetterDiscord) -> 0-focus, ANY monitor or ANY window via WGC sourceId!
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "start_stream";
        c["source_id"] = source.id;
        c["title"] = source.title;
        c["pid"] = static_cast<int>(source.pid);
        c["is_monitor"] = source.is_monitor;
        c["resolution"] = settings.resolution;
        c["fps"] = settings.fps;
        c["audio"] = settings.include_audio;
        bridge_.send_command(c);
        rebuild_snapshot();
        return;
    }

    // Tier 2/3 on Vanilla Discord:
    // Note: Discord's F19 keybind only streams registered games, NOT arbitrary windows or monitors!
    // So when the user explicitly picks a specific monitor or window from the list, use Smart UIA
    // modal auto-selection (InvokePattern + SelectionItemPattern) which selects ANY window/monitor!
    std::string title = source.title;
    UiaScreenShare::start_stream_smart_async(source, settings,
        [this, alive, title](bool ok, const std::string& msg) {
            if (!alive || !alive->load(std::memory_order_relaxed)) return;
            if (ok && (msg.starts_with("Запущена трансляция:") || msg.starts_with("Демонстрация запущена:"))) {
                {
                    std::lock_guard lk(merge_mu_);
                    uia_streaming_hint_ = true;
                    uia_streaming_target_ = title;
                }
                rebuild_snapshot();
            }
            if (on_notify_) on_notify_("Discord Стрим", msg, ok ? "🖥" : "⚠");
        });
    rebuild_snapshot();
}

void DiscordHub::stop_screen_share() {
    auto s = snapshot();
    auto cfg = config_.get();
    auto alive = alive_;

    // Tier 1: Bridge
    if (s->bridge_connected) {
        Json c = Json::object();
        c["cmd"] = "stop_stream";
        bridge_.send_command(c);
        return;
    }

    // Tier 2: Keybind Relay (0-focus toggle off when started via keybind)
    if (cfg.stream_keybind_enabled && cfg.stream_keybind_vk != 0 && s->streaming) {
        UiaScreenShare::trigger_discord_keybind_async(
            cfg.stream_keybind_vk, cfg.stream_keybind_mods, 0,
            [this, alive](bool ok, const std::string& msg) {
                if (!alive || !alive->load(std::memory_order_relaxed)) return;
                if (ok) {
                    {
                        std::lock_guard lk(merge_mu_);
                        uia_streaming_hint_ = false;
                        uia_streaming_target_.clear();
                    }
                    rebuild_snapshot();
                }
                if (on_notify_) on_notify_("Discord Стрим", ok ? "Демонстрация остановлена" : msg, ok ? "🖥" : "⚠");
            });
        return;
    }

    // Tier 3: Smart UIA Stop
    UiaScreenShare::stop_stream_async([this, alive](bool ok, const std::string& msg) {
        if (!alive || !alive->load(std::memory_order_relaxed)) return;
        if (ok) {
            {
                std::lock_guard lk(merge_mu_);
                uia_streaming_hint_ = false;
                uia_streaming_target_.clear();
            }
            rebuild_snapshot();
        }
        if (on_notify_) on_notify_("Discord Стрим", msg, ok ? "🖥" : "⚠");
    });
}

void DiscordHub::quick_toggle_screen_share() {
    auto s = snapshot();
    auto cfg = config_.get();
    auto alive = alive_;

    if (s->streaming) {
        stop_screen_share();
        return;
    }

    // Tier 1: Bridge -> 1-click repeat last source (or primary monitor)
    if (s->bridge_connected) {
        CaptureSource src;
        if (!cfg.last_stream_source_id.empty()) {
            src.id = cfg.last_stream_source_id;
            src.title = cfg.last_stream_source_title.empty() ? "Последний источник" : cfg.last_stream_source_title;
            src.is_monitor = cfg.last_stream_is_monitor;
        } else {
            src.id = "screen:0:0";
            src.title = "Экран 1";
            src.is_monitor = true;
        }
        start_screen_share(src, cfg.stream_defaults);
        return;
    }

    // Tier 2: Vanilla Discord Keybind Relay -> 0-focus instant Go Live of active game/window
    if (cfg.stream_keybind_enabled && cfg.stream_keybind_vk != 0) {
        UiaScreenShare::trigger_discord_keybind_async(
            cfg.stream_keybind_vk, cfg.stream_keybind_mods, 0,
            [this, alive](bool ok, const std::string& msg) {
                if (!alive || !alive->load(std::memory_order_relaxed)) return;
                if (ok) {
                    {
                        std::lock_guard lk(merge_mu_);
                        uia_streaming_hint_ = !uia_streaming_hint_;
                        uia_streaming_target_ = uia_streaming_hint_ ? "Активное окно" : "";
                    }
                    rebuild_snapshot();
                }
                if (on_notify_) on_notify_("Discord Стрим", msg, ok ? "🖥" : "⚠");
            });
        return;
    }

    // Tier 3: Open Discord's native Go Live picker in 1 step
    open_discord_stream_picker();
}

void DiscordHub::open_discord_stream_picker() {
    auto alive = alive_;
    UiaScreenShare::open_picker_async([this, alive](bool ok, const std::string& msg) {
        if (!alive || !alive->load(std::memory_order_relaxed)) return;
        if (on_notify_) on_notify_("Discord Стрим", msg, ok ? "🖥" : "⚠");
    });
}

void DiscordHub::request_bridge_sources() {
    if (bridge_.is_connected()) {
        Json c = Json::object();
        c["cmd"] = "request_sources";
        bridge_.send_command(c);
    } else {
        UiaScreenShare::prewarm_accessibility_async();
    }
}

void DiscordHub::set_stream_keybind(bool enabled, uint32_t vk, uint32_t mods) {
    auto cfg = config_.get();
    cfg.stream_keybind_enabled = enabled;
    if (vk != 0) cfg.stream_keybind_vk = vk;
    cfg.stream_keybind_mods = mods;
    config_.update(cfg);
    rebuild_snapshot();
}

void DiscordHub::start_keybind_bind_helper() {
    {
        std::lock_guard lk(merge_mu_);
        if (keybind_bind_countdown_ > 0) return;
        keybind_bind_countdown_ = 3;
    }
    rebuild_snapshot();

    auto cfg = config_.get();
    uint32_t vk = cfg.stream_keybind_vk ? cfg.stream_keybind_vk : static_cast<uint32_t>(VK_F19);
    uint32_t mods = cfg.stream_keybind_mods;
    auto alive = alive_;

    if (on_notify_) {
        std::string lbl = UiaScreenShare::format_keybind(vk, mods);
        on_notify_("Привязка " + lbl, "Откройте в Discord: Горячие клавиши → «Переключить трансляцию» → Записать (3 сек...)", "⌨");
    }

    UiaScreenShare::send_bind_key_after_delay_async(
        vk, mods, 3,
        [this, alive](int sec) {
            if (!alive || !alive->load(std::memory_order_relaxed)) return;
            {
                std::lock_guard lk(merge_mu_);
                keybind_bind_countdown_ = sec;
            }
            rebuild_snapshot();
        },
        [this, alive, vk, mods](bool ok, const std::string& msg) {
            if (!alive || !alive->load(std::memory_order_relaxed)) return;
            if (ok) {
                auto c = config_.get();
                c.stream_keybind_enabled = true;
                c.stream_keybind_vk = vk;
                c.stream_keybind_mods = mods;
                config_.update(c);
            }
            {
                std::lock_guard lk(merge_mu_);
                keybind_bind_countdown_ = 0;
            }
            rebuild_snapshot();
            if (on_notify_) on_notify_("Хоткей Discord", msg, ok ? "✓" : "⚠");
        });
}

void DiscordHub::start_discord_login(const std::string& client_id, bool request_rpc_scopes) {
    auto cfg = config_.get();
    cfg.rpc_client_id = client_id;
    cfg.rpc_client_secret.clear(); // Pure PKCE public client flow — no Client Secret needed!
    cfg.rpc_redirect_uri = OAuthPkceClient::kRedirectUri;
    cfg.request_rpc_scopes = request_rpc_scopes;
    config_.update(cfg);

    {
        std::lock_guard lk(merge_mu_);
        auth_in_progress_ = true;
        oauth_error_.clear();
    }
    rebuild_snapshot();

    if (on_notify_) {
        on_notify_("Discord", "Откройте браузер и подтвердите вход в Discord.", "🔐");
    }

    oauth_.start_browser_login(client_id, request_rpc_scopes,
        [this, client_id, request_rpc_scopes](const OAuthSessionResult& res) {
            if (res.ok) {
                config_.update_oauth_session(
                    client_id,
                    request_rpc_scopes,
                    res.access_token,
                    res.refresh_token,
                    res.expires_at,
                    res.user_id,
                    res.display_name.empty() ? res.username : res.display_name,
                    res.avatar_url);
                {
                    std::lock_guard lk(merge_mu_);
                    auth_in_progress_ = false;
                    oauth_logged_in_ = true;
                    oauth_error_.clear();
                    oauth_user_id_ = res.user_id;
                    oauth_username_ = res.display_name.empty() ? res.username : res.display_name;
                    oauth_avatar_url_ = res.avatar_url;
                    oauth_guilds_ = res.guilds;
                }
                rpc_.reload_config();
                rebuild_snapshot();
                if (on_notify_) {
                    std::string who = res.display_name.empty() ? res.username : res.display_name;
                    on_notify_("Discord", "Вход выполнен: @" + who, "✓");
                }
            } else {
                {
                    std::lock_guard lk(merge_mu_);
                    auth_in_progress_ = false;
                    oauth_error_ = res.error;
                }
                rebuild_snapshot();
                if (on_notify_) {
                    on_notify_("Ошибка авторизации Discord", res.error, "⚠");
                }
            }
        });
}

void DiscordHub::logout_discord() {
    oauth_.cancel();
    config_.clear_tokens();
    {
        std::lock_guard lk(merge_mu_);
        auth_in_progress_ = false;
        oauth_logged_in_ = false;
        oauth_error_.clear();
        oauth_user_id_.clear();
        oauth_username_.clear();
        oauth_avatar_url_.clear();
        oauth_guilds_.clear();
    }
    rpc_.reload_config();
    rebuild_snapshot();
    if (on_notify_) {
        on_notify_("Discord", "Вы вышли из аккаунта Discord.", "🔓");
    }
}

void DiscordHub::trigger_rpc_authorize() {
    auto cfg = config_.get();
    if (!cfg.rpc_client_id.empty()) {
        if (!cfg.rpc_access_token.empty()) {
            rpc_.reload_config();
        } else {
            start_discord_login(cfg.rpc_client_id, cfg.request_rpc_scopes);
        }
    }
}

void DiscordHub::set_user_status(const std::string& status) {
    if (status != "online" && status != "idle" && status != "dnd" && status != "invisible") {
        return;
    }
    bool bridge_ok = false;
    {
        std::lock_guard lk(merge_mu_);
        self_status_ = status;
        bridge_ok = last_bridge_.connected;
        if (bridge_ok) {
            last_bridge_.self_status = status;
        }
    }
    rebuild_snapshot();

    if (bridge_ok) {
        Json c = Json::object();
        c["cmd"] = "set_status";
        c["status"] = status;
        bridge_.send_command(c);
    } else if (on_notify_) {
        on_notify_("Статус Discord", "Для синхронизации статуса с Discord подключите Bridge-плагин.", "●");
    }
}

} // namespace ogd
