#pragma once

#include "overgrid_plugin_sdk.h"
#include <d2d1.h>
#include <cstdint>

namespace ogd {

struct UiPalette {
    uint32_t bg_surface     = 0xEB15171D;
    uint32_t bg_elevated    = 0xFF1E2028;
    uint32_t bg_hover       = 0xFF2A2D38;
    uint32_t bg_pressed     = 0xFF343846;
    uint32_t border         = 0x26FFFFFF;
    uint32_t border_strong  = 0x42FFFFFF;
    uint32_t text_primary   = 0xFFF2F3F5;
    uint32_t text_secondary = 0xFF98A0AB;
    uint32_t text_muted     = 0xFF6B7280;

    uint32_t accent         = 0xFF5865F2; // Discord Blurple
    uint32_t accent_soft    = 0x335865F2;
    uint32_t green          = 0xFF23A55A; // Connected / Speaking / Good Ping
    uint32_t green_soft     = 0x3023A55A;
    uint32_t amber          = 0xFFF0B232; // Medium Ping / Warning
    uint32_t amber_soft     = 0x30F0B232;
    uint32_t red            = 0xFFF23F43; // Muted / Deafened / Leave / Bad Ping
    uint32_t red_soft       = 0x33F23F43;
};

inline uint32_t with_alpha(uint32_t argb, uint8_t alpha) {
    return (static_cast<uint32_t>(alpha) << 24) | (argb & 0x00FFFFFFu);
}

inline int color_luma(uint32_t argb) {
    int r = static_cast<int>((argb >> 16) & 0xFF);
    int g = static_cast<int>((argb >> 8)  & 0xFF);
    int b = static_cast<int>(argb         & 0xFF);
    return (r * 299 + g * 587 + b * 114) / 1000;
}

inline uint32_t probe_theme_tokens(const OvergridDrawApi* draw, uint32_t sentinel,
                                   const char* const* names, size_t count,
                                   uint32_t fallback, int min_luma, int max_luma) {
    if (!draw || !draw->get_theme_color || !draw->internal_ctx) return fallback;
    for (size_t i = 0; i < count; ++i) {
        uint32_t c = draw->get_theme_color(draw->internal_ctx, names[i]);
        if ((c & 0xFF000000u) == 0) continue;
        if (c == sentinel) continue;
        int luma = color_luma(c);
        if (luma < min_luma || luma > max_luma) continue;
        return c;
    }
    return fallback;
}

inline UiPalette resolve_palette(const OvergridDrawApi* draw) {
    UiPalette p;
    if (!draw || !draw->get_theme_color || !draw->internal_ctx) return p;

    // Detect host's unknown-token fallback (often 0xFFFFFFFF or 0x00000000)
    uint32_t sentinel = draw->get_theme_color(draw->internal_ctx, "__ogd_unknown_probe__");

    static const char* kSurface[] = { "surface", "tile_bg", "panel_bg", "window_bg", "bg_surface", "Surface" };
    static const char* kCard[]    = { "card", "card_bg", "surface_elevated", "control_bg", "button_bg", "Card" };
    static const char* kHover[]   = { "hover", "hover_bg", "control_hover", "button_hover", "Hover" };
    static const char* kBorder[]  = { "border", "stroke", "divider", "Border" };
    static const char* kTextPri[] = { "text", "text_primary", "fg", "foreground", "TextPrimary" };
    static const char* kTextSec[] = { "text_secondary", "text_muted", "fg_muted", "TextSecondary" };
    static const char* kAccent[]  = { "accent", "primary", "brand", "Accent" };

    // Enforce dark glass surface & readable light text regardless of host theme quirks
    p.bg_surface     = with_alpha(probe_theme_tokens(draw, sentinel, kSurface, 6, p.bg_surface, 4, 72), 0xEE);
    p.bg_elevated    = with_alpha(probe_theme_tokens(draw, sentinel, kCard,    6, p.bg_elevated, 12, 92), 0xF2);
    p.bg_hover       = with_alpha(probe_theme_tokens(draw, sentinel, kHover,   5, p.bg_hover, 20, 115), 0xFA);
    p.border         = probe_theme_tokens(draw, sentinel, kBorder,  4, p.border, 0, 255);
    p.text_primary   = probe_theme_tokens(draw, sentinel, kTextPri, 5, p.text_primary, 175, 255);
    p.text_secondary = probe_theme_tokens(draw, sentinel, kTextSec, 4, p.text_secondary, 110, 220);

    uint32_t acc = probe_theme_tokens(draw, sentinel, kAccent, 4, p.accent, 45, 225);
    if ((acc & 0x00FFFFFFu) != 0 && acc != 0xFFFFFFFFu) {
        p.accent = acc;
        p.accent_soft = with_alpha(acc, 0x38);
    }
    return p;
}

// Caches resolved UiPalette to avoid up to 36 cross-DLL theme token lookups per render frame.
struct PaletteCache {
    UiPalette value{};
    double last_resolved_sec = -100.0;
    bool initialized = false;

    const UiPalette& get(const OvergridDrawApi* draw, double ttl_sec = 1.0) {
        if (!draw || !draw->get_theme_color || !draw->internal_ctx) return value;
        double now = draw->now_sec;
        bool expired = !initialized || (now > 0.0 && (now - last_resolved_sec) >= ttl_sec) || (now < last_resolved_sec);
        if (expired) {
            value = resolve_palette(draw);
            last_resolved_sec = now;
            initialized = true;
        }
        return value;
    }
};

inline D2D1_COLOR_F argb_to_d2d(uint32_t argb) {
    return D2D1::ColorF(
        static_cast<float>((argb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((argb >> 8)  & 0xFF) / 255.0f,
        static_cast<float>(argb         & 0xFF) / 255.0f,
        static_cast<float>((argb >> 24) & 0xFF) / 255.0f);
}

inline uint32_t ping_color(const UiPalette& p, int ping_ms) {
    if (ping_ms <= 0) return p.text_muted;
    if (ping_ms < 75) return p.green;
    if (ping_ms < 150) return p.amber;
    return p.red;
}

} // namespace ogd
