/**
 * Vencord Userplugin: Overgrid Discord Bridge
 * Connects strictly locally to Overgrid's native C++23 plugin on ws://127.0.0.1:17492.
 * Uses pure FluxDispatcher actions (STREAM_UPDATE_SETTINGS / STREAM_START / STREAM_STOP /
 * MEDIA_ENGINE_SET_GO_LIVE_SOURCE) — resilient to Discord webpack mangling!
 * Enables <10ms ZERO-FLICKER, ZERO-FOCUS 1-click Screen Share of ANY monitor, application,
 * or individual window (even when Discord is minimized to tray!).
 */
import definePlugin from "@utils/types";
import { findByPropsLazy, findStoreLazy } from "@webpack";
import { FluxDispatcher, SelectedChannelStore, UserStore, GuildStore, ChannelStore, PresenceStore, SelfPresenceStore, UserSettingsProtoStore, UserSettingsActionCreators, RestAPI } from "@webpack/common";

const VoiceStateStore = findStoreLazy("VoiceStateStore");
const RTCConnectionStore = findStoreLazy("RTCConnectionStore");
const MediaEngineStore = findStoreLazy("MediaEngineStore");
const SpeakingStore = findStoreLazy("SpeakingStore");
const ApplicationStreamingStore = findStoreLazy("ApplicationStreamingStore");
const VoiceActions = findByPropsLazy("toggleSelfMute", "toggleSelfDeaf");
const ChannelActions = findByPropsLazy("selectVoiceChannel");
const AudioSettingsActions = findByPropsLazy("setLocalVolume", "toggleLocalMute");
const MediaEngineActions = findByPropsLazy("setGoLiveSource");

let ws: WebSocket | null = null;
let reconnectTimer: number | null = null;
let pushTimer: number | null = null;
let pingTimer: number | null = null;
let active = false;
let lastTargetName = "";
let lastTargetId = "";

function sendJson(obj: any) {
    if (!ws || ws.readyState !== WebSocket.OPEN) return;
    try {
        ws.send(JSON.stringify(obj));
    } catch {}
}

function buildGuildsPayload() {
    const guilds: any[] = [];
    const allGuilds = Object.values(GuildStore.getGuilds?.() ?? {});
    for (const g of allGuilds as any[]) {
        const rawChannels = ChannelStore.getMutableGuildChannelsForGuild?.(g.id) ?? {};
        const catPos = new Map<string, number>();
        for (const ch of Object.values(rawChannels) as any[]) {
            if (ch && ch.type === 4) catPos.set(ch.id, ch.position ?? 0);
        }
        const voiceChannels: any[] = [];
        for (const ch of Object.values(rawChannels) as any[]) {
            if (ch && (ch.type === 2 || ch.type === 13)) {
                const states = VoiceStateStore.getVoiceStatesForChannel?.(ch.id) ?? {};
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
            const iconUrl = g.icon
                ? `https://cdn.discordapp.com/icons/${g.id}/${g.icon}.png?size=64`
                : "";
            guilds.push({
                id: g.id,
                name: g.name,
                icon_url: iconUrl,
                channels: voiceChannels
            });
        }
    }
    return guilds;
}

function getActiveGoLiveSourceId(): string {
    try {
        const src = MediaEngineStore.getGoLiveSource?.();
        if (src?.desktopSource?.id) return String(src.desktopSource.id);
    } catch {}
    return lastTargetId;
}

function buildStatePayload(includeGuilds = false) {
    const me = UserStore.getCurrentUser?.();
    const channelId = SelectedChannelStore.getVoiceChannelId?.() ?? "";
    const channel = channelId ? ChannelStore.getChannel?.(channelId) : null;
    const guildId = channel?.guild_id ?? "";
    const guild = guildId ? GuildStore.getGuild?.(guildId) : null;

    const members: any[] = [];
    if (channelId) {
        const states = VoiceStateStore.getVoiceStatesForChannel?.(channelId) ?? {};
        for (const vs of Object.values(states) as any[]) {
            const u = UserStore.getUser?.(vs.userId);
            if (!u) continue;
            const avatarUrl = u.avatar
                ? `https://cdn.discordapp.com/avatars/${u.id}/${u.avatar}.png?size=64`
                : "";
            members.push({
                user_id: u.id,
                username: u.username ?? "",
                display_name: u.globalName ?? u.username ?? "",
                avatar_url: avatarUrl,
                is_self: me?.id === u.id,
                speaking: !!SpeakingStore.isSpeaking?.(u.id),
                self_mute: !!vs.selfMute,
                self_deaf: !!vs.selfDeaf,
                server_mute: !!vs.mute,
                server_deaf: !!vs.deaf,
                streaming: !!vs.selfStream,
                video: !!vs.selfVideo,
                local_mute: !!MediaEngineStore.isLocalMute?.(u.id),
                local_volume: Math.round(MediaEngineStore.getLocalVolume?.(u.id) ?? 100)
            });
        }
    }

    const rawPings = RTCConnectionStore.getPings?.() ?? [];
    const pingHistory = rawPings.slice(-24).map((p: any) => Math.round(typeof p === "number" ? p : p?.value ?? 0));
    const lastPing = Math.round(RTCConnectionStore.getLastPing?.() ?? (pingHistory.at(-1) ?? 0));
    const avgPing = Math.round(RTCConnectionStore.getAveragePing?.() ?? lastPing);
    const activeStream = ApplicationStreamingStore.getCurrentUserActiveStream?.();
    if (!activeStream) {
        lastTargetName = "";
        lastTargetId = "";
    }

    const selfAvatarUrl = me?.avatar
        ? `https://cdn.discordapp.com/avatars/${me.id}/${me.avatar}.png?size=64`
        : "";
    let selfStatus = "online";
    try {
        const st = UserSettingsProtoStore?.settings?.status?.status?.value
            ?? SelfPresenceStore?.getStatus?.()
            ?? PresenceStore?.getStatus?.(me?.id);
        if (st === "online" || st === "idle" || st === "dnd" || st === "invisible") {
            selfStatus = st;
        }
    } catch {}

    const payload: any = {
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
        self_mute: !!MediaEngineStore.isSelfMute?.(),
        self_deaf: !!MediaEngineStore.isSelfDeaf?.(),
        streaming: !!activeStream,
        streaming_target: activeStream ? (lastTargetName || "Go Live") : "",
        streaming_source_id: activeStream ? getActiveGoLiveSourceId() : "",
        output_volume: Math.round(MediaEngineStore.getOutputVolume?.() ?? 100),
        input_volume: Math.round(MediaEngineStore.getInputVolume?.() ?? 100),
        ping: {
            state: RTCConnectionStore.getState?.() ?? "",
            hostname: RTCConnectionStore.getHostname?.() ?? "",
            last: lastPing,
            avg: avgPing,
            history: pingHistory
        },
        members
    };
    if (includeGuilds) payload.guilds = buildGuildsPayload();
    return payload;
}

function sendState(includeGuilds = false) {
    sendJson(buildStatePayload(includeGuilds));
}

function schedulePush(includeGuilds = false) {
    if (pushTimer) return;
    pushTimer = window.setTimeout(() => {
        pushTimer = null;
        sendState(includeGuilds);
    }, 32);
}

async function fetchDiscordDesktopSources(types: string[]): Promise<any[]> {
    try {
        const nativeCapture = (window as any).DiscordNative?.desktopCapture?.getDesktopCaptureSources;
        if (typeof nativeCapture === "function") {
            const list = await nativeCapture({ types, thumbnailSize: { width: 1, height: 1 } });
            if (Array.isArray(list) && list.length > 0) return list;
        }
    } catch {}
    try {
        const engine = MediaEngineStore.getMediaEngine?.();
        if (typeof engine?.getDesktopSources === "function") {
            const list = await engine.getDesktopSources(types);
            if (Array.isArray(list) && list.length > 0) return list;
        }
    } catch {}
    return [];
}

async function sendDesktopSources() {
    const raw = await fetchDiscordDesktopSources(["screen", "window"]);
    const sources = raw.map((s: any) => ({
        id: String(s.id ?? ""),
        name: String(s.name ?? ""),
        is_monitor: String(s.id ?? "").startsWith("screen:")
    })).filter((s: any) => s.id && s.name);
    sendJson({ type: "sources", sources });
}

async function resolveDesktopSource(msg: any): Promise<{ id: string; name: string } | null> {
    const types = msg.is_monitor ? ["screen"] : ["window"];
    const sources = await fetchDiscordDesktopSources(types);
    if (sources.length > 0) {
        if (msg.source_id) {
            const exact = sources.find((s: any) => s.id === msg.source_id);
            if (exact) return { id: String(exact.id), name: String(exact.name ?? msg.title ?? "") };
        }
        if (msg.is_monitor) {
            const m = String(msg.source_id ?? "").match(/^screen:(\d+)/);
            const idx = m ? Number(m[1]) : 0;
            const picked = sources[Math.min(idx, sources.length - 1)] ?? sources[0];
            if (picked?.id) return { id: String(picked.id), name: String(picked.name ?? msg.title ?? "") };
        } else {
            // Match by exact Win32 HWND prefix "window:<hwnd>:" first
            const hm = String(msg.source_id ?? "").match(/^window:(\d+):/);
            if (hm) {
                const prefix = `window:${hm[1]}:`;
                const byHwnd = sources.find((s: any) => String(s.id ?? "").startsWith(prefix));
                if (byHwnd) return { id: String(byHwnd.id), name: String(byHwnd.name ?? msg.title ?? "") };
            }
            const needle = String(msg.title ?? "").toLowerCase().trim();
            if (needle.length >= 2) {
                const exactName = sources.find((s: any) => String(s.name ?? "").toLowerCase() === needle);
                if (exactName) return { id: String(exactName.id), name: String(exactName.name ?? msg.title ?? "") };
                const shortNeedle = needle.slice(0, 24);
                const byName = sources.find((s: any) => String(s.name ?? "").toLowerCase().includes(shortNeedle));
                if (byName) return { id: String(byName.id), name: String(byName.name ?? msg.title ?? "") };
            }
        }
    }
    if (msg.source_id) {
        return { id: String(msg.source_id), name: String(msg.title ?? "") };
    }
    return null;
}

function applyGoLiveSourceSettings(sid: string, resolution: number, fps: number, includeSound: boolean) {
    const goLiveSettings: any = {
        context: "stream",
        qualityOptions: {
            preset: 3, // PRESET_CUSTOM
            resolution,
            frameRate: fps
        },
        desktopSettings: {
            sourceId: sid,
            sound: includeSound
        }
    };
    try {
        if (typeof MediaEngineActions?.setGoLiveSource === "function") {
            MediaEngineActions.setGoLiveSource(goLiveSettings);
            return;
        }
    } catch {}
    FluxDispatcher.dispatch({
        type: "MEDIA_ENGINE_SET_GO_LIVE_SOURCE",
        settings: goLiveSettings
    });
}

async function startStreamZeroFlicker(msg: any) {
    try {
        const chId = SelectedChannelStore.getVoiceChannelId?.();
        if (!chId) {
            sendJson({ type: "stream_result", ok: false, action: "start", message: "Сначала подключитесь к голосовому каналу" });
            return;
        }

        const ch = ChannelStore.getChannel?.(chId);
        const guildId = ch?.guild_id ?? null;
        const includeSound = msg.audio !== false;
        const resolution = Number(msg.resolution ?? 1080);
        const fps = Number(msg.fps ?? 60);

        const resolved = await resolveDesktopSource(msg);
        const sid = resolved?.id ?? (msg.is_monitor ? "screen:0:0" : null);
        const sourceName = resolved?.name || String(msg.title ?? "Экран");

        if (!sid && !(msg.pid && Number(msg.pid) > 0)) {
            sendJson({ type: "stream_result", ok: false, action: "start", message: "Окно не найдено среди источников захвата Discord" });
            return;
        }

        lastTargetName = sourceName;
        lastTargetId = sid ?? "";

        // 1. Apply requested stream resolution, FPS & audio settings
        FluxDispatcher.dispatch({
            type: "STREAM_UPDATE_SETTINGS",
            preset: 3, // PRESET_CUSTOM
            resolution,
            frameRate: fps,
            soundshareEnabled: includeSound
        });

        // 2. Dispatch STREAM_START directly (XOR rule: EITHER sourceId with pid:null OR pid with sourceId:null!)
        //    Using sourceId with pid:null puts Discord into verbatim-source WGC mode -> works for ANY window or monitor!
        const startPayload: any = {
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

        FluxDispatcher.dispatch(startPayload);

        // 3. Explicitly sync Go Live source + quality in MediaEngine (and re-sync once RTC stream creates)
        if (sid) {
            applyGoLiveSourceSettings(sid, resolution, fps, includeSound);
            window.setTimeout(() => {
                if (ApplicationStreamingStore.getCurrentUserActiveStream?.()) {
                    applyGoLiveSourceSettings(sid, resolution, fps, includeSound);
                }
                sendState(false);
            }, 400);
        }

        sendJson({
            type: "stream_result",
            ok: true,
            action: "start",
            source_id: sid ?? "",
            message: "Демонстрация запущена: " + sourceName
        });
        schedulePush(false);
    } catch (err: any) {
        sendJson({ type: "stream_result", ok: false, action: "start", message: "Ошибка запуска стрима: " + String(err?.message ?? err) });
    }
}

function stopStreamZeroFlicker() {
    try {
        const st = ApplicationStreamingStore.getCurrentUserActiveStream?.();
        if (!st) {
            sendJson({ type: "stream_result", ok: false, action: "stop", message: "Активная демонстрация не найдена" });
            return;
        }
        const key = `${st.streamType}:${st.guildId ?? ""}:${st.channelId}:${st.ownerId}`;
        FluxDispatcher.dispatch({
            type: "STREAM_CLOSE",
            streamKey: key,
            canShowFeedback: false
        });
        FluxDispatcher.dispatch({
            type: "STREAM_STOP",
            streamKey: key,
            appContext: "APP"
        });
        lastTargetName = "";
        lastTargetId = "";
        sendJson({ type: "stream_result", ok: true, action: "stop", message: "Демонстрация остановлена" });
        schedulePush(false);
    } catch (err: any) {
        sendJson({ type: "stream_result", ok: false, action: "stop", message: "Ошибка остановки: " + String(err?.message ?? err) });
    }
}

async function setUserStatus(status: string) {
    if (status !== "online" && status !== "idle" && status !== "dnd" && status !== "invisible") return;
    try {
        const creator = UserSettingsActionCreators?.PreloadedUserSettingsActionCreators;
        if (typeof creator?.updateAsync === "function") {
            await creator.updateAsync("status", (s: any) => {
                s.status = { value: status };
                s.statusExpiresAtMs = "0";
                s.statusCreatedAtMs = { value: String(Date.now()) };
            }, 0);
            schedulePush(false);
            return;
        }
    } catch {}
    try {
        if (typeof RestAPI?.patch === "function") {
            await RestAPI.patch({ url: "/users/@me/settings", body: { status } });
            schedulePush(false);
        }
    } catch {}
}

function handleCommand(raw: string) {
    let msg: any;
    try { msg = JSON.parse(raw); } catch { return; }

    switch (msg.cmd) {
        case "toggle_mute":
            VoiceActions?.toggleSelfMute?.();
            break;
        case "toggle_deaf":
            VoiceActions?.toggleSelfDeaf?.();
            break;
        case "set_output_volume":
            AudioSettingsActions?.setOutputVolume?.(Number(msg.value) || 100);
            break;
        case "set_input_volume":
            AudioSettingsActions?.setInputVolume?.(Number(msg.value) || 100);
            break;
        case "set_user_volume":
            if (msg.user_id) {
                AudioSettingsActions?.setLocalVolume?.(msg.user_id, Number(msg.volume) ?? 100);
                const isMuted = !!MediaEngineStore.isLocalMute?.(msg.user_id);
                if (typeof msg.mute === "boolean" && msg.mute !== isMuted) {
                    AudioSettingsActions?.toggleLocalMute?.(msg.user_id);
                }
            }
            break;
        case "select_channel":
            ChannelActions?.selectVoiceChannel?.(msg.channel_id ?? null);
            break;
        case "request_guilds":
            sendState(true);
            break;
        case "request_sources":
            void sendDesktopSources();
            return;
        case "start_stream":
            void startStreamZeroFlicker(msg);
            return;
        case "stop_stream":
            stopStreamZeroFlicker();
            return;
        case "set_status":
            if (typeof msg.status === "string") void setUserStatus(msg.status);
            return;
    }
    schedulePush(false);
}

function connect() {
    if (!active) return;
    try {
        ws = new WebSocket("ws://127.0.0.1:17492");
        ws.onopen = () => {
            sendState(true);
            void sendDesktopSources();
        };
        ws.onmessage = (ev) => handleCommand(String(ev.data));
        ws.onclose = () => {
            ws = null;
            if (active) reconnectTimer = window.setTimeout(connect, 3000);
        };
        ws.onerror = () => ws?.close();
    } catch {
        if (active) reconnectTimer = window.setTimeout(connect, 3000);
    }
}

const onVoiceEvent = () => schedulePush(false);
const onGuildEvent = () => schedulePush(true);

export default definePlugin({
    name: "OvergridBridge",
    description: "Zero-flicker loopback bridge for Overgrid Native Discord Overlay Widget (ws://127.0.0.1:17492)",
    authors: [{ name: "DiscordOverlay", id: 0n }],
    start() {
        active = true;
        FluxDispatcher.subscribe("VOICE_STATE_UPDATES", onVoiceEvent);
        FluxDispatcher.subscribe("SPEAKING", onVoiceEvent);
        FluxDispatcher.subscribe("AUDIO_TOGGLE_SELF_MUTE", onVoiceEvent);
        FluxDispatcher.subscribe("AUDIO_TOGGLE_SELF_DEAF", onVoiceEvent);
        FluxDispatcher.subscribe("AUDIO_SET_LOCAL_VOLUME", onVoiceEvent);
        FluxDispatcher.subscribe("AUDIO_TOGGLE_LOCAL_MUTE", onVoiceEvent);
        FluxDispatcher.subscribe("RTC_CONNECTION_STATE", onVoiceEvent);
        FluxDispatcher.subscribe("STREAM_CREATE", onVoiceEvent);
        FluxDispatcher.subscribe("STREAM_DELETE", onVoiceEvent);
        FluxDispatcher.subscribe("STREAM_CLOSE", onVoiceEvent);
        FluxDispatcher.subscribe("STREAM_STOP", onVoiceEvent);
        FluxDispatcher.subscribe("MEDIA_ENGINE_SET_GO_LIVE_SOURCE", onVoiceEvent);
        FluxDispatcher.subscribe("PRESENCE_UPDATES", onVoiceEvent);
        FluxDispatcher.subscribe("USER_SETTINGS_PROTO_UPDATE", onVoiceEvent);
        FluxDispatcher.subscribe("CHANNEL_UPDATES", onGuildEvent);
        UserSettingsProtoStore?.addChangeListener?.(onVoiceEvent);
        SelfPresenceStore?.addChangeListener?.(onVoiceEvent);
        pingTimer = window.setInterval(() => {
            if (SelectedChannelStore.getVoiceChannelId?.()) sendState(false);
        }, 2500);
        connect();
    },
    stop() {
        active = false;
        FluxDispatcher.unsubscribe("VOICE_STATE_UPDATES", onVoiceEvent);
        FluxDispatcher.unsubscribe("SPEAKING", onVoiceEvent);
        FluxDispatcher.unsubscribe("AUDIO_TOGGLE_SELF_MUTE", onVoiceEvent);
        FluxDispatcher.unsubscribe("AUDIO_TOGGLE_SELF_DEAF", onVoiceEvent);
        FluxDispatcher.unsubscribe("AUDIO_SET_LOCAL_VOLUME", onVoiceEvent);
        FluxDispatcher.unsubscribe("AUDIO_TOGGLE_LOCAL_MUTE", onVoiceEvent);
        FluxDispatcher.unsubscribe("RTC_CONNECTION_STATE", onVoiceEvent);
        FluxDispatcher.unsubscribe("STREAM_CREATE", onVoiceEvent);
        FluxDispatcher.unsubscribe("STREAM_DELETE", onVoiceEvent);
        FluxDispatcher.unsubscribe("STREAM_CLOSE", onVoiceEvent);
        FluxDispatcher.unsubscribe("STREAM_STOP", onVoiceEvent);
        FluxDispatcher.unsubscribe("MEDIA_ENGINE_SET_GO_LIVE_SOURCE", onVoiceEvent);
        FluxDispatcher.unsubscribe("PRESENCE_UPDATES", onVoiceEvent);
        FluxDispatcher.unsubscribe("USER_SETTINGS_PROTO_UPDATE", onVoiceEvent);
        FluxDispatcher.unsubscribe("CHANNEL_UPDATES", onGuildEvent);
        UserSettingsProtoStore?.removeChangeListener?.(onVoiceEvent);
        SelfPresenceStore?.removeChangeListener?.(onVoiceEvent);
        if (reconnectTimer) clearTimeout(reconnectTimer);
        if (pushTimer) clearTimeout(pushTimer);
        if (pingTimer) clearInterval(pingTimer);
        ws?.close();
        ws = null;
    }
});
