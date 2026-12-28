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

WidgetView::Layout WidgetView::compute_layout(float w, float h, const DiscordSnapshot& /*snap*/) const {
    Layout l{};
    const float pad = 8.0f;
    const float gap_x = 8.0f;
    const float inner_w = std::max(40.0f, w - pad * 2.0f);
    const float inner_h = std::max(24.0f, h - pad * 2.0f);

    // Left Live Status Bento Card
    const float max_left = std::max(60.0f, (inner_w - gap_x) * 0.50f);
    const float left_w = std::min(std::clamp(w * 0.41f, 98.0f, 134.0f), max_left);
    l.left_card = { pad, pad, left_w, inner_h };

    // 3 vertically stacked interactive hit zones inside the Bento Card
    const float top_h = std::clamp(inner_h * 0.275f, 16.0f, 26.0f);
    const float bot_h = std::clamp(inner_h * 0.30f, 16.0f, 28.0f);
    const float mid_h = std::max(14.0f, inner_h - top_h - bot_h);

    l.header_ping    = { pad, pad, left_w, top_h };
    l.header_channel = { pad, pad + top_h, left_w, mid_h };
    l.header_avatars = { pad, pad + top_h + mid_h, left_w, std::max(12.0f, inner_h - top_h - mid_h) };

    // Right 2x3 Tactile Control Grid
    const float grid_x = pad + left_w + gap_x;
    const float grid_w = std::max(36.0f, w - pad - grid_x);
    const float gap = 5.0f;
    const float bw = std::max(10.0f, (grid_w - gap * 2.0f) / 3.0f);
    const float bh = std::max(10.0f, (inner_h - gap) * 0.5f);

    const float r1_y = pad;
    const float r2_y = pad + bh + gap;

    l.btn_mic        = { grid_x,                  r1_y, bw, bh };
    l.btn_deaf       = { grid_x + (bw + gap) * 1, r1_y, bw, bh };
    l.btn_disconnect = { grid_x + (bw + gap) * 2, r1_y, bw, bh };

    l.btn_stream     = { grid_x,                  r2_y, bw, bh };
    l.btn_volume     = { grid_x + (bw + gap) * 1, r2_y, bw, bh };
    l.btn_channels   = { grid_x + (bw + gap) * 2, r2_y, bw, bh };
    return l;
}

WidgetView::HitZone WidgetView::hit_test(const Layout& l, float x, float y) const {
    if (l.btn_mic.contains(x, y))        return HitZone::BtnMic;
    if (l.btn_deaf.contains(x, y))       return HitZone::BtnDeaf;
    if (l.btn_disconnect.contains(x, y)) return HitZone::BtnDisconnect;
    if (l.btn_stream.contains(x, y))     return HitZone::BtnStream;
    if (l.btn_volume.contains(x, y))     return HitZone::BtnVolume;
    if (l.btn_channels.contains(x, y))   return HitZone::BtnChannels;
    if (l.header_ping.contains(x, y))    return HitZone::PingPill;
    if (l.header_avatars.contains(x, y)) return HitZone::AvatarStack;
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
        bool interactive_hover = (hovered != HitZone::None) &&
                                 !(hovered == HitZone::BtnDisconnect && !snap->in_voice);
        d->set_cursor(ctx, interactive_hover ? OVERGRID_CURSOR_HAND : OVERGRID_CURSOR_ARROW);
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

    bool any_speaking = false;
    if (snap->in_voice) {
        for (const auto& m : snap->members) {
            if (m.speaking) {
                any_speaking = true;
                break;
            }
        }
    }

    // === 1. Left Live Status Bento Card ===
    {
        const bool card_hov = (hovered == HitZone::PingPill ||
                               hovered == HitZone::ChannelHeader ||
                               hovered == HitZone::AvatarStack);
        d->fill_rounded_rect(ctx, l.left_card.x, l.left_card.y, l.left_card.w, l.left_card.h, 9.0f, p.bg_surface);
        d->stroke_rounded_rect(ctx, l.left_card.x + 0.5f, l.left_card.y + 0.5f,
                               l.left_card.w - 1.0f, l.left_card.h - 1.0f, 9.0f, 1.0f,
                               card_hov ? p.border_strong : p.border);

        auto draw_zone_hl = [&](const RectF& r, HitZone z, bool active, float pad_top, float pad_bot) {
            bool is_hov = (hovered == z);
            bool is_prs = is_hov && (pressed == z);
            if (!is_hov && !active) return;
            uint32_t bg = active
                ? (is_prs ? with_alpha(p.accent, 0x48) : (is_hov ? with_alpha(p.accent, 0x3C) : p.accent_soft))
                : (is_prs ? p.bg_pressed : p.bg_hover);
            d->fill_rounded_rect(ctx, r.x + 3.0f, r.y + pad_top,
                                 std::max(4.0f, r.w - 6.0f), std::max(4.0f, r.h - pad_top - pad_bot),
                                 6.0f, bg);
        };

        // --- Zone 1A (Top): Ping Bars + Mono Readout + Live 3-bar Equalizer ---
        {
            const bool ping_open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Ping);
            draw_zone_hl(l.header_ping, HitZone::PingPill, ping_open, 3.0f, 1.0f);

            const int p_ms = snap->ping.last_ping > 0 ? snap->ping.last_ping : snap->ping.average_ping;
            const uint32_t p_col = ping_color(p, p_ms);

            const float bars_h = 9.0f;
            const float bars_x = l.header_ping.x + 8.0f;
            const float bars_y = l.header_ping.y + (l.header_ping.h - bars_h) * 0.5f + 0.5f;
            icons::draw_ping_bars(d, bars_x, bars_y, bars_h, p_ms, p_col, with_alpha(p.text_muted, 0x60));

            float right_limit = l.header_ping.x + l.header_ping.w - 8.0f;
            if (snap->in_voice) {
                const float eq_w = 9.6f; // 3 bars * 2.0 + 2 gaps * 1.8
                const float eq_h = 10.0f;
                const float eq_x = l.header_ping.x + l.header_ping.w - 8.0f - eq_w;
                const float eq_y = l.header_ping.y + (l.header_ping.h - eq_h) * 0.5f + 0.5f;
                icons::draw_eq_bars(d, eq_x, eq_y, eq_h, 3, d->now_sec, any_speaking, p.green);
                if (any_speaking && d->request_anim_frame) {
                    d->request_anim_frame(ctx);
                }
                right_limit = eq_x - 4.0f;
            }

            char pbuf[20];
            if (p_ms > 0) std::snprintf(pbuf, sizeof(pbuf), "%dms", p_ms);
            else std::snprintf(pbuf, sizeof(pbuf), "--");
            const float text_x = bars_x + 15.0f;
            const float text_w = std::max(14.0f, right_limit - text_x);
            draw_text_ellipsis(pbuf, text_x, l.header_ping.y + 1.0f, text_w, l.header_ping.h - 1.0f,
                               9.5f, true, true, 0, 1, p_ms > 0 ? p_col : p.text_muted);
        }

        // --- Zone 1B (Middle): Channel Name + Subtitle ---
        {
            const bool ch_open = (bubble_.is_open() &&
                                  (bubble_.active_kind() == BubbleKind::Channels ||
                                   bubble_.active_kind() == BubbleKind::Auth));
            draw_zone_hl(l.header_channel, HitZone::ChannelHeader, ch_open, 1.0f, 1.0f);

            const char* title = snap->in_voice
                ? (snap->channel_name.empty() ? "Голосовой канал" : snap->channel_name.c_str())
                : (snap->status_text.empty() ? "Discord" : snap->status_text.c_str());
            const float tx = l.header_channel.x + 8.0f;
            const float tw = std::max(10.0f, l.header_channel.w - 16.0f);

            if (l.header_channel.h >= 27.0f) {
                const float title_h = std::min(16.0f, l.header_channel.h * 0.52f);
                const float sub_h = std::max(11.0f, l.header_channel.h - title_h - 3.0f);
                draw_text_ellipsis(title, tx, l.header_channel.y + 1.5f, tw, title_h,
                                   11.5f, true, false, 0, 1,
                                   snap->in_voice ? p.text_primary : p.text_secondary);

                char sub_buf[40];
                if (snap->in_voice) {
                    if (!snap->members.empty()) {
                        std::snprintf(sub_buf, sizeof(sub_buf), "%zu уч.", snap->members.size());
                    } else {
                        std::snprintf(sub_buf, sizeof(sub_buf), "В голосе");
                    }
                } else {
                    std::snprintf(sub_buf, sizeof(sub_buf), "Нет голоса");
                }
                draw_text_ellipsis(sub_buf, tx, l.header_channel.y + 1.5f + title_h, tw, sub_h,
                                   9.5f, false, false, 0, 1, p.text_secondary);
            } else {
                draw_text_ellipsis(title, tx, l.header_channel.y, tw, l.header_channel.h,
                                   11.5f, true, false, 0, 1,
                                   snap->in_voice ? p.text_primary : p.text_secondary);
            }
        }

        // --- Zone 1C (Bottom): Overlapping Avatar Stack + "+N" ---
        {
            const bool mem_open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Members);
            const bool av_hov = (hovered == HitZone::AvatarStack);
            draw_zone_hl(l.header_avatars, HitZone::AvatarStack, mem_open, 1.0f, 3.0f);

            const float cy = l.header_avatars.y + l.header_avatars.h * 0.5f - 0.5f;
            if (snap->in_voice && !snap->members.empty()) {
                // Pick top 3 members (speaking prioritized) with zero heap allocation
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

                const float r = std::clamp((l.header_avatars.h - 6.0f) * 0.5f, 5.5f, 7.5f);
                const float step = 12.0f;
                const float start_x = l.header_avatars.x + 8.0f + r;
                for (int i = 0; i < show_n; ++i) {
                    const VoiceMember* m = top3[i];
                    const float cx = start_x + static_cast<float>(i) * step;
                    auto av = hub_.avatars().get_or_fetch(m->avatar_url);
                    if (av && d->draw_bgra_image) {
                        d->draw_bgra_image(ctx, av->cache_key, av->bgra.data(), av->width, av->height,
                                           cx - r, cy - r, r * 2.0f, r * 2.0f, r, 1.0f);
                    } else if (d->fill_circle) {
                        d->fill_circle(ctx, cx, cy, r, p.accent);
                        std::string init = utf8_first_char(m->display_name);
                        draw_text_ellipsis(init.c_str(), cx - r, cy - r, r * 2.0f, r * 2.0f,
                                           7.5f, true, false, 1, 1, 0xFFFFFFFF);
                    }
                    if (d->stroke_circle) {
                        d->stroke_circle(ctx, cx, cy, r + 0.6f, m->speaking ? 1.6f : 1.0f,
                                         m->speaking ? p.green : p.bg_surface);
                    }
                }

                if (snap->members.size() > 3) {
                    char more_buf[16];
                    std::snprintf(more_buf, sizeof(more_buf), "+%zu", snap->members.size() - 3);
                    const float mx = start_x + static_cast<float>(show_n - 1) * step + r + 5.0f;
                    const float mw = std::max(14.0f, (l.header_avatars.x + l.header_avatars.w - 6.0f) - mx);
                    draw_text_ellipsis(more_buf, mx, l.header_avatars.y, mw, l.header_avatars.h - 1.0f,
                                       9.0f, true, true, 0, 1, p.text_secondary);
                }
            } else {
                const uint32_t hint_col = (av_hov || mem_open) ? p.text_secondary : p.text_muted;
                icons::draw_discord_mark(d, l.header_avatars.x + 14.0f, cy, 11.0f, hint_col, p.bg_surface);
                const float hx_txt = l.header_avatars.x + 23.0f;
                const float hw_txt = std::max(12.0f, (l.header_avatars.x + l.header_avatars.w - 8.0f) - hx_txt);
                draw_text_ellipsis("Участники", hx_txt, l.header_avatars.y, hw_txt, l.header_avatars.h - 1.0f,
                                   9.5f, false, false, 0, 1, hint_col);
            }
        }
    }

    // === 2. Right 2x3 Tactile Control Grid ===
    auto draw_grid_btn = [&](const RectF& r, HitZone zone,
                             uint32_t bg_idle, uint32_t bg_hov, uint32_t bg_prs,
                             uint32_t brd_idle, uint32_t brd_hov) {
        const bool is_hov = (hovered == zone);
        const bool is_prs = is_hov && (pressed == zone);
        const uint32_t bg = is_prs ? bg_prs : (is_hov ? bg_hov : bg_idle);
        const uint32_t brd = is_hov ? brd_hov : brd_idle;
        d->fill_rounded_rect(ctx, r.x, r.y, r.w, r.h, 8.0f, bg);
        d->stroke_rounded_rect(ctx, r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, 8.0f, 1.0f, brd);
    };

    const float icon_s = std::clamp(std::min(l.btn_mic.w, l.btn_mic.h) * 0.45f, 11.0f, 16.5f);

    // [0,0] Mic
    {
        const bool muted = snap->self_mute || snap->self_deaf;
        if (muted) {
            draw_grid_btn(l.btn_mic, HitZone::BtnMic,
                          p.red_soft, with_alpha(p.red, 0x3D), with_alpha(p.red, 0x52),
                          p.red_border, p.red);
        } else {
            draw_grid_btn(l.btn_mic, HitZone::BtnMic,
                          p.bg_elevated, p.bg_hover, p.bg_pressed,
                          p.border, p.border_strong);
        }
        icons::draw_mic(d, l.btn_mic.x + l.btn_mic.w * 0.5f, l.btn_mic.y + l.btn_mic.h * 0.5f,
                        icon_s, muted ? p.red : p.text_primary, muted, p.red);
    }

    // [1,0] Deafen
    {
        const bool deaf = snap->self_deaf;
        if (deaf) {
            draw_grid_btn(l.btn_deaf, HitZone::BtnDeaf,
                          p.red_soft, with_alpha(p.red, 0x3D), with_alpha(p.red, 0x52),
                          p.red_border, p.red);
        } else {
            draw_grid_btn(l.btn_deaf, HitZone::BtnDeaf,
                          p.bg_elevated, p.bg_hover, p.bg_pressed,
                          p.border, p.border_strong);
        }
        icons::draw_headphones(d, l.btn_deaf.x + l.btn_deaf.w * 0.5f, l.btn_deaf.y + l.btn_deaf.h * 0.5f,
                               icon_s, deaf ? p.red : p.text_primary, deaf, p.red);
    }

    // [2,0] Disconnect
    {
        const bool hov = (hovered == HitZone::BtnDisconnect);
        const bool prs = hov && (pressed == HitZone::BtnDisconnect);
        if (snap->in_voice) {
            draw_grid_btn(l.btn_disconnect, HitZone::BtnDisconnect,
                          p.red_soft, p.red_dark, p.red,
                          p.red_border, p.red);
            icons::draw_disconnect(d, l.btn_disconnect.x + l.btn_disconnect.w * 0.5f,
                                   l.btn_disconnect.y + l.btn_disconnect.h * 0.5f,
                                   icon_s, (hov || prs) ? 0xFFFFFFFF : p.red);
        } else {
            draw_grid_btn(l.btn_disconnect, HitZone::BtnDisconnect,
                          p.bg_elevated, p.bg_elevated, p.bg_elevated,
                          p.border, p.border);
            icons::draw_disconnect(d, l.btn_disconnect.x + l.btn_disconnect.w * 0.5f,
                                   l.btn_disconnect.y + l.btn_disconnect.h * 0.5f,
                                   icon_s, p.text_muted);
        }
    }

    // [0,1] Stream
    {
        const bool live = snap->streaming;
        const bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::ScreenShare);
        const bool hov = (hovered == HitZone::BtnStream);
        uint32_t icon_col = hov ? p.text_primary : p.text_secondary;
        if (live) {
            draw_grid_btn(l.btn_stream, HitZone::BtnStream,
                          p.green_soft, with_alpha(p.green, 0x38), with_alpha(p.green, 0x4C),
                          p.green_border, p.green);
            icon_col = p.green;
        } else if (open) {
            draw_grid_btn(l.btn_stream, HitZone::BtnStream,
                          p.accent_soft, with_alpha(p.accent, 0x42), with_alpha(p.accent, 0x58),
                          p.accent_border, p.accent_hover);
            icon_col = p.accent_text;
        } else {
            draw_grid_btn(l.btn_stream, HitZone::BtnStream,
                          p.bg_elevated, p.bg_hover, p.bg_pressed,
                          p.border, p.border_strong);
        }
        icons::draw_screen_share(d, l.btn_stream.x + l.btn_stream.w * 0.5f, l.btn_stream.y + l.btn_stream.h * 0.5f,
                                 icon_s, icon_col, live, p.red);
    }

    // [1,1] Volume
    {
        const bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Volume);
        const bool vol_muted = snap->wasapi_muted || (snap->wasapi_available && snap->wasapi_volume <= 0.01f);
        const bool hov = (hovered == HitZone::BtnVolume);
        uint32_t icon_col = hov ? p.text_primary : p.text_secondary;
        if (vol_muted) {
            draw_grid_btn(l.btn_volume, HitZone::BtnVolume,
                          p.red_soft, with_alpha(p.red, 0x3D), with_alpha(p.red, 0x52),
                          p.red_border, p.red);
            icon_col = p.red;
        } else if (open) {
            draw_grid_btn(l.btn_volume, HitZone::BtnVolume,
                          p.accent_soft, with_alpha(p.accent, 0x42), with_alpha(p.accent, 0x58),
                          p.accent_border, p.accent_hover);
            icon_col = p.accent_text;
        } else {
            draw_grid_btn(l.btn_volume, HitZone::BtnVolume,
                          p.bg_elevated, p.bg_hover, p.bg_pressed,
                          p.border, p.border_strong);
        }
        icons::draw_volume(d, l.btn_volume.x + l.btn_volume.w * 0.5f, l.btn_volume.y + l.btn_volume.h * 0.5f,
                           icon_s, icon_col,
                           snap->wasapi_available ? snap->wasapi_volume : (snap->output_volume / 100.0f),
                           vol_muted, p.red);
    }

    // [2,1] Channels
    {
        const bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::Channels);
        const bool hov = (hovered == HitZone::BtnChannels);
        uint32_t icon_col = hov ? p.text_primary : p.text_secondary;
        if (open) {
            draw_grid_btn(l.btn_channels, HitZone::BtnChannels,
                          p.accent_soft, with_alpha(p.accent, 0x42), with_alpha(p.accent, 0x58),
                          p.accent_border, p.accent_hover);
            icon_col = p.accent_text;
        } else {
            draw_grid_btn(l.btn_channels, HitZone::BtnChannels,
                          p.bg_elevated, p.bg_hover, p.bg_pressed,
                          p.border, p.border_strong);
        }
        icons::draw_channels(d, l.btn_channels.x + l.btn_channels.w * 0.5f, l.btn_channels.y + l.btn_channels.h * 0.5f,
                             icon_s, icon_col);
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
            if (snap->in_voice) {
                bubble_.hide(false);
                hub_.disconnect_voice();
            }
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

    if (ev->kind == OVERGRID_POINTER_DOWN || ev->kind == OVERGRID_POINTER_DOUBLE_CLICK) {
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
