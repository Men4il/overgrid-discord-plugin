#include "ui/dock_tab.hpp"
#include "capture/uia_screenshare.hpp"
#include "core/utf8.hpp"
#include "ui/icons.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace ogd {

DockTabView::DockTabView(const OvergridHostApi* api, DiscordHub& hub, BubbleWindow& bubble)
    : api_(api), hub_(hub), bubble_(bubble) {}

void DockTabView::request_redraw() const {
    if (api_ && api_->request_redraw) {
        api_->request_redraw(api_->host_handle);
    }
}

void DockTabView::compute_layout(float w, float h) {
    const float pad = 12.0f;
    const float inner_w = std::max(80.0f, w - pad * 2.0f);

    // 1. Voice Session Card (y = 10, h = 56)
    voice_card_ = { pad, 10.0f, inner_w, 56.0f };
    const float leave_w = 68.0f;
    const float leave_h = 28.0f;
    btn_leave_ = { pad + inner_w - 10.0f - leave_w, 10.0f + (56.0f - leave_h) * 0.5f, leave_w, leave_h };

    // 2. 3-Button Segmented Control Row (y = 74, h = 36, gap = 6)
    const float seg_y = 74.0f;
    const float seg_h = 36.0f;
    const float seg_gap = 6.0f;
    const float bw = (inner_w - seg_gap * 2.0f) / 3.0f;
    btn_mic_    = { pad,                      seg_y, bw, seg_h };
    btn_deaf_   = { pad + (bw + seg_gap) * 1, seg_y, bw, seg_h };
    btn_stream_ = { pad + (bw + seg_gap) * 2, seg_y, bw, seg_h };

    // 3. WASAPI Volume Card (y = 118, h = 56)
    vol_card_     = { pad, 118.0f, inner_w, 56.0f };
    btn_vol_mute_ = { pad + 8.0f, 118.0f + 5.0f, 88.0f, 22.0f };
    btn_vol_pct_  = { pad + inner_w - 64.0f, 118.0f + 5.0f, 56.0f, 22.0f };
    vol_track_    = { pad + 12.0f, 118.0f + 31.0f, std::max(24.0f, inner_w - 24.0f), 18.0f };

    // 4. Split Footer Row (y = h - 40, h = 30, gap = 6)
    const float foot_y = std::max(178.0f, h - 40.0f);
    const float foot_h = 30.0f;
    const float foot_gap = 6.0f;
    const float fw = (inner_w - foot_gap) * 0.5f;
    btn_open_discord_ = { pad,            foot_y, fw, foot_h };
    btn_setup_        = { pad + fw + foot_gap, foot_y, fw, foot_h };
}

DockTabView::DockZone DockTabView::hit_test(float x, float y) const {
    if (btn_leave_.contains(x, y))        return DockZone::Leave;
    if (voice_card_.contains(x, y))       return DockZone::VoiceCard;
    if (btn_mic_.contains(x, y))          return DockZone::Mic;
    if (btn_deaf_.contains(x, y))         return DockZone::Deaf;
    if (btn_stream_.contains(x, y))       return DockZone::Stream;
    if (btn_vol_mute_.contains(x, y))     return DockZone::VolMute;
    if (btn_vol_pct_.contains(x, y))      return DockZone::VolPct;
    if (vol_track_.contains(x, y))        return DockZone::Volume;
    if (btn_open_discord_.contains(x, y)) return DockZone::OpenDiscord;
    if (btn_setup_.contains(x, y))        return DockZone::Setup;
    return DockZone::None;
}

void DockTabView::render_icon(float w, float h, int is_active, int is_hovered, const OvergridDrawApi* d) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    const UiPalette& p = palette_cache_.get(d);
    auto snap = hub_.snapshot();

    auto lerp_f = [](float a, float b, float t) -> float {
        return a + (b - a) * std::clamp(t, 0.0f, 1.0f);
    };
    auto lerp_argb = [](uint32_t c0, uint32_t c1, float t) -> uint32_t {
        t = std::clamp(t, 0.0f, 1.0f);
        auto ch = [t](uint32_t a, uint32_t b, int shift) -> uint32_t {
            float fa = static_cast<float>((a >> shift) & 0xFFu);
            float fb = static_cast<float>((b >> shift) & 0xFFu);
            int v = static_cast<int>(std::lround(fa + (fb - fa) * t));
            return static_cast<uint32_t>(std::clamp(v, 0, 255)) << shift;
        };
        return ch(c0, c1, 24) | ch(c0, c1, 16) | ch(c0, c1, 8) | ch(c0, c1, 0);
    };

    const bool st_active = (is_active != 0);
    const bool st_muted  = !st_active && (snap->self_mute || snap->self_deaf);
    const bool st_voice  = !st_active && !st_muted && snap->in_voice;

    const float tgt_active = st_active ? 1.0f : 0.0f;
    const float tgt_muted  = st_muted  ? 1.0f : 0.0f;
    const float tgt_voice  = st_voice  ? 1.0f : 0.0f;
    const float tgt_hover  = is_hovered ? 1.0f : 0.0f;

    bool animating = false;
    if (!icon_anim_init_ || d->now_sec <= 0.0) {
        icon_active_t_ = tgt_active;
        icon_muted_t_  = tgt_muted;
        icon_voice_t_  = tgt_voice;
        icon_hover_t_  = tgt_hover;
        icon_anim_last_sec_ = d->now_sec;
        icon_anim_init_ = true;
    } else {
        double raw_dt = d->now_sec - icon_anim_last_sec_;
        icon_anim_last_sec_ = d->now_sec;
        float dt = (raw_dt > 0.0 && raw_dt < 0.25) ? static_cast<float>(raw_dt) : 0.016f;
        float k = 1.0f - std::exp(-dt * 15.0f);

        auto step = [&](float& cur, float tgt) {
            float diff = tgt - cur;
            if (std::fabs(diff) <= 0.004f) {
                cur = tgt;
            } else {
                cur += diff * k;
                animating = true;
            }
        };
        step(icon_active_t_, tgt_active);
        step(icon_muted_t_,  tgt_muted);
        step(icon_voice_t_,  tgt_voice);
        step(icon_hover_t_,  tgt_hover);
    }

    const float cx = w * 0.5f;
    const float cy = h * 0.5f;
    const float min_wh = std::min(w, h);
    const float px = 1.0f;
    const float py = 1.0f;
    const float pw = std::max(4.0f, w - 2.0f);
    const float ph = std::max(4.0f, h - 2.0f);

    // Blend pill background & border smoothly across Idle -> Voice -> Muted -> Active
    const uint32_t idle_bg  = 0x00000000u;
    const uint32_t idle_brd = 0x00000000u;
    const uint32_t voice_brd = lerp_argb(p.green_border, p.green, icon_hover_t_);
    const uint32_t muted_brd = lerp_argb(p.red_border,   p.red,   icon_hover_t_);

    uint32_t pill_bg  = idle_bg;
    uint32_t pill_brd = idle_brd;
    pill_bg  = lerp_argb(pill_bg,  p.green_soft, icon_voice_t_);
    pill_brd = lerp_argb(pill_brd, voice_brd,    icon_voice_t_);
    pill_bg  = lerp_argb(pill_bg,  p.red_soft,   icon_muted_t_);
    pill_brd = lerp_argb(pill_brd, muted_brd,    icon_muted_t_);
    pill_bg  = lerp_argb(pill_bg,  p.accent,       icon_active_t_);
    pill_brd = lerp_argb(pill_brd, p.accent_hover, icon_active_t_);

    if (((pill_bg >> 24) & 0xFFu) > 2u) {
        d->fill_rounded_rect(ctx, px, py, pw, ph, 9.0f, pill_bg);
    }
    if (((pill_brd >> 24) & 0xFFu) > 2u) {
        d->stroke_rounded_rect(ctx, px + 0.5f, py + 0.5f, pw - 1.0f, ph - 1.0f, 9.0f, 1.0f, pill_brd);
    }

    // Blend Discord glyph color, eye cutout color, horizontal position, and size smoothly
    uint32_t glyph_col = lerp_argb(p.text_secondary, p.text_primary, icon_hover_t_);
    glyph_col = lerp_argb(glyph_col, p.green,    icon_voice_t_);
    glyph_col = lerp_argb(glyph_col, p.red,      icon_muted_t_);
    glyph_col = lerp_argb(glyph_col, 0xFFFFFFFF, icon_active_t_);

    uint32_t eye_col = lerp_argb(p.bg_surface, p.accent, icon_active_t_);
    const float mark_cx = cx - 4.5f * icon_voice_t_;
    const float mark_s  = min_wh * lerp_f(0.52f, 0.46f, icon_voice_t_);
    icons::draw_discord_mark(d, mark_cx, cy, mark_s, glyph_col, eye_col);

    // Smoothly fade in/out live 2-bar equalizer during Voice <-> Open/Idle/Muted transitions
    bool any_speaking = false;
    if (icon_voice_t_ > 0.02f) {
        for (const auto& m : snap->members) {
            if (m.speaking) {
                any_speaking = true;
                break;
            }
        }
        uint8_t eq_alpha = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(255.0f * icon_voice_t_)), 0, 255));
        float eq_x = cx + lerp_f(9.0f, 5.0f, icon_voice_t_);
        icons::draw_eq_bars(d, eq_x, cy - 5.0f, 10.0f, 2, d->now_sec, any_speaking, with_alpha(p.green, eq_alpha));
    }

    // Smoothly scale & fade red mute corner dot during Muted <-> Open/Voice/Idle transitions
    if (icon_muted_t_ > 0.02f && d->fill_circle) {
        uint8_t dot_alpha = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(255.0f * icon_muted_t_)), 0, 255));
        float dot_r = 3.0f * lerp_f(0.45f, 1.0f, icon_muted_t_);
        d->fill_circle(ctx, w - 7.5f, 7.5f, dot_r, with_alpha(p.red, dot_alpha));
    }

    if ((animating || (any_speaking && icon_voice_t_ > 0.05f)) && d->request_anim_frame) {
        d->request_anim_frame(ctx);
    }
}

void DockTabView::render_drawer(float w, float h, const OvergridDrawApi* d) {
    if (!d || !d->internal_ctx || w < 20.0f || h < 20.0f) return;
    void* ctx = d->internal_ctx;
    const UiPalette& p = palette_cache_.get(d);
    last_pal_ = p;
    auto snap = hub_.snapshot();

    auto draw_txt = [&](const char* t, float x, float y, float tw, float th,
                        float sz, bool bold, bool mono, int ah, uint32_t col) {
        if (d->draw_api_version >= 4 && d->draw_text_ex) {
            uint32_t flags = (1u << 1) | (mono ? (1u << 2) : 0u);
            d->draw_text_ex(ctx, t, x, y, tw, th, sz, bold ? 1 : 0, mono ? 1 : 0, ah, 1, 1, flags, col);
        } else if (d->draw_text) {
            d->draw_text(ctx, t, x, y, tw, th, sz, bold ? 1 : 0, mono ? 1 : 0, ah == 1 ? 1 : 0, 1, col);
        }
    };

    // Compute interactive hitboxes first so hover & cursor are exact on every frame
    compute_layout(w, h);

    const float hx = pointer_dirty_ ? pointer_x_ : d->hover_x;
    const float hy = pointer_dirty_ ? pointer_y_ : d->hover_y;
    pointer_dirty_ = false;
    const DockZone hovered = hit_test(hx, hy);
    hovered_zone_ = hovered;
    if (hovered == DockZone::None && d->hover_x <= -9000.0f) {
        pressed_zone_ = DockZone::None;
    }

    if (d->draw_api_version >= 4 && d->set_cursor) {
        d->set_cursor(ctx, hovered != DockZone::None ? OVERGRID_CURSOR_HAND : OVERGRID_CURSOR_ARROW);
    }

    // === 1. Voice Session Card (y = 10, h = 56) ===
    {
        const bool card_hov = (hovered == DockZone::VoiceCard);
        const bool card_prs = card_hov && (pressed_zone_ == DockZone::VoiceCard);
        const uint32_t card_bg = card_prs ? p.bg_elevated : p.bg_card;
        d->fill_rounded_rect(ctx, voice_card_.x, voice_card_.y, voice_card_.w, voice_card_.h, 11.0f, card_bg);
        d->stroke_rounded_rect(ctx, voice_card_.x + 0.5f, voice_card_.y + 0.5f,
                               voice_card_.w - 1.0f, voice_card_.h - 1.0f, 11.0f, 1.0f,
                               card_hov ? p.border_strong : p.border);

        // Line 1 (y + 8): Glowing status dot + bold channel name or status_text
        uint32_t dot_col = p.text_muted;
        if (snap->in_voice) {
            dot_col = p.green;
        } else if (snap->rpc_connected || snap->bridge_connected) {
            dot_col = p.accent;
        } else if (snap->phase == ConnectionPhase::Authorizing || snap->phase == ConnectionPhase::NeedsRpcSetup) {
            dot_col = p.amber;
        } else if (snap->phase == ConnectionPhase::Error) {
            dot_col = p.red;
        }

        const float line1_y = voice_card_.y + 8.0f;
        const float dot_x = voice_card_.x + 15.0f;
        const float dot_y = line1_y + 9.0f;
        if (d->fill_circle) {
            d->fill_circle(ctx, dot_x, dot_y, 6.0f, with_alpha(dot_col, 0x38));
            d->fill_circle(ctx, dot_x, dot_y, 3.5f, dot_col);
        }

        const char* title = snap->in_voice
            ? (snap->channel_name.empty() ? "Голосовой канал" : snap->channel_name.c_str())
            : (snap->status_text.empty() ? "Discord" : snap->status_text.c_str());
        const float title_x = voice_card_.x + 25.0f;
        const float title_w = std::max(24.0f, (btn_leave_.x - 8.0f) - title_x);
        draw_txt(title, title_x, line1_y, title_w, 18.0f, 12.0f, true, false, 0,
                 snap->in_voice || snap->rpc_connected || snap->bridge_connected ? p.text_primary : p.text_secondary);

        // Line 2 (y + 30): Mini overlapping avatars (up to 3) + mono telemetry "24ms · BRIDGE"
        const float line2_y = voice_card_.y + 30.0f;
        float telem_x = voice_card_.x + 12.0f;
        if (!snap->members.empty()) {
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

            const float r = 7.5f;
            const float step = 12.0f;
            const float cy = line2_y + 9.0f;
            const float start_x = voice_card_.x + 12.0f + r;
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
                    draw_txt(init.c_str(), cx - r, cy - r, r * 2.0f, r * 2.0f, 7.5f, true, false, 1, 0xFFFFFFFF);
                }
                if (d->stroke_circle) {
                    d->stroke_circle(ctx, cx, cy, r + 0.6f, m->speaking ? 1.6f : 1.0f,
                                     m->speaking ? p.green : p.bg_card);
                }
            }
            telem_x = start_x + static_cast<float>(show_n - 1) * step + r + 7.0f;
        }

        const char* transport_lbl = "OFFLINE";
        if (snap->bridge_connected || snap->transport == TransportKind::LocalBridge) {
            transport_lbl = "BRIDGE";
        } else if (snap->rpc_connected || snap->transport == TransportKind::LocalRpc) {
            transport_lbl = "RPC";
        } else if (snap->wasapi_available || snap->transport == TransportKind::WasapiOnly) {
            transport_lbl = "WASAPI";
        }

        const int p_ms = snap->ping.last_ping > 0 ? snap->ping.last_ping : snap->ping.average_ping;
        const float telem_max_w = std::max(24.0f, (btn_leave_.x - 8.0f) - telem_x);
        if (p_ms > 0) {
            char pbuf[20];
            std::snprintf(pbuf, sizeof(pbuf), "%dms", p_ms);
            float pw = 0.0f;
            float ph = 0.0f;
            if (d->draw_api_version >= 4 && d->measure_text) {
                d->measure_text(ctx, pbuf, 10.0f, 1, 1, telem_max_w, &pw, &ph);
                pw = std::min(pw + 2.0f, telem_max_w);
            } else {
                pw = std::min(static_cast<float>(std::strlen(pbuf)) * 6.5f + 2.0f, telem_max_w);
            }
            draw_txt(pbuf, telem_x, line2_y, pw, 18.0f, 10.0f, true, true, 0, ping_color(p, p_ms));
            const float rem_w = telem_max_w - pw;
            if (rem_w > 12.0f) {
                char tbuf[32];
                std::snprintf(tbuf, sizeof(tbuf), " · %s", transport_lbl);
                draw_txt(tbuf, telem_x + pw, line2_y, rem_w, 18.0f, 10.0f, false, true, 0, p.text_secondary);
            }
        } else {
            char tbuf[32];
            std::snprintf(tbuf, sizeof(tbuf), "-- · %s", transport_lbl);
            draw_txt(tbuf, telem_x, line2_y, telem_max_w, 18.0f, 10.0f, false, true, 0, p.text_secondary);
        }

        // Right button: Leave ("Выйти") when in voice, else Channels ("Каналы") pill
        const bool lhov = (hovered == DockZone::Leave);
        const bool lprs = lhov && (pressed_zone_ == DockZone::Leave);
        if (snap->in_voice) {
            const uint32_t bg = lprs ? p.red : (lhov ? p.red_dark : p.red_soft);
            const uint32_t brd = (lhov || lprs) ? p.red : p.red_border;
            const uint32_t fg = (lhov || lprs) ? 0xFFFFFFFF : p.red;
            d->fill_rounded_rect(ctx, btn_leave_.x, btn_leave_.y, btn_leave_.w, btn_leave_.h, 8.0f, bg);
            d->stroke_rounded_rect(ctx, btn_leave_.x + 0.5f, btn_leave_.y + 0.5f,
                                   btn_leave_.w - 1.0f, btn_leave_.h - 1.0f, 8.0f, 1.0f, brd);
            icons::draw_disconnect(d, btn_leave_.x + 15.0f, btn_leave_.y + btn_leave_.h * 0.5f, 11.5f, fg);
            draw_txt("Выйти", btn_leave_.x + 24.0f, btn_leave_.y, btn_leave_.w - 28.0f, btn_leave_.h,
                     10.5f, true, false, 0, fg);
        } else {
            const uint32_t bg = lprs ? p.bg_pressed : (lhov ? p.bg_hover : p.bg_elevated);
            const uint32_t brd = lhov ? p.border_strong : p.border;
            const uint32_t fg = lhov ? p.text_primary : p.text_secondary;
            d->fill_rounded_rect(ctx, btn_leave_.x, btn_leave_.y, btn_leave_.w, btn_leave_.h, 8.0f, bg);
            d->stroke_rounded_rect(ctx, btn_leave_.x + 0.5f, btn_leave_.y + 0.5f,
                                   btn_leave_.w - 1.0f, btn_leave_.h - 1.0f, 8.0f, 1.0f, brd);
            draw_txt("Каналы", btn_leave_.x + 4.0f, btn_leave_.y, btn_leave_.w - 8.0f, btn_leave_.h,
                     10.5f, true, false, 1, fg);
        }
    }

    // === 2. 3-Button Segmented Control Row (y = 74, h = 36) ===
    auto draw_seg_btn = [&](const RectF& r, DockZone zone,
                            uint32_t bg_idle, uint32_t bg_hov, uint32_t bg_prs,
                            uint32_t brd_idle, uint32_t brd_hov) {
        const bool hov = (hovered == zone);
        const bool prs = hov && (pressed_zone_ == zone);
        const uint32_t bg = prs ? bg_prs : (hov ? bg_hov : bg_idle);
        const uint32_t brd = hov ? brd_hov : brd_idle;
        d->fill_rounded_rect(ctx, r.x, r.y, r.w, r.h, 9.0f, bg);
        d->stroke_rounded_rect(ctx, r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, 9.0f, 1.0f, brd);
    };

    // Mic ("Микро")
    {
        const bool muted = snap->self_mute || snap->self_deaf;
        if (muted) {
            draw_seg_btn(btn_mic_, DockZone::Mic,
                         p.red_soft, with_alpha(p.red, 0x3D), with_alpha(p.red, 0x52),
                         p.red_border, p.red);
        } else {
            draw_seg_btn(btn_mic_, DockZone::Mic,
                         p.bg_elevated, p.bg_hover, p.bg_pressed,
                         p.border, p.border_strong);
        }
        const uint32_t fg = muted ? p.red : p.text_primary;
        icons::draw_mic(d, btn_mic_.x + 19.0f, btn_mic_.y + btn_mic_.h * 0.5f, 14.0f, fg, muted, p.red);
        draw_txt("Микро", btn_mic_.x + 31.0f, btn_mic_.y, btn_mic_.w - 35.0f, btn_mic_.h,
                 11.0f, true, false, 0, fg);
    }

    // Deaf ("Звук")
    {
        const bool deaf = snap->self_deaf;
        if (deaf) {
            draw_seg_btn(btn_deaf_, DockZone::Deaf,
                         p.red_soft, with_alpha(p.red, 0x3D), with_alpha(p.red, 0x52),
                         p.red_border, p.red);
        } else {
            draw_seg_btn(btn_deaf_, DockZone::Deaf,
                         p.bg_elevated, p.bg_hover, p.bg_pressed,
                         p.border, p.border_strong);
        }
        const uint32_t fg = deaf ? p.red : p.text_primary;
        icons::draw_headphones(d, btn_deaf_.x + 21.0f, btn_deaf_.y + btn_deaf_.h * 0.5f, 14.0f, fg, deaf, p.red);
        draw_txt("Звук", btn_deaf_.x + 34.0f, btn_deaf_.y, btn_deaf_.w - 38.0f, btn_deaf_.h,
                 11.0f, true, false, 0, fg);
    }

    // Stream ("LIVE" / "Стрим")
    {
        const bool live = snap->streaming;
        const bool open = (bubble_.is_open() && bubble_.active_kind() == BubbleKind::ScreenShare);
        uint32_t fg = p.text_primary;
        if (live) {
            draw_seg_btn(btn_stream_, DockZone::Stream,
                         p.green_soft, with_alpha(p.green, 0x38), with_alpha(p.green, 0x4C),
                         p.green_border, p.green);
            fg = p.green;
        } else if (open) {
            draw_seg_btn(btn_stream_, DockZone::Stream,
                         p.accent_soft, with_alpha(p.accent, 0x42), with_alpha(p.accent, 0x58),
                         p.accent_border, p.accent_hover);
            fg = p.accent_text;
        } else {
            draw_seg_btn(btn_stream_, DockZone::Stream,
                         p.bg_elevated, p.bg_hover, p.bg_pressed,
                         p.border, p.border_strong);
        }
        icons::draw_screen_share(d, btn_stream_.x + 19.0f, btn_stream_.y + btn_stream_.h * 0.5f, 14.0f, fg, live, p.red);
        draw_txt(live ? "LIVE" : "Стрим", btn_stream_.x + 31.0f, btn_stream_.y, btn_stream_.w - 35.0f, btn_stream_.h,
                 11.0f, true, false, 0, fg);
    }

    // === 3. WASAPI Volume Card (y = 118, h = 56) ===
    {
        const bool vol_hov = (hovered == DockZone::Volume || hovered == DockZone::VolMute || hovered == DockZone::VolPct);
        d->fill_rounded_rect(ctx, vol_card_.x, vol_card_.y, vol_card_.w, vol_card_.h, 10.0f, p.bg_card);
        d->stroke_rounded_rect(ctx, vol_card_.x + 0.5f, vol_card_.y + 0.5f,
                               vol_card_.w - 1.0f, vol_card_.h - 1.0f, 10.0f, 1.0f,
                               vol_hov ? p.border_strong : p.border);

        const bool mute_left_hov = (hovered == DockZone::VolMute);
        const bool mute_pct_hov  = (hovered == DockZone::VolPct);
        const bool mute_hov = mute_left_hov || mute_pct_hov;
        const bool mute_prs = (mute_left_hov && pressed_zone_ == DockZone::VolMute) ||
                              (mute_pct_hov  && pressed_zone_ == DockZone::VolPct);
        const bool vol_muted = snap->wasapi_muted;
        const float vol = std::clamp(snap->wasapi_volume, 0.0f, 1.0f);

        // Subtle pill feedback on whichever mute toggle hitbox is hovered
        if (mute_hov) {
            const RectF& target_rc = mute_pct_hov ? btn_vol_pct_ : btn_vol_mute_;
            d->fill_rounded_rect(ctx, target_rc.x, target_rc.y, target_rc.w, target_rc.h, 6.0f,
                                 mute_prs ? p.bg_pressed : p.bg_hover);
        }

        // Top-left: Speaker icon + "WASAPI"
        const float top_y = vol_card_.y + 7.0f;
        const uint32_t spk_col = vol_muted ? p.red : (mute_hov ? p.text_primary : p.text_secondary);
        icons::draw_volume(d, vol_card_.x + 19.0f, top_y + 9.0f, 13.0f, spk_col, vol, vol_muted, p.red);
        draw_txt("WASAPI", vol_card_.x + 31.0f, top_y, 70.0f, 18.0f, 11.0f, false, false, 0,
                 mute_hov ? p.text_primary : p.text_secondary);

        // Top-right: Clickable mono "85%" (p.green) or "MUTE" (p.red)
        char vbuf[16];
        if (vol_muted) {
            std::snprintf(vbuf, sizeof(vbuf), "MUTE");
        } else {
            const int pct = static_cast<int>(std::round(vol * 100.0f));
            std::snprintf(vbuf, sizeof(vbuf), "%d%%", pct);
        }
        draw_txt(vbuf, btn_vol_pct_.x, top_y, btn_vol_pct_.w - 4.0f, 18.0f, 11.0f, true, true, 2,
                 vol_muted ? p.red : p.green);

        // Bottom track (y + 31, h = 18): 4.5px track + VU peak underlay + active bar + 5.5f white thumb
        const float track_h = 4.5f;
        const float track_r = 2.25f;
        const float ty = vol_track_.y + (vol_track_.h - track_h) * 0.5f;

        d->fill_rounded_rect(ctx, vol_track_.x, ty, vol_track_.w, track_h, track_r, 0xFF3A3A3A);

        const float peak = std::clamp(snap->wasapi_peak, 0.0f, 1.0f);
        if (!vol_muted && peak > 0.01f) {
            const float peak_w = std::max(track_h, vol_track_.w * peak);
            d->fill_rounded_rect(ctx, vol_track_.x, ty, peak_w, track_h, track_r, with_alpha(p.green, 0x55));
        }

        if (vol > 0.005f) {
            const float fill_w = std::max(track_h, vol_track_.w * vol);
            d->fill_rounded_rect(ctx, vol_track_.x, ty, fill_w, track_h, track_r, vol_muted ? p.red : p.green);
        }

        const float thumb_x = vol_track_.x + vol_track_.w * vol;
        const float thumb_y = ty + track_h * 0.5f;
        if (d->fill_circle) {
            d->fill_circle(ctx, thumb_x, thumb_y, 5.5f, 0xFFFFFFFF);
        }
        if (d->stroke_circle) {
            d->stroke_circle(ctx, thumb_x, thumb_y, 5.5f, 1.5f, p.bg_input);
        }
    }

    // === 4. Split Footer Row (y = h - 40, h = 30) ===
    {
        // Left: "Discord ↗"
        const bool dhov = (hovered == DockZone::OpenDiscord);
        const bool dprs = dhov && (pressed_zone_ == DockZone::OpenDiscord);
        d->fill_rounded_rect(ctx, btn_open_discord_.x, btn_open_discord_.y,
                             btn_open_discord_.w, btn_open_discord_.h, 8.0f,
                             dprs ? p.bg_pressed : (dhov ? p.bg_hover : p.bg_elevated));
        d->stroke_rounded_rect(ctx, btn_open_discord_.x + 0.5f, btn_open_discord_.y + 0.5f,
                               btn_open_discord_.w - 1.0f, btn_open_discord_.h - 1.0f, 8.0f, 1.0f,
                               dhov ? p.border_strong : p.border);
        draw_txt("Discord ↗", btn_open_discord_.x + 6.0f, btn_open_discord_.y,
                 btn_open_discord_.w - 12.0f, btn_open_discord_.h, 11.0f, true, false, 1,
                 dhov ? p.text_primary : p.text_secondary);

        // Right: Profile / Auth button
        const bool shov = (hovered == DockZone::Setup);
        const bool sprs = shov && (pressed_zone_ == DockZone::Setup);
        d->fill_rounded_rect(ctx, btn_setup_.x, btn_setup_.y, btn_setup_.w, btn_setup_.h, 8.0f,
                             sprs ? p.accent_hover : (shov ? p.accent : p.accent_soft));
        d->stroke_rounded_rect(ctx, btn_setup_.x + 0.5f, btn_setup_.y + 0.5f,
                               btn_setup_.w - 1.0f, btn_setup_.h - 1.0f, 8.0f, 1.0f,
                               shov ? p.accent_hover : p.accent_border);

        const uint32_t sfg = shov ? 0xFFFFFFFF : p.accent_text;
        if (snap->oauth_logged_in && !snap->self_username.empty()) {
            std::string slbl = "@" + snap->self_username + " · Профиль";
            draw_txt(slbl.c_str(), btn_setup_.x + 6.0f, btn_setup_.y, btn_setup_.w - 12.0f, btn_setup_.h,
                     11.0f, true, false, 1, sfg);
        } else if (snap->bridge_connected) {
            draw_txt("Bridge · Профиль", btn_setup_.x + 6.0f, btn_setup_.y, btn_setup_.w - 12.0f, btn_setup_.h,
                     11.0f, true, false, 1, sfg);
        } else if (snap->oauth_logged_in) {
            draw_txt("Профиль", btn_setup_.x + 6.0f, btn_setup_.y, btn_setup_.w - 12.0f, btn_setup_.h,
                     11.0f, true, false, 1, sfg);
        } else {
            draw_txt("Войти в Discord", btn_setup_.x + 6.0f, btn_setup_.y, btn_setup_.w - 12.0f, btn_setup_.h,
                     11.0f, true, false, 1, sfg);
        }
    }
}

void DockTabView::handle_click(float x, float y, float w, float h) {
    if (w > 10.0f && h > 10.0f) {
        compute_layout(w, h);
    }

    auto make_dock_anchor = [&]() -> BubbleAnchor {
        POINT cur{};
        GetCursorPos(&cur);
        BubbleAnchor a{};
        a.dpi_scale = 1.0f;
        if (api_ && api_->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api_->get_host_env) {
            OvergridHostEnvV4 env{};
            env.struct_size = sizeof(env);
            if (api_->get_host_env(api_->host_handle, &env) && env.dpi_scale > 0.2f) a.dpi_scale = env.dpi_scale;
        }
        a.tile_screen_px = {
            cur.x - static_cast<int>(std::round(x * a.dpi_scale)),
            cur.y - static_cast<int>(std::round(y * a.dpi_scale)),
            cur.x + static_cast<int>(std::round((w - x) * a.dpi_scale)),
            cur.y + static_cast<int>(std::round((h - y) * a.dpi_scale))
        };
        return a;
    };

    const DockZone z = hit_test(x, y);
    switch (z) {
        case DockZone::Leave: {
            auto snap = hub_.snapshot();
            if (snap->in_voice) {
                bubble_.hide(false);
                hub_.disconnect_voice();
            } else {
                bubble_.toggle(BubbleKind::Channels, make_dock_anchor(), last_pal_);
            }
            return;
        }
        case DockZone::VoiceCard: {
            auto snap = hub_.snapshot();
            if (!snap->oauth_logged_in && !snap->bridge_connected) {
                bubble_.toggle(BubbleKind::Auth, make_dock_anchor(), last_pal_);
            } else {
                bubble_.toggle(BubbleKind::Channels, make_dock_anchor(), last_pal_);
            }
            return;
        }
        case DockZone::Mic:
            hub_.toggle_mute();
            if (bubble_.is_open()) bubble_.bring_to_front(true);
            return;
        case DockZone::Deaf:
            hub_.toggle_deaf();
            if (bubble_.is_open()) bubble_.bring_to_front(true);
            return;
        case DockZone::Stream:
            bubble_.toggle(BubbleKind::ScreenShare, make_dock_anchor(), last_pal_);
            return;
        case DockZone::VolMute:
        case DockZone::VolPct:
            hub_.toggle_wasapi_mute();
            if (bubble_.is_open()) bubble_.bring_to_front(true);
            return;
        case DockZone::Volume:
            if (vol_track_.w > 1.0f) {
                float t = std::clamp((x - vol_track_.x) / vol_track_.w, 0.0f, 1.0f);
                hub_.set_wasapi_volume(t);
                if (bubble_.is_open()) bubble_.bring_to_front(true);
            }
            return;
        case DockZone::OpenDiscord:
            UiaScreenShare::focus_discord_window();
            return;
        case DockZone::Setup:
            bubble_.toggle(BubbleKind::Auth, make_dock_anchor(), last_pal_);
            return;
        default:
            return;
    }
}

int DockTabView::on_pointer(const OvergridPointerEvent* ev) {
    if (!ev) return 0;

    if (ev->width > 10.0f && ev->height > 10.0f) {
        compute_layout(ev->width, ev->height);
    }

    if (ev->kind == OVERGRID_POINTER_MOVE) {
        pointer_x_ = ev->local_x;
        pointer_y_ = ev->local_y;
        pointer_dirty_ = true;
        if ((ev->buttons_down & 1u) && pressed_zone_ == DockZone::Volume) {
            float t = std::clamp((ev->local_x - vol_track_.x) / std::max(1.0f, vol_track_.w), 0.0f, 1.0f);
            hub_.set_wasapi_volume(t);
            request_redraw();
            return 1;
        }
        DockZone z = hit_test(ev->local_x, ev->local_y);
        bool changed = (z != hovered_zone_);
        hovered_zone_ = z;
        if (pressed_zone_ != DockZone::None && !(ev->buttons_down & 1u)) {
            pressed_zone_ = DockZone::None;
            changed = true;
        }
        if (changed) {
            request_redraw();
        }
        return 0;
    }

    if (ev->kind == OVERGRID_POINTER_LEAVE || ev->kind == OVERGRID_POINTER_CANCEL) {
        bool changed = (hovered_zone_ != DockZone::None || pressed_zone_ != DockZone::None);
        hovered_zone_ = DockZone::None;
        pressed_zone_ = DockZone::None;
        pointer_x_ = -10000.0f;
        pointer_y_ = -10000.0f;
        pointer_dirty_ = true;
        if (changed) request_redraw();
        return 0;
    }

    if (ev->kind == OVERGRID_POINTER_UP) {
        if (pressed_zone_ != DockZone::None) {
            pressed_zone_ = DockZone::None;
            pointer_x_ = ev->local_x;
            pointer_y_ = ev->local_y;
            pointer_dirty_ = true;
            request_redraw();
        }
        return 0;
    }

    if (ev->kind == OVERGRID_POINTER_DOWN || ev->kind == OVERGRID_POINTER_DOUBLE_CLICK) {
        if (ev->button == OVERGRID_BTN_LEFT) {
            DockZone z = hit_test(ev->local_x, ev->local_y);
            hovered_zone_ = z;
            pressed_zone_ = z;
            pointer_x_ = ev->local_x;
            pointer_y_ = ev->local_y;
            pointer_dirty_ = true;
            if ((ev->modifiers & OVERGRID_MOD_SHIFT) && z == DockZone::Stream) {
                bubble_.hide(true);
                hub_.quick_toggle_screen_share();
                request_redraw();
                return 1;
            }
            handle_click(ev->local_x, ev->local_y, ev->width, ev->height);
            request_redraw();
            return 1;
        }
        if (ev->button == OVERGRID_BTN_MIDDLE && btn_stream_.contains(ev->local_x, ev->local_y)) {
            bubble_.hide(true);
            hub_.quick_toggle_screen_share();
            request_redraw();
            return 1;
        }
    }
    return 0;
}

int DockTabView::on_click_legacy(float x, float y, float w, float h) {
    handle_click(x, y, w, h);
    return 1;
}

int DockTabView::on_wheel(float /*x*/, float /*y*/, float /*dx*/, float dy, uint32_t /*mods*/) {
    if (std::fabs(dy) < 0.001f) return 0;
    hub_.adjust_master_volume(dy > 0.0f ? 0.05f : -0.05f);
    request_redraw();
    return 1;
}

} // namespace ogd
