#pragma once

#include "overgrid_plugin_sdk.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ogd::icons {

// Crisp vector icons drawn directly with OvergridDrawApi primitives (no emoji font blur)

inline void draw_mic(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col, bool muted, uint32_t strike_col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    float w = s * 0.34f;
    float h = s * 0.54f;
    d->fill_rounded_rect(ctx, cx - w * 0.5f, cy - s * 0.44f, w, h, w * 0.5f, col);
    if (d->draw_line) {
        float lw = std::fmax(1.4f, s * 0.105f);
        float uw = s * 0.35f;
        float uy0 = cy - s * 0.06f;
        float uy1 = cy + s * 0.21f;
        d->draw_line(ctx, cx - uw, uy0, cx - uw, uy1 - s * 0.06f, lw, col);
        d->draw_line(ctx, cx + uw, uy0, cx + uw, uy1 - s * 0.06f, lw, col);
        d->draw_line(ctx, cx - uw, uy1 - s * 0.06f, cx - uw * 0.45f, uy1 + s * 0.04f, lw, col);
        d->draw_line(ctx, cx + uw, uy1 - s * 0.06f, cx + uw * 0.45f, uy1 + s * 0.04f, lw, col);
        d->draw_line(ctx, cx - uw * 0.45f, uy1 + s * 0.04f, cx + uw * 0.45f, uy1 + s * 0.04f, lw, col);
        d->draw_line(ctx, cx, uy1 + s * 0.04f, cx, cy + s * 0.42f, lw, col);
        d->draw_line(ctx, cx - s * 0.21f, cy + s * 0.42f, cx + s * 0.21f, cy + s * 0.42f, lw, col);
        if (muted) {
            d->draw_line(ctx, cx - s * 0.43f, cy - s * 0.41f, cx + s * 0.43f, cy + s * 0.41f, lw * 1.25f, strike_col);
        }
    }
}

inline void draw_headphones(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col, bool deaf, uint32_t strike_col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    float lw = std::fmax(1.5f, s * 0.11f);
    float r = s * 0.37f;
    if (d->draw_line) {
        const int segs = 10;
        for (int i = 0; i < segs; ++i) {
            float a0 = 3.1415926f + (3.1415926f * i) / segs;
            float a1 = 3.1415926f + (3.1415926f * (i + 1)) / segs;
            d->draw_line(ctx, cx + std::cos(a0) * r, cy + s * 0.04f + std::sin(a0) * r,
                              cx + std::cos(a1) * r, cy + s * 0.04f + std::sin(a1) * r, lw, col);
        }
    }
    float ew = s * 0.21f;
    float eh = s * 0.38f;
    d->fill_rounded_rect(ctx, cx - r - ew * 0.45f, cy + s * 0.02f, ew, eh, ew * 0.45f, col);
    d->fill_rounded_rect(ctx, cx + r - ew * 0.55f, cy + s * 0.02f, ew, eh, ew * 0.45f, col);
    if (deaf && d->draw_line) {
        d->draw_line(ctx, cx - s * 0.43f, cy - s * 0.40f, cx + s * 0.43f, cy + s * 0.41f, lw * 1.25f, strike_col);
    }
}

inline void draw_screen_share(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col, bool active, uint32_t dot_col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    float lw = std::fmax(1.4f, s * 0.105f);
    float mw = s * 0.86f;
    float mh = s * 0.58f;
    d->stroke_rounded_rect(ctx, cx - mw * 0.5f, cy - s * 0.40f, mw, mh, s * 0.11f, lw, col);
    if (d->draw_line) {
        d->draw_line(ctx, cx, cy + s * 0.18f, cx, cy + s * 0.38f, lw, col);
        d->draw_line(ctx, cx - s * 0.24f, cy + s * 0.38f, cx + s * 0.24f, cy + s * 0.38f, lw, col);
        d->draw_line(ctx, cx - s * 0.12f, cy - s * 0.02f, cx + s * 0.14f, cy - s * 0.22f, lw, col);
        d->draw_line(ctx, cx + s * 0.01f, cy - s * 0.22f, cx + s * 0.14f, cy - s * 0.22f, lw, col);
        d->draw_line(ctx, cx + s * 0.14f, cy - s * 0.22f, cx + s * 0.14f, cy - s * 0.09f, lw, col);
    }
    if (active && d->fill_circle) {
        d->fill_circle(ctx, cx + mw * 0.42f, cy - s * 0.36f, s * 0.13f, dot_col);
    }
}

inline void draw_volume(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col, float level_0_1, bool muted, uint32_t mute_col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    float lw = std::fmax(1.4f, s * 0.105f);
    d->fill_rounded_rect(ctx, cx - s * 0.42f, cy - s * 0.15f, s * 0.21f, s * 0.30f, s * 0.05f, col);
    if (d->fill_polygon) {
        float pts[8] = {
            cx - s * 0.24f, cy - s * 0.15f,
            cx + s * 0.02f, cy - s * 0.35f,
            cx + s * 0.02f, cy + s * 0.35f,
            cx - s * 0.24f, cy + s * 0.15f
        };
        d->fill_polygon(ctx, pts, 4, col);
    }
    if (d->draw_line) {
        if (muted || level_0_1 <= 0.01f) {
            d->draw_line(ctx, cx + s * 0.14f, cy - s * 0.16f, cx + s * 0.42f, cy + s * 0.16f, lw, mute_col);
            d->draw_line(ctx, cx + s * 0.42f, cy - s * 0.16f, cx + s * 0.14f, cy + s * 0.16f, lw, mute_col);
        } else {
            if (level_0_1 > 0.05f) {
                d->draw_line(ctx, cx + s * 0.16f, cy - s * 0.15f, cx + s * 0.22f, cy, lw, col);
                d->draw_line(ctx, cx + s * 0.22f, cy, cx + s * 0.16f, cy + s * 0.15f, lw, col);
            }
            if (level_0_1 > 0.45f) {
                d->draw_line(ctx, cx + s * 0.30f, cy - s * 0.27f, cx + s * 0.40f, cy, lw, col);
                d->draw_line(ctx, cx + s * 0.40f, cy, cx + s * 0.30f, cy + s * 0.27f, lw, col);
            }
        }
    }
}

inline void draw_users(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    if (d->fill_circle) {
        d->fill_circle(ctx, cx - s * 0.12f, cy - s * 0.20f, s * 0.17f, col);
        d->fill_circle(ctx, cx + s * 0.22f, cy - s * 0.14f, s * 0.13f, (col & 0x00FFFFFFu) | 0xB8000000u);
    }
    d->fill_rounded_rect(ctx, cx - s * 0.40f, cy + s * 0.04f, s * 0.56f, s * 0.32f, s * 0.14f, col);
    d->fill_rounded_rect(ctx, cx + s * 0.08f, cy + s * 0.08f, s * 0.34f, s * 0.26f, s * 0.12f, (col & 0x00FFFFFFu) | 0xA8000000u);
}

inline void draw_channels(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col) {
    if (!d || !d->internal_ctx || !d->draw_line) return;
    void* ctx = d->internal_ctx;
    float lw = std::fmax(1.5f, s * 0.12f);
    d->draw_line(ctx, cx - s * 0.36f, cy - s * 0.26f, cx + s * 0.36f, cy - s * 0.26f, lw, col);
    d->draw_line(ctx, cx - s * 0.36f, cy,            cx + s * 0.20f, cy,            lw, col);
    d->draw_line(ctx, cx - s * 0.36f, cy + s * 0.26f, cx + s * 0.36f, cy + s * 0.26f, lw, col);
}

inline void draw_disconnect(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    float lw = std::fmax(1.7f, s * 0.14f);
    if (d->draw_line) {
        d->draw_line(ctx, cx - s * 0.38f, cy + s * 0.09f, cx - s * 0.18f, cy - s * 0.11f, lw, col);
        d->draw_line(ctx, cx - s * 0.18f, cy - s * 0.11f, cx + s * 0.18f, cy - s * 0.11f, lw, col);
        d->draw_line(ctx, cx + s * 0.18f, cy - s * 0.11f, cx + s * 0.38f, cy + s * 0.09f, lw, col);
    }
    d->fill_rounded_rect(ctx, cx - s * 0.44f, cy + s * 0.03f, s * 0.22f, s * 0.18f, s * 0.06f, col);
    d->fill_rounded_rect(ctx, cx + s * 0.22f, cy + s * 0.03f, s * 0.22f, s * 0.18f, s * 0.06f, col);
}

inline void draw_ping_bars(const OvergridDrawApi* d, float x, float y, float h, int ping_ms, uint32_t active_col, uint32_t dim_col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    int bars = 0;
    if (ping_ms > 0) {
        bars = (ping_ms < 75) ? 3 : (ping_ms < 150 ? 2 : 1);
    }
    float bw = 2.6f;
    float gap = 1.8f;
    for (int i = 0; i < 3; ++i) {
        float bh = h * (0.42f + 0.29f * i);
        d->fill_rounded_rect(ctx, x + i * (bw + gap), y + (h - bh), bw, bh, 1.1f, (i < bars) ? active_col : dim_col);
    }
}

// Live voice equalizer micro-bars (2 or 3 animated bars for Pro Bento widget & DockBar Telemetry Pill)
inline void draw_eq_bars(const OvergridDrawApi* d, float x, float y, float h, int bar_count,
                         double now_sec, bool animate, uint32_t col) {
    if (!d || !d->internal_ctx || bar_count <= 0) return;
    void* ctx = d->internal_ctx;
    float bw = 2.0f;
    float gap = 1.8f;
    static constexpr float kBaseLevels[3] = { 0.55f, 0.92f, 0.65f };
    static constexpr float kPhases[3]     = { 0.0f, 1.9f, 3.7f };
    for (int i = 0; i < bar_count && i < 3; ++i) {
        float lvl = kBaseLevels[i];
        if (animate && now_sec > 0.0) {
            float wave = 0.5f + 0.5f * std::sin(static_cast<float>(now_sec * 6.5) + kPhases[i]);
            lvl = 0.30f + 0.70f * wave;
        }
        float bh = std::max(2.5f, h * lvl);
        d->fill_rounded_rect(ctx, x + i * (bw + gap), y + (h - bh), bw, bh, 1.0f, col);
    }
}

// Sculpted Clyde-inspired Discord mark with crisp silhouette + eyes
inline void draw_discord_mark(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col, uint32_t eye_col) {
    if (!d || !d->internal_ctx) return;
    void* ctx = d->internal_ctx;
    if (d->fill_polygon) {
        // Authentic Discord Clyde-like silhouette polygon
        float pts[28] = {
            cx - s * 0.24f, cy - s * 0.36f,
            cx - s * 0.08f, cy - s * 0.29f,
            cx + s * 0.08f, cy - s * 0.29f,
            cx + s * 0.24f, cy - s * 0.36f,
            cx + s * 0.42f, cy - s * 0.27f,
            cx + s * 0.49f, cy + s * 0.04f,
            cx + s * 0.45f, cy + s * 0.27f,
            cx + s * 0.24f, cy + s * 0.36f,
            cx + s * 0.14f, cy + s * 0.26f,
            cx - s * 0.14f, cy + s * 0.26f,
            cx - s * 0.24f, cy + s * 0.36f,
            cx - s * 0.45f, cy + s * 0.27f,
            cx - s * 0.49f, cy + s * 0.04f,
            cx - s * 0.42f, cy - s * 0.27f
        };
        d->fill_polygon(ctx, pts, 14, col);
    } else {
        d->fill_rounded_rect(ctx, cx - s * 0.44f, cy - s * 0.30f, s * 0.88f, s * 0.60f, s * 0.22f, col);
    }
    if (d->fill_circle) {
        d->fill_circle(ctx, cx - s * 0.16f, cy + s * 0.01f, s * 0.105f, eye_col);
        d->fill_circle(ctx, cx + s * 0.16f, cy + s * 0.01f, s * 0.105f, eye_col);
    }
}

inline void draw_external_arrow(const OvergridDrawApi* d, float cx, float cy, float s, uint32_t col) {
    if (!d || !d->internal_ctx || !d->draw_line) return;
    void* ctx = d->internal_ctx;
    float lw = std::fmax(1.2f, s * 0.12f);
    float r = s * 0.36f;
    d->draw_line(ctx, cx - r, cy + r, cx + r, cy - r, lw, col);
    d->draw_line(ctx, cx - r * 0.1f, cy - r, cx + r, cy - r, lw, col);
    d->draw_line(ctx, cx + r, cy - r, cx + r, cy + r * 0.1f, lw, col);
}

} // namespace ogd::icons
