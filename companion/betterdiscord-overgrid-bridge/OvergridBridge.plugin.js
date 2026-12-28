/**
 * @name OvergridBridge
 * @description Zero-flicker loopback bridge for Overgrid Native Discord Overlay Widget (ws://127.0.0.1:17492). Uses pure FluxDispatcher actions — resilient to Discord webpack updates!
 * @version 1.2.0
 * @author DiscordOverlay
 */

module.exports = class OvergridBridge {
    constructor() {
        this.ws = null;
        this.reconnectTimer = null;
        this.pushTimer = null;
        this.pingTimer = null;
        this.active = false;
        this.lastTargetName = "";
        this.lastTargetId = "";
        this.onVoiceEvent = () => this.schedulePush(false);
        this.onGuildEvent = () => this.schedulePush(true);
    }

    initModules() {
        const W = BdApi.Webpack;
        this.FluxDispatcher = W.getByKeys("dispatch", "subscribe");
        this.SelectedChannelStore = W.getStore("SelectedChannelStore");
        this.UserStore = W.getStore("UserStore");
        this.GuildStore = W.getStore("GuildStore");
        this.ChannelStore = W.getStore("ChannelStore");
        this.VoiceStateStore = W.getStore("VoiceStateStore");
        this.RTCConnectionStore = W.getStore("RTCConnectionStore");
        this.MediaEngineStore = W.getStore("MediaEngineStore");
        this.SpeakingStore = W.getStore("SpeakingStore");
        this.PresenceStore = W.getStore("PresenceStore");
        this.SelfPresenceStore = W.getStore("SelfPresenceStore");
        this.UserSettingsProtoStore = W.getStore("UserSettingsProtoStore");
        this.ApplicationStreamingStore = W.getStore("ApplicationStreamingStore");
        this.VoiceActions = W.getByKeys("toggleSelfMute", "toggleSelfDeaf");
        this.ChannelActions = W.getByKeys("selectVoiceChannel");
        this.AudioSettingsActions = W.getByKeys("setLocalVolume", "toggleLocalMute");
        this.MediaEngineActions = W.getByKeys("setGoLiveSource");
        this.UserSettingsActionCreators = W.getByKeys("PreloadedUserSettingsActionCreators");
        this.RestAPI = W.getByKeys("get", "post", "patch");
    }

    sendJson(obj) {
        if (!this.ws || this.ws.readyState !== WebSocket.OPEN) return;
        try { this.ws.send(JSON.stringify(obj)); } catch {}
    }

    getActiveGoLiveSourceId() {
        try {
            const src = this.MediaEngineStore?.getGoLiveSource?.();
            if (src?.desktopSource?.id) return String(src.desktopSource.id);
        } catch {}
        return this.lastTargetId;
    }

    buildGuildsPayload() {
        const guilds = [];
        const allGuilds = Object.values(this.GuildStore?.getGuilds?.() ?? {});
        for (const g of allGuilds) {
            const rawChannels = this.ChannelStore?.getMutableGuildChannelsForGuild?.(g.id) ?? {};
            const catPos = new Map();
            for (const ch of Object.values(rawChannels)) {
                if (ch && ch.type === 4) catPos.set(ch.id, ch.position ?? 0);
            }
            const voiceChannels = [];
            for (const ch of Object.values(rawChannels)) {
                if (ch && (ch.type === 2 || ch.type === 13)) {
                    const states = this.VoiceStateStore?.getVoiceStatesForChannel?.(ch.id) ?? {};
                    voiceChannels.push({
                        id: ch.id,
                        name: ch.name,
                        type: ch.type,
                        position: ch.position ?? 0,
                        _catPos: ch.parent_id ? (catPos.get(ch.parent_id) ?? 9999) : -1,
                        user_count: Object.keys(states).length,
                        user_limit: ch.userLimit ?? 0
                    });
                }
            }
            voiceChannels.sort((a, b) => (a._catPos - b._catPos) || (a.position - b.position));
            if (voiceChannels.length > 0) {
                const iconUrl = g.icon ? `https://cdn.discordapp.com/icons/${g.id}/${g.icon}.png?size=64` : "";
                guilds.push({ id: g.id, name: g.name, icon_url: iconUrl, channels: voiceChannels });
            }
        }
        return guilds;
    }

    buildStatePayload(includeGuilds = false) {
        const me = this.UserStore?.getCurrentUser?.();
        const channelId = this.SelectedChannelStore?.getVoiceChannelId?.() ?? "";
        const channel = channelId ? this.ChannelStore?.getChannel?.(channelId) : null;
        const guildId = channel?.guild_id ?? "";
        const guild = guildId ? this.GuildStore?.getGuild?.(guildId) : null;

        const members = [];
        if (channelId) {
            const states = this.VoiceStateStore?.getVoiceStatesForChannel?.(channelId) ?? {};
            for (const vs of Object.values(states)) {
                const u = this.UserStore?.getUser?.(vs.userId);
                if (!u) continue;
                const avatarUrl = u.avatar ? `https://cdn.discordapp.com/avatars/${u.id}/${u.avatar}.png?size=64` : "";
                members.push({
                    user_id: u.id,
                    username: u.username ?? "",
                    display_name: u.globalName ?? u.username ?? "",
                    avatar_url: avatarUrl,
                    is_self: me?.id === u.id,
                    speaking: !!this.SpeakingStore?.isSpeaking?.(u.id),
                    self_mute: !!vs.selfMute,
                    self_deaf: !!vs.selfDeaf,
                    server_mute: !!vs.mute,
                    server_deaf: !!vs.deaf,
                    streaming: !!vs.selfStream,
                    video: !!vs.selfVideo,
                    local_mute: !!this.MediaEngineStore?.isLocalMute?.(u.id),
                    local_volume: Math.round(this.MediaEngineStore?.getLocalVolume?.(u.id) ?? 100)
                });
            }
        }

        const rawPings = this.RTCConnectionStore?.getPings?.() ?? [];
        const pingHistory = rawPings.slice(-24).map((p) => Math.round(typeof p === "number" ? p : p?.value ?? 0));
        const lastPing = Math.round(this.RTCConnectionStore?.getLastPing?.() ?? (pingHistory.at(-1) ?? 0));
        const avgPing = Math.round(this.RTCConnectionStore?.getAveragePing?.() ?? lastPing);
        const activeStream = this.ApplicationStreamingStore?.getCurrentUserActiveStream?.();
        if (!activeStream) {
            this.lastTargetName = "";
            this.lastTargetId = "";
        }

        const selfAvatarUrl = me?.avatar ? `https://cdn.discordapp.com/avatars/${me.id}/${me.avatar}.png?size=64` : "";
        let selfStatus = "online";
        try {
            const st = this.UserSettingsProtoStore?.settings?.status?.status?.value
                ?? this.SelfPresenceStore?.getStatus?.()
                ?? this.PresenceStore?.getStatus?.(me?.id);
            if (st === "online" || st === "idle" || st === "dnd" || st === "invisible") selfStatus = st;
        } catch {}

        const payload = {
            type: "state",
            self_user_id: me?.id ?? "",
            self_username: me?.username ?? "",
            self_avatar_url: selfAvatarUrl,
            self_status: selfStatus,
            in_voice: !!channelId,
            guild_id: guildId,
            guild_name: guild?.name ?? "",
            channel_id: channelId,
            channel_name: channel?.name ?? "",
            self_mute: !!this.MediaEngineStore?.isSelfMute?.(),
            self_deaf: !!this.MediaEngineStore?.isSelfDeaf?.(),
            streaming: !!activeStream,
            streaming_target: activeStream ? (this.lastTargetName || "Go Live") : "",
            streaming_source_id: activeStream ? this.getActiveGoLiveSourceId() : "",
            output_volume: Math.round(this.MediaEngineStore?.getOutputVolume?.() ?? 100),
            input_volume: Math.round(this.MediaEngineStore?.getInputVolume?.() ?? 100),
            ping: {
                state: this.RTCConnectionStore?.getState?.() ?? "",
                hostname: this.RTCConnectionStore?.getHostname?.() ?? "",
                last: lastPing,
                avg: avgPing,
                history: pingHistory
            },
            members
        };
        if (includeGuilds) payload.guilds = this.buildGuildsPayload();
        return payload;
    }

    sendState(includeGuilds = false) {
        this.sendJson(this.buildStatePayload(includeGuilds));
    }

    schedulePush(includeGuilds = false) {
        if (this.pushTimer) return;
        this.pushTimer = window.setTimeout(() => {
            this.pushTimer = null;
            this.sendState(includeGuilds);
        }, 32);
    }

    async fetchDiscordDesktopSources(types) {
        try {
            const nativeCapture = window.DiscordNative?.desktopCapture?.getDesktopCaptureSources;
            if (typeof nativeCapture === "function") {
                const list = await nativeCapture({ types, thumbnailSize: { width: 1, height: 1 } });
                if (Array.isArray(list) && list.length > 0) return list;
            }
        } catch {}
        try {
            const engine = this.MediaEngineStore?.getMediaEngine?.();
            if (typeof engine?.getDesktopSources === "function") {
                const list = await engine.getDesktopSources(types);
                if (Array.isArray(list) && list.length > 0) return list;
            }
        } catch {}
        return [];
    }

    async sendDesktopSources() {
        const raw = await this.fetchDiscordDesktopSources(["screen", "window"]);
        const sources = raw.map((s) => ({
            id: String(s.id ?? ""),
            name: String(s.name ?? ""),
            is_monitor: String(s.id ?? "").startsWith("screen:")
        })).filter((s) => s.id && s.name);
        this.sendJson({ type: "sources", sources });
    }

    async resolveDesktopSource(msg) {
        const types = msg.is_monitor ? ["screen"] : ["window"];
        const sources = await this.fetchDiscordDesktopSources(types);
        if (sources.length > 0) {
            if (msg.source_id) {
                const exact = sources.find((s) => s.id === msg.source_id);
                if (exact) return { id: String(exact.id), name: String(exact.name ?? msg.title ?? "") };
            }
            if (msg.is_monitor) {
                const m = String(msg.source_id ?? "").match(/^screen:(\d+)/);
                const idx = m ? Number(m[1]) : 0;
                const picked = sources[Math.min(idx, sources.length - 1)] ?? sources[0];
                if (picked?.id) return { id: String(picked.id), name: String(picked.name ?? msg.title ?? "") };
            } else {
                const hm = String(msg.source_id ?? "").match(/^window:(\d+):/);
                if (hm) {
                    const prefix = `window:${hm[1]}:`;
                    const byHwnd = sources.find((s) => String(s.id ?? "").startsWith(prefix));
                    if (byHwnd) return { id: String(byHwnd.id), name: String(byHwnd.name ?? msg.title ?? "") };
                }
                const needle = String(msg.title ?? "").toLowerCase().trim();
                if (needle.length >= 2) {
                    const exactName = sources.find((s) => String(s.name ?? "").toLowerCase() === needle);
                    if (exactName) return { id: String(exactName.id), name: String(exactName.name ?? msg.title ?? "") };
                    const byName = sources.find((s) => String(s.name ?? "").toLowerCase().includes(needle.slice(0, 24)));
                    if (byName) return { id: String(byName.id), name: String(byName.name ?? msg.title ?? "") };
                }
            }
        }
        return msg.source_id ? { id: String(msg.source_id), name: String(msg.title ?? "") } : null;
    }

    applyGoLiveSourceSettings(sid, resolution, fps, includeSound) {
        const goLiveSettings = {
            context: "stream",
            qualityOptions: { preset: 3, resolution, frameRate: fps },
            desktopSettings: { sourceId: sid, sound: includeSound }
        };
        try {
            if (typeof this.MediaEngineActions?.setGoLiveSource === "function") {
                this.MediaEngineActions.setGoLiveSource(goLiveSettings);
                return;
            }
        } catch {}
        this.FluxDispatcher?.dispatch?.({ type: "MEDIA_ENGINE_SET_GO_LIVE_SOURCE", settings: goLiveSettings });
    }

    async startStreamZeroFlicker(msg) {
        try {
            const chId = this.SelectedChannelStore?.getVoiceChannelId?.();
            if (!chId) {
                this.sendJson({ type: "stream_result", ok: false, action: "start", message: "Сначала подключитесь к голосовому каналу" });
                return;
            }
            const ch = this.ChannelStore?.getChannel?.(chId);
            const guildId = ch?.guild_id ?? null;
            const includeSound = msg.audio !== false;
            const resolution = Number(msg.resolution ?? 1080);
            const fps = Number(msg.fps ?? 60);

            const resolved = await this.resolveDesktopSource(msg);
            const sid = resolved?.id ?? (msg.is_monitor ? "screen:0:0" : null);
            const sourceName = resolved?.name || String(msg.title ?? "Экран");

            if (!sid && !(msg.pid && Number(msg.pid) > 0)) {
                this.sendJson({ type: "stream_result", ok: false, action: "start", message: "Окно не найдено среди источников Discord" });
                return;
            }

            this.lastTargetName = sourceName;
            this.lastTargetId = sid ?? "";

            this.FluxDispatcher?.dispatch?.({
                type: "STREAM_UPDATE_SETTINGS",
                preset: 3,
                resolution,
                frameRate: fps,
                soundshareEnabled: includeSound
            });

            const startPayload = {
                type: "STREAM_START",
                streamType: guildId ? "guild" : "call",
                guildId,
                channelId: chId,
                appContext: "APP",
                sound: includeSound,
                audioSourceId: null,
                previewDisabled: false
            };
            if (sid) {
                startPayload.pid = null;
                startPayload.sourceId = sid;
                startPayload.sourceName = sourceName;
            } else {
                startPayload.pid = Number(msg.pid);
                startPayload.sourceId = null;
            }

            this.FluxDispatcher?.dispatch?.(startPayload);

            if (sid) {
                this.applyGoLiveSourceSettings(sid, resolution, fps, includeSound);
                window.setTimeout(() => {
                    if (this.ApplicationStreamingStore?.getCurrentUserActiveStream?.()) {
                        this.applyGoLiveSourceSettings(sid, resolution, fps, includeSound);
                    }
                    this.sendState(false);
                }, 400);
            }

            this.sendJson({ type: "stream_result", ok: true, action: "start", source_id: sid ?? "", message: "Демонстрация запущена: " + sourceName });
            this.schedulePush(false);
        } catch (err) {
            this.sendJson({ type: "stream_result", ok: false, action: "start", message: "Ошибка запуска: " + String(err?.message ?? err) });
        }
    }

    stopStreamZeroFlicker() {
        try {
            const st = this.ApplicationStreamingStore?.getCurrentUserActiveStream?.();
            if (!st) {
                this.sendJson({ type: "stream_result", ok: false, action: "stop", message: "Активная демонстрация не найдена" });
                return;
            }
            const key = `${st.streamType}:${st.guildId ?? ""}:${st.channelId}:${st.ownerId}`;
            this.FluxDispatcher?.dispatch?.({ type: "STREAM_CLOSE", streamKey: key, canShowFeedback: false });
            this.FluxDispatcher?.dispatch?.({ type: "STREAM_STOP", streamKey: key, appContext: "APP" });
            this.lastTargetName = "";
            this.lastTargetId = "";
            this.sendJson({ type: "stream_result", ok: true, action: "stop", message: "Демонстрация остановлена" });
            this.schedulePush(false);
        } catch (err) {
            this.sendJson({ type: "stream_result", ok: false, action: "stop", message: "Ошибка остановки: " + String(err?.message ?? err) });
        }
    }

    handleCommand(raw) {
        let msg;
        try { msg = JSON.parse(raw); } catch { return; }

        switch (msg.cmd) {
            case "toggle_mute": this.VoiceActions?.toggleSelfMute?.(); break;
            case "toggle_deaf": this.VoiceActions?.toggleSelfDeaf?.(); break;
            case "set_output_volume": this.AudioSettingsActions?.setOutputVolume?.(Number(msg.value) || 100); break;
            case "set_input_volume": this.AudioSettingsActions?.setInputVolume?.(Number(msg.value) || 100); break;
            case "set_user_volume":
                if (msg.user_id) {
                    this.AudioSettingsActions?.setLocalVolume?.(msg.user_id, Number(msg.volume) ?? 100);
                    const isMuted = !!this.MediaEngineStore?.isLocalMute?.(msg.user_id);
                    if (typeof msg.mute === "boolean" && msg.mute !== isMuted) {
                        this.AudioSettingsActions?.toggleLocalMute?.(msg.user_id);
                    }
                }
                break;
            case "select_channel": this.ChannelActions?.selectVoiceChannel?.(msg.channel_id ?? null); break;
            case "request_guilds": this.sendState(true); break;
            case "request_sources": void this.sendDesktopSources(); return;
            case "start_stream": void this.startStreamZeroFlicker(msg); return;
            case "stop_stream": this.stopStreamZeroFlicker(); return;
            case "set_status":
                if (typeof msg.status === "string") {
                    const st = msg.status;
                    if (st === "online" || st === "idle" || st === "dnd" || st === "invisible") {
                        const creator = this.UserSettingsActionCreators?.PreloadedUserSettingsActionCreators;
                        if (typeof creator?.updateAsync === "function") {
                            creator.updateAsync("status", (s) => {
                                s.status = { value: st };
                                s.statusExpiresAtMs = "0";
                                s.statusCreatedAtMs = { value: String(Date.now()) };
                            }, 0).then(() => this.schedulePush(false)).catch(() => {});
                        } else if (typeof this.RestAPI?.patch === "function") {
                            this.RestAPI.patch({ url: "/users/@me/settings", body: { status: st } }).then(() => this.schedulePush(false)).catch(() => {});
                        }
                    }
                }
                return;
        }
        this.schedulePush(false);
    }

    connect() {
        if (!this.active) return;
        try {
            this.ws = new WebSocket("ws://127.0.0.1:17492");
            this.ws.onopen = () => {
                this.sendState(true);
                void this.sendDesktopSources();
            };
            this.ws.onmessage = (ev) => this.handleCommand(String(ev.data));
            this.ws.onclose = () => {
                this.ws = null;
                if (this.active) this.reconnectTimer = window.setTimeout(() => this.connect(), 3000);
            };
            this.ws.onerror = () => this.ws?.close();
        } catch {
            if (this.active) this.reconnectTimer = window.setTimeout(() => this.connect(), 3000);
        }
    }

    start() {
        this.initModules();
        this.active = true;
        const evts = [
            "VOICE_STATE_UPDATES", "SPEAKING", "AUDIO_TOGGLE_SELF_MUTE",
            "AUDIO_TOGGLE_SELF_DEAF", "AUDIO_SET_LOCAL_VOLUME", "AUDIO_TOGGLE_LOCAL_MUTE",
            "RTC_CONNECTION_STATE", "STREAM_CREATE", "STREAM_DELETE",
            "STREAM_CLOSE", "STREAM_STOP", "MEDIA_ENGINE_SET_GO_LIVE_SOURCE",
            "PRESENCE_UPDATES", "USER_SETTINGS_PROTO_UPDATE"
        ];
        for (const e of evts) this.FluxDispatcher?.subscribe?.(e, this.onVoiceEvent);
        this.FluxDispatcher?.subscribe?.("CHANNEL_UPDATES", this.onGuildEvent);
        this.pingTimer = window.setInterval(() => {
            if (this.SelectedChannelStore?.getVoiceChannelId?.()) this.sendState(false);
        }, 2500);
        this.connect();
    }

    stop() {
        this.active = false;
        const evts = [
            "VOICE_STATE_UPDATES", "SPEAKING", "AUDIO_TOGGLE_SELF_MUTE",
            "AUDIO_TOGGLE_SELF_DEAF", "AUDIO_SET_LOCAL_VOLUME", "AUDIO_TOGGLE_LOCAL_MUTE",
            "RTC_CONNECTION_STATE", "STREAM_CREATE", "STREAM_DELETE",
            "STREAM_CLOSE", "STREAM_STOP", "MEDIA_ENGINE_SET_GO_LIVE_SOURCE",
            "PRESENCE_UPDATES", "USER_SETTINGS_PROTO_UPDATE"
        ];
        for (const e of evts) this.FluxDispatcher?.unsubscribe?.(e, this.onVoiceEvent);
        this.FluxDispatcher?.unsubscribe?.("CHANNEL_UPDATES", this.onGuildEvent);
        if (this.reconnectTimer) clearTimeout(this.reconnectTimer);
        if (this.pushTimer) clearTimeout(this.pushTimer);
        if (this.pingTimer) clearInterval(this.pingTimer);
        this.ws?.close();
        this.ws = null;
    }
};
