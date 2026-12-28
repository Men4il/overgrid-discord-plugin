#include "ui/dock_tab.hpp"
#include "ui/icons.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace ogd {

DockTabView::DockTabView(const OvergridHostApi* api, DiscordHub& hub, BubbleWindow& bubble)
    : api_(api), hub_(hub), bubble_(bubble) {}

void DockTabView::request_redraw() const {
    if (api_ && api_->request_redraw) {
        api_->request_redraw(api_->host_handle);
    }
}

DockTabView::DockZone DockTabView::hit_test(float x, float y) const {
    if (btn_mic_.contains(x, y))    return DockZone::Mic;
    if (btn_deaf_.contains(x, y))   return DockZone::Deaf;
    if (btn_stream_.contains(x, y)) return DockZone::Stream;
    if (btn_leave_.contains(x, y))  return DockZone::Leave;
    if (vol_track_.contains(x, y))  return DockZone::Volume;
    if (btn_setup_.contains(x, y))  return DockZone::Setup;
    return DockZone::None;
}

void DockTabView::render_icon(float w, float h, int is_active, int is_hovered, const OvergridDrawApi* d) {
    if (!d || !d->internal_ctx) return;
    const UiPalette& p = palette_cache_.get(d);
    auto snap = hub_.snapshot();

    float cx = w * 0.5f;
    float cy = h * 0.5f;
    float s = std::min(w, h) * 0.54f;

    uint32_t glyph_col = is_active ? p.accent : (is_hovered ? p.text_primary : p.text_secondary);
    icons::draw_discord_mark(d, cx, cy, s, glyph_col, p.bg_surface);

    // Live status dot on the corner of the DockBar icon
    if (d->fill_circle) {
        if (snap->self_mute || snap->self_deaf) {
            d->fill_circle(d->internal_ctx, cx + s * 0.42f, cy + s * 0.34f, 3.3f, p.red);
        } else if (snap->in_voice) {
            d->fill_circle(d->internal_ctx, cx + s * 0.42f, cy + s * 0.34f, 3.3f, p.green);
        }
    }
}

void DockTabView::render_drawer(float w, float h, const OvergridDrawApi* d) {
    if (!d || !d->internal_ctx) return;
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

    // Layout interactive hitboxes first so hover & cursor are exact on every frame
    float y = 58.0f;
    float gap = 6.0f;
    float bw = (w - 28.0f - gap * 3.0f) / 4.0f;
    float bh = 36.0f;
    btn_mic_    = { 14, y, bw, bh };
    btn_deaf_   = { 14 + (bw + gap) * 1, y, bw, bh };
    btn_stream_ = { 14 + (bw + gap) * 2, y, bw, bh };
    btn_leave_  = { 14 + (bw + gap) * 3, y, bw, bh };
    float vy = 104.0f;
    vol_track_  = { 14, vy + 20, w - 28, 18 };
    btn_setup_  = { 14, h - 38.0f, w - 28.0f, 28.0f };

    float hx = pointer_dirty_ ? pointer_x_ : d->hover_x;
    float hy = pointer_dirty_ ? pointer_y_ : d->hover_y;
    pointer_dirty_ = false;
    DockZone hovered = hit_test(hx, hy);
    hovered_zone_ = hovered;
    if (hovered == DockZone::None && d->hover_x <= -9000.0f) {
        pressed_zone_ = DockZone::None;
    }

    if (d->draw_api_version >= 4 && d->set_cursor) {
        d->set_cursor(ctx, hovered != DockZone::None ? OVERGRID_CURSOR_HAND : OVERGRID_CURSOR_ARROW);
    }

    // Header
    draw_txt("Discord", 14, 10, 110, 22, 14.0f, true, false, 0, p.text_primary);
    int p_ms = snap->ping.last_ping > 0 ? snap->ping.last_ping : snap->ping.average_ping;
    if (snap->in_voice && p_ms > 0) {
        std::string st = snap->channel_name + " · " + std::to_string(p_ms) + "ms";
        draw_txt(st.c_str(), 14, 32, w - 28, 18, 11.0f, false, false, 0, p.green);
    } else {
        const char* st = snap->in_voice ? snap->channel_name.c_str() : snap->status_text.c_str();
        draw_txt(st, 14, 32, w - 28, 18, 11.0f, false, false, 0, snap->in_voice ? p.green : p.text_secondary);
    }

    // 4 quick buttons
    auto draw_btn = [&](const RectF& r, DockZone zone, bool active, uint32_t act_bg) {
        bool hov = (hovered == zone);
        bool prs = hov && (pressed_zone_ == zone);
        uint32_t bg = active ? act_bg : (prs ? p.bg_pressed : (hov ? p.bg_hover : p.bg_elevated));
        d->fill_rounded_rect(ctx, r.x, r.y, r.w, r.h, 8.0f, bg);
        if (active || hov) {
            d->stroke_rounded_rect(ctx, r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, 8.0f, 1.0f,
                                   active ? with_alpha(act_bg, hov ? 0xDD : 0xAA) : p.border_strong);
        }
    };

    bool muted = snap->self_mute || snap->self_deaf;
    draw_btn(btn_mic_, DockZone::Mic, muted, p.red_soft);
    icons::draw_mic(d, btn_mic_.x + bw * 0.5f, btn_mic_.y + bh * 0.5f, 15.0f, muted ? p.red : p.text_primary, muted, p.red);

    draw_btn(btn_deaf_, DockZone::Deaf, snap->self_deaf, p.red_soft);
    icons::draw_headphones(d, btn_deaf_.x + bw * 0.5f, btn_deaf_.y + bh * 0.5f, 15.0f, snap->self_deaf ? p.red : p.text_primary, snap->self_deaf, p.red);

    draw_btn(btn_stream_, DockZone::Stream, snap->streaming, p.green_soft);
    icons::draw_screen_share(d, btn_stream_.x + bw * 0.5f, btn_stream_.y + bh * 0.5f, 15.0f, snap->streaming ? p.green : p.text_primary, snap->streaming, p.red);

    draw_btn(btn_leave_, DockZone::Leave, snap->in_voice, p.red_soft);
    icons::draw_disconnect(d, btn_leave_.x + bw * 0.5f, btn_leave_.y + bh * 0.5f, 15.0f, snap->in_voice ? p.red : p.text_muted);

    // Master Volume Slider (WASAPI)
    int pct = static_cast<int>(std::round(snap->wasapi_volume * 100.0f));
    draw_txt("Громкость Discord", 14, vy, w - 70, 16, 11.0f, false, false, 0, p.text_secondary);
    char vbuf[16];
    if (snap->wasapi_muted) std::snprintf(vbuf, sizeof(vbuf), "MUTE");
    else std::snprintf(vbuf, sizeof(vbuf), "%d%%", pct);
    draw_txt(vbuf, w - 62, vy, 48, 16, 10.5f, true, true, 2, snap->wasapi_muted ? p.red : p.text_primary);

    float ty = vol_track_.y + 6.5f;
    d->fill_rounded_rect(ctx, vol_track_.x, ty, vol_track_.w, 5.0f, 2.5f, 0xFF2D313D);
    float fw = std::max(5.0f, vol_track_.w * std::clamp(snap->wasapi_volume, 0.0f, 1.0f));
    d->fill_rounded_rect(ctx, vol_track_.x, ty, fw, 5.0f, 2.5f, snap->wasapi_muted ? p.red : p.green);
    if (d->fill_circle) {
        d->fill_circle(ctx, vol_track_.x + vol_track_.w * std::clamp(snap->wasapi_volume, 0.0f, 1.0f), ty + 2.5f, 5.5f, 0xFFFFFFFF);
    }

    // Bottom RPC Setup / Status button
    bool shov = (hovered == DockZone::Setup);
    d->fill_rounded_rect(ctx, btn_setup_.x, btn_setup_.y, btn_setup_.w, btn_setup_.h, 8.0f,
                         shov ? p.accent : p.accent_soft);
    if (snap->bridge_connected) {
        draw_txt("Bridge активен · Аккаунт", btn_setup_.x, btn_setup_.y, btn_setup_.w, btn_setup_.h, 11.5f, true, false, 1, 0xFFFFFFFF);
    } else if (snap->oauth_logged_in) {
        if (snap->self_username.empty()) {
            draw_txt("Аккаунт Discord", btn_setup_.x, btn_setup_.y, btn_setup_.w, btn_setup_.h, 11.5f, true, false, 1, 0xFFFFFFFF);
        } else {
            std::string slbl = "@" + snap->self_username + " · Аккаунт";
            draw_txt(slbl.c_str(), btn_setup_.x, btn_setup_.y, btn_setup_.w, btn_setup_.h, 11.5f, true, false, 1, 0xFFFFFFFF);
        }
    } else {
        draw_txt("Войти через Discord", btn_setup_.x, btn_setup_.y, btn_setup_.w, btn_setup_.h, 11.5f, true, false, 1, 0xFFFFFFFF);
    }
}

void DockTabView::handle_click(float x, float y, float w, float h) {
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

    if (btn_mic_.contains(x, y)) {
        hub_.toggle_mute();
        if (bubble_.is_open()) bubble_.bring_to_front(true);
        return;
    }
    if (btn_deaf_.contains(x, y)) {
        hub_.toggle_deaf();
        if (bubble_.is_open()) bubble_.bring_to_front(true);
        return;
    }
    if (btn_stream_.contains(x, y)) {
        bubble_.toggle(BubbleKind::ScreenShare, make_dock_anchor(), last_pal_);
        return;
    }
    if (btn_leave_.contains(x, y)) {
        hub_.disconnect_voice();
        return;
    }
    if (vol_track_.contains(x, y) && vol_track_.w > 1.0f) {
        float t = std::clamp((x - vol_track_.x) / vol_track_.w, 0.0f, 1.0f);
        hub_.set_wasapi_volume(t);
        if (bubble_.is_open()) bubble_.bring_to_front(true);
        return;
    }
    if (btn_setup_.contains(x, y)) {
        bubble_.toggle(BubbleKind::Auth, make_dock_anchor(), last_pal_);
        return;
    }
}

int DockTabView::on_pointer(const OvergridPointerEvent* ev) {
    if (!ev) return 0;

    if (ev->kind == OVERGRID_POINTER_MOVE) {
        pointer_x_ = ev->local_x;
        pointer_y_ = ev->local_y;
        pointer_dirty_ = true;
        if ((ev->buttons_down & 1u) && (pressed_zone_ == DockZone::Volume || vol_track_.contains(ev->local_x, ev->local_y))) {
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

    if (ev->kind == OVERGRID_POINTER_DOWN) {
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
