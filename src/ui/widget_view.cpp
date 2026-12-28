#include "ui/widget_view.hpp"
#include "capture/uia_screenshare.hpp"
#include "core/utf8.hpp"
#include "ui/icons.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ogd {

WidgetView::WidgetView(const OvergridHostApi* api, DiscordHub& hub, BubbleWindow& bubble)
    : api_(api), hub_(hub), bubble_(bubble) {}

void WidgetView::on_tile_created(const char* tile_id) {
    if (tile_id && *tile_id) {
        std::lock_guard lk(tiles_mu_);
        if (tiles_.find(std::string_view(tile_id)) == tiles_.end()) {
            tiles_.emplace(tile_id, TileUiState{});
        }
    }
}

void WidgetView::on_tile_destroyed(const char* tile_id) {
    if (tile_id && *tile_id) {
        {
            std::lock_guard lk(tiles_mu_);
            auto it = tiles_.find(std::string_view(tile_id));
            if (it != tiles_.end()) tiles_.erase(it);
        }
        if (bubble_.is_open() && bubble_.active_tile_id() == tile_id) {
            bubble_.hide(true);
        }
    }
}

void WidgetView::on_tile_visibility_changed(const char* tile_id, OvergridTileVisibility vis) {
    if (vis == OVERGRID_VIS_HIDDEN || vis == OVERGRID_VIS_PARKED_BOARD) {
        if (tile_id && *tile_id) {
            std::lock_guard lk(tiles_mu_);
            if (auto it = tiles_.find(std::string_view(tile_id)); it != tiles_.end()) {
                it->second.hovered = HitZone::None;
                it->second.pressed = HitZone::None;
                it->second.pointer_dirty = false;
            }
        }
        if (tile_id && bubble_.is_open() && bubble_.active_tile_id() == tile_id) {
            bubble_.hide(true);
        }
    }
}

void WidgetView::invalidate_tile(const char* tile_id) {
    if (!api_) return;
    if (tile_id && *tile_id && api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->invalidate_tile) {
        api_->invalidate_tile(api_->host_handle, tile_id);
        return;
    }
    if (api_->request_redraw) {
        api_->request_redraw(api_->host_handle);
    }
}

void WidgetView::invalidate_all_tiles() {
    if (!api_) return;
    if (api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->invalidate_tile) {
        std::vector<std::string> snapshot;
        {
            std::lock_guard lk(tiles_mu_);
            snapshot.reserve(tiles_.size());
            for (const auto& kv : tiles_) {
                snapshot.push_back(kv.first);
            }
        }
        if (!snapshot.empty()) {
            for (const auto& id : snapshot) {
                api_->invalidate_tile(api_->host_handle, id.c_str());
            }
            return;
        }
    }
    if (api_->request_redraw) {
        api_->request_redraw(api_->host_handle);
    }
}

WidgetView::Layout WidgetView::compute_layout(float w, float h, const DiscordSnapshot& snap) const {
    Layout l{};
    const float pad = 8.0f;
    const float row1_h = std::clamp(h * 0.38f, 24.0f, 34.0f);
    const float row2_y = pad + row1_h + 4.0f;
    const float row2_h = std::max(26.0f, h - row2_y - pad);

    // Row 1: [Channel name ...... ] [Avatars] [Ping]
    float ping_w = 54.0f;
    float av_w = (!snap.members.empty() && w >= 220.0f) ? 58.0f : 0.0f;

    l.header_ping = { w - pad - ping_w, pad, ping_w, row1_h };
    if (av_w > 0.0f) {
        l.header_avatars = { l.header_ping.x - 4.0f - av_w, pad, av_w, row1_h };
    }
    float ch_right = (av_w > 0.0f ? l.header_avatars.x : l.header_ping.x) - 4.0f;
    l.header_channel = { pad, pad, std::max(40.0f, ch_right - pad), row1_h };

    // Row 2: 6 compact buttons (+ 7th Disconnect button when in voice)
    l.show_disconnect = snap.in_voice;
    int btn_count = l.show_disconnect ? 7 : 6;
    float gap = 5.0f;
    float avail_w = std::max(60.0f, w - pad * 2.0f - gap * (btn_count - 1));
    float bw = avail_w / static_cast<float>(btn_count);

    float bx = pad;
    l.btn_mic      = { bx, row2_y, bw, row2_h }; bx += bw + gap;
    l.btn_deaf     = { bx, row2_y, bw, row2_h }; bx += bw + gap;
    l.btn_stream   = { bx, row2_y, bw, row2_h }; bx += bw + gap;
    l.btn_volume   = { bx, row2_y, bw, row2_h }; bx += bw + gap;
    l.btn_members  = { bx, row2_y, bw, row2_h }; bx += bw + gap;
    l.btn_channels = { bx, row2_y, bw, row2_h }; bx += bw + gap;
    if (l.show_disconnect) {
        l.btn_disconnect = { bx, row2_y, bw, row2_h };
    }
    return l;
}

WidgetView::HitZone WidgetView::hit_test(const Layout& l, float x, float y) const {
    if (l.btn_mic.contains(x, y))        return HitZone::BtnMic;
    if (l.btn_deaf.contains(x, y))       return HitZone::BtnDeaf;
    if (l.btn_stream.contains(x, y))     return HitZone::BtnStream;
    if (l.btn_volume.contains(x, y))     return HitZone::BtnVolume;
    if (l.btn_members.contains(x, y))    return HitZone::BtnMembers;
    if (l.btn_channels.contains(x, y))   return HitZone::BtnChannels;
    if (l.show_disconnect && l.btn_disconnect.contains(x, y)) return HitZone::BtnDisconnect;
    if (l.header_ping.contains(x, y))    return HitZone::PingPill;
    if (l.header_avatars.w > 0 && l.header_avatars.contains(x, y)) return HitZone::AvatarStack;
    if (l.header_channel.contains(x, y)) return HitZone::ChannelHeader;
    return HitZone::None;
}

void WidgetView::on_render(const char* tile_id, float w, float h, const OvergridDrawApi* d) {
    if (!d || !d->internal_ctx || w < 10.0f || h < 10.0f) return;

    float hx = d->hover_x;
    float hy = d->hover_y;
    HitZone pressed = HitZone::None;
    bool used_pointer_xy = false;

    if (tile_id && *tile_id) {
        std::lock_guard lk(tiles_mu_);
        auto it = tiles_.find(std::string_view(tile_id));
        if (it == tiles_.end()) {
            it = tiles_.emplace(tile_id, TileUiState{}).first;
        }
        TileUiState& st = it->second;
        if (st.pointer_dirty) {
            hx = st.pointer_x;
            hy = st.pointer_y;
            st.pointer_dirty = false;
            used_pointer_xy = true;
        }
        pressed = st.pressed;
    }

    void* ctx = d->internal_ctx;
    const UiPalette& p = palette_cache_.get(d);
    last_palette_ = p;
    auto snap = hub_.snapshot();
    Layout l = compute_layout(w, h, *snap);

    HitZone hovered = hit_test(l, hx, hy);
    if (!used_pointer_xy && tile_id && *tile_id) {
        std::lock_guard lk(tiles_mu_);
        if (auto it = tiles_.find(std::string_view(tile_id)); it != tiles_.end()) {
            it->second.hovered = hovered;
            if (hovered == HitZone::None && d->hover_x <= -9000.0f) {
                it->second.pressed = HitZone::None;
                pressed = HitZone::None;
            }
        }
    }

    if (d->draw_api_version >= 4 && d->set_cursor) {
        d->set_cursor(ctx, hovered != HitZone::None ? OVERGRID_CURSOR_HAND : OVERGRID_CURSOR_ARROW);
    }

    auto draw_text_ellipsis = [&](const char* txt, float x, float y, float tw, float th,
                                  float sz, bool bold, bool mono, int ah, int av, uint32_t col) {
        if (d->draw_api_version >= 4 && d->draw_text_ex) {
            uint32_t flags = (1u << 1) | (mono ? (1u << 2) : 0u); // ellipsis + tabular_numerals
            d->draw_text_ex(ctx, txt, x, y, tw, th, sz, bold ? 1 : 0, mono ? 1 : 0, ah, av, 1, flags, col);
        } else if (d->draw_text) {
            d->draw_text(ctx, txt, x, y, tw, th, sz, bold ? 1 : 0, mono ? 1 : 0, ah == 1 ? 1 : 0, av == 1 ? 1 : 0, col);
        }
    };

    // --- Row 1 Left: Status Dot + Channel Name / Status ---
    {
        bool ch_hov = (hovered == HitZone::ChannelHeader);
        bool ch_prs = ch_hov && (pressed == HitZone::ChannelHeader);
        if (ch_hov) {
            d->fill_rounded_rect(ctx, l.header_channel.x, l.header_channel.y, l.header_channel.w, l.header_channel.h,
                                 7.0f, ch_prs ? p.bg_pressed : p.bg_hover);
        }
        uint32_t dot_col = p.text_muted;
        if (snap->in_voice) dot_col = p.green;
        else if (snap->rpc_connected || snap->bridge_connected) dot_col = p.accent;
        else if (snap->phase == ConnectionPhase::Authorizing || snap->phase == ConnectionPhase::NeedsRpcSetup) dot_col = p.amber;
        else if (snap->phase == ConnectionPhase::Error) dot_col = p.red;

        float dot_cx = l.header_channel.x + 8.0f;
        float dot_cy = l.header_channel.y + l.header_channel.h * 0.5f;
        if (d->fill_circle) {
            d->fill_circle(ctx, dot_cx, dot_cy, 3.8f, dot_col);
        }

        const char* title = snap->in_voice
            ? (snap->channel_name.empty() ? "Голосовой канал" : snap->channel_name.c_str())
            : snap->status_text.c_str();
        draw_text_ellipsis(title, l.header_channel.x + 17.0f, l.header_channel.y,
                           std::max(10.0f, l.header_channel.w - 20.0f), l.header_channel.h,
                           11.5f, true, false, 0, 1, snap->in_voice ? p.text_primary : p.text_secondary);
    }

    // --- Row 1 Middle-Right: Mini Speaking Avatar Stack ---
    if (l.header_avatars.w > 0.0f && !snap->members.empty()) {
        bool av_hov = (hovered == HitZone::AvatarStack);
        if (av_hov) {
            d->fill_rounded_rect(ctx, l.header_avatars.x, l.header_avatars.y, l.header_avatars.w, l.header_avatars.h,
                                 7.0f, (pressed == HitZone::AvatarStack) ? p.bg_pressed : p.bg_hover);
        }
        // Pick top 3 members (speaking first) with zero heap allocation
        const VoiceMember* top3[3]{};
        int show_n = 0;
        for (const auto& m : snap->members) {
            if (m.speaking) {
                top3[show_n++] = &m;
                if (show_n == 3) break;
            }
        }
        if (show_n < 3) {
            for (const auto& m : snap->members) {
                if (!m.speaking) {
                    top3[show_n++] = &m;
                    if (show_n == 3) break;
                }
            }
        }

        float r = 8.5f;
        float cy = l.header_avatars.y + l.header_avatars.h * 0.5f;
        float start_x = l.header_avatars.x + 11.0f;
        float step = 14.0f;
        for (int i = 0; i < show_n; ++i) {
            const VoiceMember* m = top3[i];
            float cx = start_x + i * step;
            auto av = hub_.avatars().get_or_fetch(m->avatar_url);
            if (av && d->draw_bgra_image) {
                d->draw_bgra_image(ctx, av->cache_key, av->bgra.data(), av->width, av->height,
                                   cx - r, cy - r, r * 2.0f, r * 2.0f, r, 1.0f);
            } else if (d->fill_circle) {
                d->fill_circle(ctx, cx, cy, r, p.accent);
                std::string init = utf8_first_char(m->display_name);
                draw_text_ellipsis(init.c_str(), cx - r, cy - r, r * 2.0f, r * 2.0f, 8.5f, true, false, 1, 1, 0xFFFFFFFF);
            }
            if (d->stroke_circle) {
                d->stroke_circle(ctx, cx, cy, r + 0.8f, m->speaking ? 1.8f : 1.0f,
                                 m->speaking ? p.green : p.bg_surface);
            }
        }
        if (snap->members.size() > 3) {
            char more_buf[16];
            std::snprintf(more_buf, sizeof(more_buf), "+%zu", snap->members.size() - 3);
            draw_text_ellipsis(more_buf, start_x + show_n * step - 4.0f, l.header_avatars.y, 20.0f, l.header_avatars.h,
                               9.0f, true, true, 0, 1, p.text_secondary);
        }
    }

    // --- Row 1 Far Right: Ping Pill ---
    {
        bool ping_active = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Ping);
        bool ping_hov = (hovered == HitZone::PingPill);
        bool ping_prs = ping_hov && (pressed == HitZone::PingPill);
        int p_ms = snap->ping.last_ping > 0 ? snap->ping.last_ping : snap->ping.average_ping;
        uint32_t p_col = ping_color(p, p_ms);

        uint32_t pill_bg = ping_active ? p.accent_soft
                         : (ping_prs ? p.bg_pressed : (ping_hov ? p.bg_hover : with_alpha(p.bg_elevated, 0xCC)));
        d->fill_rounded_rect(ctx, l.header_ping.x, l.header_ping.y + 2.0f, l.header_ping.w, l.header_ping.h - 4.0f, 7.0f, pill_bg);
        icons::draw_ping_bars(d, l.header_ping.x + 6.0f, l.header_ping.y + (l.header_ping.h - 10.0f) * 0.5f,
                              10.0f, p_ms, p_col, with_alpha(p.text_muted, 0x60));
        char pbuf[20];
        if (p_ms > 0) std::snprintf(pbuf, sizeof(pbuf), "%dms", p_ms);
        else std::snprintf(pbuf, sizeof(pbuf), "--");
        draw_text_ellipsis(pbuf, l.header_ping.x + 19.0f, l.header_ping.y, l.header_ping.w - 22.0f, l.header_ping.h,
                           9.5f, true, true, 1, 1, p_ms > 0 ? p_col : p.text_muted);
    }

    // --- Row 2: Compact Icon Action Buttons ---
    auto draw_btn_bg = [&](const RectF& r, HitZone zone, uint32_t active_bg, bool is_active) {
        bool is_hov = (hovered == zone);
        bool is_prs = is_hov && (pressed == zone);
        uint32_t bg = is_active ? active_bg : (is_prs ? p.bg_pressed : (is_hov ? p.bg_hover : p.bg_elevated));
        d->fill_rounded_rect(ctx, r.x, r.y, r.w, r.h, 8.0f, bg);
        if (is_active || is_hov) {
            d->stroke_rounded_rect(ctx, r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, 8.0f, 1.0f,
                                   is_active ? with_alpha(active_bg, is_hov ? 0xDD : 0xAA) : p.border_strong);
        }
    };

    float icon_s = std::clamp(std::min(l.btn_mic.w, l.btn_mic.h) * 0.48f, 12.0f, 17.0f);

    // 1. Mic
    {
        bool muted = snap->self_mute || snap->self_deaf;
        draw_btn_bg(l.btn_mic, HitZone::BtnMic, p.red_soft, muted);
        icons::draw_mic(d, l.btn_mic.x + l.btn_mic.w * 0.5f, l.btn_mic.y + l.btn_mic.h * 0.5f,
                        icon_s, muted ? p.red : p.text_primary, muted, p.red);
    }
    // 2. Deafen
    {
        bool deaf = snap->self_deaf;
        draw_btn_bg(l.btn_deaf, HitZone::BtnDeaf, p.red_soft, deaf);
        icons::draw_headphones(d, l.btn_deaf.x + l.btn_deaf.w * 0.5f, l.btn_deaf.y + l.btn_deaf.h * 0.5f,
                               icon_s, deaf ? p.red : p.text_primary, deaf, p.red);
    }
    // 3. Screen Share
    {
        bool live = snap->streaming;
        bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::ScreenShare);
        draw_btn_bg(l.btn_stream, HitZone::BtnStream, live ? p.green_soft : p.accent_soft, live || open);
        icons::draw_screen_share(d, l.btn_stream.x + l.btn_stream.w * 0.5f, l.btn_stream.y + l.btn_stream.h * 0.5f,
                                 icon_s, live ? p.green : (open ? p.accent : p.text_primary), live, p.red);
    }
    // 4. Volume
    {
        bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Volume);
        bool vol_muted = snap->wasapi_muted || (snap->wasapi_available && snap->wasapi_volume <= 0.01f);
        draw_btn_bg(l.btn_volume, HitZone::BtnVolume, vol_muted ? p.red_soft : p.accent_soft, vol_muted || open);
        icons::draw_volume(d, l.btn_volume.x + l.btn_volume.w * 0.5f, l.btn_volume.y + l.btn_volume.h * 0.5f,
                           icon_s, vol_muted ? p.red : (open ? p.accent : p.text_primary),
                           snap->wasapi_available ? snap->wasapi_volume : (snap->output_volume / 100.0f),
                           vol_muted, p.red);
    }
    // 5. Members
    {
        bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Members);
        draw_btn_bg(l.btn_members, HitZone::BtnMembers, p.accent_soft, open);
        float cx = l.btn_members.x + l.btn_members.w * 0.5f;
        float cy = l.btn_members.y + l.btn_members.h * 0.5f;
        if (!snap->members.empty() && l.btn_members.w >= 34.0f) {
            icons::draw_users(d, cx - 6.0f, cy, icon_s * 0.90f, open ? p.accent : p.text_primary);
            char cnt_buf[16];
            std::snprintf(cnt_buf, sizeof(cnt_buf), "%zu", snap->members.size());
            draw_text_ellipsis(cnt_buf, cx + 3.0f, l.btn_members.y,
                               l.btn_members.w * 0.45f, l.btn_members.h, 10.5f, true, true, 0, 1,
                               open ? p.accent : p.text_secondary);
        } else {
            icons::draw_users(d, cx, cy, icon_s, open ? p.accent : p.text_primary);
        }
    }
    // 6. Channels
    {
        bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Channels);
        draw_btn_bg(l.btn_channels, HitZone::BtnChannels, p.accent_soft, open);
        icons::draw_channels(d, l.btn_channels.x + l.btn_channels.w * 0.5f, l.btn_channels.y + l.btn_channels.h * 0.5f,
                             icon_s, open ? p.accent : p.text_primary);
    }
    // 7. Disconnect (only shown when connected to voice)
    if (l.show_disconnect) {
        bool hov = (hovered == HitZone::BtnDisconnect);
        draw_btn_bg(l.btn_disconnect, HitZone::BtnDisconnect, hov ? p.red : p.red_soft, true);
        icons::draw_disconnect(d, l.btn_disconnect.x + l.btn_disconnect.w * 0.5f,
                               l.btn_disconnect.y + l.btn_disconnect.h * 0.5f,
                               icon_s, hov ? 0xFFFFFFFF : p.red);
    }
}

BubbleAnchor WidgetView::make_anchor(const char* tile_id, float local_x, float local_y, float width, float height) const {
    BubbleAnchor a{};
    a.tile_id = tile_id ? tile_id : "";
    a.dpi_scale = 1.0f;

    if (api_ && api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->get_host_env) {
        OvergridHostEnvV4 env{};
        env.struct_size = sizeof(env);
        if (api_->get_host_env(api_->host_handle, &env) && env.dpi_scale > 0.2f) {
            a.dpi_scale = env.dpi_scale;
        }
    }

    // Exact physical screen pixel origin using live cursor position at click time!
    POINT cur{};
    GetCursorPos(&cur);
    int left = cur.x - static_cast<int>(std::round(local_x * a.dpi_scale));
    int top  = cur.y - static_cast<int>(std::round(local_y * a.dpi_scale));
    a.tile_screen_px.left   = left;
    a.tile_screen_px.top    = top;
    a.tile_screen_px.right  = left + static_cast<int>(std::round(width * a.dpi_scale));
    a.tile_screen_px.bottom = top + static_cast<int>(std::round(height * a.dpi_scale));
    return a;
}

void WidgetView::handle_left_click(const char* tile_id, float x, float y, float w, float h) {
    auto snap = hub_.snapshot();
    Layout l = compute_layout(w, h, *snap);
    HitZone z = hit_test(l, x, y);
    if (z == HitZone::None) return;

    BubbleAnchor anchor = make_anchor(tile_id, x, y, w, h);

    switch (z) {
        case HitZone::BtnMic:
            hub_.toggle_mute();
            if (bubble_.is_open()) bubble_.bring_to_front(true);
            break;
        case HitZone::BtnDeaf:
            hub_.toggle_deaf();
            if (bubble_.is_open()) bubble_.bring_to_front(true);
            break;
        case HitZone::BtnStream:
            bubble_.toggle(BubbleKind::ScreenShare, anchor, last_palette_);
            break;
        case HitZone::BtnVolume:
            bubble_.toggle(BubbleKind::Volume, anchor, last_palette_);
            break;
        case HitZone::BtnMembers:
        case HitZone::AvatarStack:
            bubble_.toggle(BubbleKind::Members, anchor, last_palette_);
            break;
        case HitZone::BtnChannels:
            bubble_.toggle(BubbleKind::Channels, anchor, last_palette_);
            break;
        case HitZone::ChannelHeader:
            if (!snap->oauth_logged_in && !snap->bridge_connected) {
                auto cfg = hub_.config().get();
                if (!cfg.rpc_client_id.empty()) {
                    bubble_.hide(true);
                    hub_.start_discord_login(cfg.rpc_client_id, cfg.request_rpc_scopes);
                } else {
                    bubble_.toggle(BubbleKind::Auth, anchor, last_palette_);
                }
            } else {
                bubble_.toggle(BubbleKind::Channels, anchor, last_palette_);
            }
            break;
        case HitZone::PingPill:
            bubble_.toggle(BubbleKind::Ping, anchor, last_palette_);
            break;
        case HitZone::BtnDisconnect:
            bubble_.hide(false);
            hub_.disconnect_voice();
            break;
        default:
            break;
    }
    invalidate_all_tiles();
}

void WidgetView::on_context_menu_select(int item_id, void* user_data) {
    auto* self = static_cast<WidgetView*>(user_data);
    if (!self) return;
    switch (item_id) {
        case 1:
            self->bubble_.open_auth(self->last_ctx_anchor_, self->last_palette_);
            break;
        case 2:
            self->hub_.logout_discord();
            break;
        case 3:
            UiaScreenShare::focus_discord_window();
            break;
        case 4:
            self->hub_.disconnect_voice();
            break;
        default:
            break;
    }
}

void WidgetView::show_tile_context_menu(const char* tile_id, float x, float y, float w, float h) {
    if (!api_ || api_->abi_version < OVERGRID_PLUGIN_ABI_VERSION_V4 || !api_->show_context_menu) return;
    last_ctx_anchor_ = make_anchor(tile_id, x, y, w, h);
    bubble_.hide(true);
    auto snap = hub_.snapshot();
    OvergridMenuItemV4 items[5]{};
    int cnt = 0;
    items[cnt++] = { 1, snap->oauth_logged_in ? "Аккаунт Discord..." : "Войти через Discord...", "🔐", 0, 0, 0 };
    if (snap->oauth_logged_in) {
        items[cnt++] = { 2, "Выйти из Discord", "🔓", 0, 0, 0 };
    }
    items[cnt++] = { 3, "Открыть окно Discord", "↗", 0, 0, 0 };
    if (snap->in_voice) {
        items[cnt++] = { 0, nullptr, nullptr, 0, 0, 1 };
        items[cnt++] = { 4, "Отключиться от канала", "✕", 0, 0, 0 };
    }
    api_->show_context_menu(api_->host_handle, api_->plugin_id, tile_id, x, y, items, cnt, on_context_menu_select, this);
}

int WidgetView::on_pointer(const char* tile_id, const OvergridPointerEvent* ev) {
    if (!ev) return 0;

    if (ev->kind == OVERGRID_POINTER_MOVE) {
        auto snap = hub_.snapshot();
        Layout l = compute_layout(ev->width, ev->height, *snap);
        HitZone new_zone = hit_test(l, ev->local_x, ev->local_y);
        bool changed = false;
        if (tile_id && *tile_id) {
            std::lock_guard lk(tiles_mu_);
            auto it = tiles_.find(std::string_view(tile_id));
            if (it == tiles_.end()) {
                it = tiles_.emplace(tile_id, TileUiState{}).first;
            }
            TileUiState& st = it->second;
            if (st.hovered != new_zone) {
                st.hovered = new_zone;
                changed = true;
            }
            if (st.pressed != HitZone::None && !(ev->buttons_down & 1u)) {
                st.pressed = HitZone::None;
                changed = true;
            }
            st.pointer_x = ev->local_x;
            st.pointer_y = ev->local_y;
            st.pointer_dirty = true;
        }
        if (changed) {
            invalidate_tile(tile_id);
        }
        if (bubble_.is_open()) {
            bubble_.bring_to_front(true);
        }
        return 0;
    }

    if (ev->kind == OVERGRID_POINTER_LEAVE || ev->kind == OVERGRID_POINTER_CANCEL) {
        bool changed = false;
        if (tile_id && *tile_id) {
            std::lock_guard lk(tiles_mu_);
            if (auto it = tiles_.find(std::string_view(tile_id)); it != tiles_.end()) {
                TileUiState& st = it->second;
                if (st.hovered != HitZone::None || st.pressed != HitZone::None) {
                    changed = true;
                }
                st.hovered = HitZone::None;
                st.pressed = HitZone::None;
                st.pointer_x = -10000.0f;
                st.pointer_y = -10000.0f;
                st.pointer_dirty = true;
            }
        }
        if (changed) {
            invalidate_tile(tile_id);
        }
        if (bubble_.is_open()) {
            bubble_.bring_to_front(true);
        }
        return 0;
    }

    if (ev->kind == OVERGRID_POINTER_UP) {
        bool changed = false;
        if (tile_id && *tile_id) {
            std::lock_guard lk(tiles_mu_);
            if (auto it = tiles_.find(std::string_view(tile_id)); it != tiles_.end()) {
                if (it->second.pressed != HitZone::None) {
                    it->second.pressed = HitZone::None;
                    it->second.pointer_x = ev->local_x;
                    it->second.pointer_y = ev->local_y;
                    it->second.pointer_dirty = true;
                    changed = true;
                }
            }
        }
        if (changed) {
            invalidate_tile(tile_id);
        }
        if (bubble_.is_open()) {
            bubble_.bring_to_front(true);
        }
        return 0;
    }

    if (ev->kind == OVERGRID_POINTER_DOWN) {
        if (ev->button == OVERGRID_BTN_LEFT) {
            auto snap = hub_.snapshot();
            Layout l = compute_layout(ev->width, ev->height, *snap);
            HitZone z = hit_test(l, ev->local_x, ev->local_y);
            if (tile_id && *tile_id) {
                std::lock_guard lk(tiles_mu_);
                auto it = tiles_.find(std::string_view(tile_id));
                if (it == tiles_.end()) {
                    it = tiles_.emplace(tile_id, TileUiState{}).first;
                }
                it->second.hovered = z;
                it->second.pressed = z;
                it->second.pointer_x = ev->local_x;
                it->second.pointer_y = ev->local_y;
                it->second.pointer_dirty = true;
            }
            if ((ev->modifiers & OVERGRID_MOD_SHIFT) && z == HitZone::BtnStream) {
                bubble_.hide(true);
                hub_.quick_toggle_screen_share();
                invalidate_all_tiles();
                return 1;
            }
            handle_left_click(tile_id, ev->local_x, ev->local_y, ev->width, ev->height);
            return 1;
        }
        if (ev->button == OVERGRID_BTN_RIGHT) {
            show_tile_context_menu(tile_id, ev->local_x, ev->local_y, ev->width, ev->height);
            return 1;
        }
        if (ev->button == OVERGRID_BTN_MIDDLE) {
            auto snap = hub_.snapshot();
            Layout l = compute_layout(ev->width, ev->height, *snap);
            if (hit_test(l, ev->local_x, ev->local_y) == HitZone::BtnStream) {
                bubble_.hide(true);
                hub_.quick_toggle_screen_share();
            } else {
                hub_.toggle_wasapi_mute();
                if (bubble_.is_open()) bubble_.bring_to_front(true);
            }
            invalidate_all_tiles();
            return 1;
        }
    }
    return 0;
}

int WidgetView::on_click_legacy(const char* tile_id, float local_x, float local_y, float width, float height) {
    handle_left_click(tile_id, local_x, local_y, width, height);
    return 1;
}

int WidgetView::on_wheel(const char* /*tile_id*/, float /*local_x*/, float /*local_y*/,
                         float /*delta_x*/, float delta_y, uint32_t /*modifiers*/) {
    if (std::fabs(delta_y) < 0.001f) return 0;
    hub_.adjust_master_volume(delta_y > 0.0f ? 0.05f : -0.05f);
    if (bubble_.is_open()) bubble_.bring_to_front(true);
    invalidate_all_tiles();
    return 1;
}

int WidgetView::on_key(const char* /*tile_id*/, const OvergridKeyEvent* ev) {
    if (!ev || ev->kind != OVERGRID_KEY_DOWN) return 0;
    if (ev->vk_code == VK_ESCAPE && bubble_.is_open()) {
        bubble_.hide(false);
        return 1;
    }
    return 0;
}

} // namespace ogd
