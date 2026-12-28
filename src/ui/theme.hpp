#pragma once

#include "overgrid_plugin_sdk.h"
#include <d2d1.h>
#include <cstdint>

namespace ogd {

// Unified Overgrid Milanote Charcoal + Harmonized Discord Brand Accent palette.
// Matches Overgrid/src/core/theme.cpp tokens verbatim with Discord #5865F2 accent.
struct UiPalette {
    uint32_t bg_surface     = 0xF71D1D1D; // Overlay.Surface.Base
    uint32_t bg_card        = 0xF0232323; // Overlay.Surface.Card
    uint32_t bg_header      = 0xF5292929; // Overlay.Surface.Header
    uint32_t bg_elevated    = 0xFF2A2A2A; // Overlay.Control.Idle
    uint32_t bg_hover       = 0xFF3A3A3A; // Overlay.Control.Hover
    uint32_t bg_pressed     = 0xFF484848; // Overlay.Control.Pressed
    uint32_t bg_input       = 0xFF141414; // Deep recessed input / icon rail
    uint32_t bg_rail        = 0xFF161616; // Discord server icon rail

    uint32_t border         = 0x26FFFFFF; // Crisp subtle 1px border (~15%)
    uint32_t border_strong  = 0x4DFFFFFF; // Hover/active border (~30%)
    uint32_t border_bubble  = 0x3DFFFFFF; // Outer glass bubble border (~24%)

    uint32_t text_primary   = 0xFFF0F0F0; // Overlay.Text.Primary
    uint32_t text_secondary = 0xFF9A9A9A; // Overlay.Text.Secondary
    uint32_t text_muted     = 0xFF666666; // Overlay.Text.Muted

    uint32_t accent         = 0xFF5865F2; // Harmonized Discord Blurple
    uint32_t accent_hover   = 0xFF6D78F6; // Hover Blurple
    uint32_t accent_soft    = 0x2E5865F2; // Soft Blurple pill fill (~18%)
    uint32_t accent_border  = 0x735865F2; // Blurple outline (~45%)
    uint32_t accent_text    = 0xFF818CF8; // High-contrast lavender text on dark

    uint32_t green          = 0xFF4ADE80; // Overlay.Success.Brush
    uint32_t green_soft     = 0x264ADE80; // ~15%
    uint32_t green_border   = 0x664ADE80; // ~40%

    uint32_t amber          = 0xFFFBBF24; // Overlay.Warning.Brush
    uint32_t amber_soft     = 0x28FBBF24; // ~16%

    uint32_t red            = 0xFFEF4444; // Overlay.Danger.Hover
    uint32_t red_dark       = 0xFFDC2626; // Overlay.Danger.Base
    uint32_t red_soft       = 0x29EF4444; // ~16%
    uint32_t red_border     = 0x6BEF4444; // ~42%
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

    uint32_t sentinel = draw->get_theme_color(draw->internal_ctx, "__ogd_unknown_probe__");

    static const char* kBase[]    = { "Overlay.Surface.Base", "surface", "panel_bg" };
    static const char* kCard[]    = { "Overlay.Surface.Card", "card", "tile_bg" };
    static const char* kHeader[]  = { "Overlay.Surface.Header", "Overlay.Surface.Elevated" };
    static const char* kIdle[]    = { "Overlay.Control.Idle", "control_bg", "button_bg" };
    static const char* kHover[]   = { "Overlay.Control.Hover", "hover", "control_hover" };
    static const char* kPressed[] = { "Overlay.Control.Pressed", "control_pressed" };
    static const char* kInput[]   = { "Overlay.Input.Background", "Overlay.Surface.Base" };
    static const char* kTextPri[] = { "Overlay.Text.Primary", "text_primary", "text" };
    static const char* kTextSec[] = { "Overlay.Text.Secondary", "text_secondary" };
    static const char* kTextMut[] = { "Overlay.Text.Muted", "text_muted" };
    static const char* kSuccess[] = { "Overlay.Success.Brush", "success" };
    static const char* kWarning[] = { "Overlay.Warning.Brush", "warning" };
    static const char* kDanger[]  = { "Overlay.Danger.Hover", "Overlay.Danger.Base", "danger" };

    p.bg_surface     = with_alpha(probe_theme_tokens(draw, sentinel, kBase,    3, p.bg_surface,     8,  64), 0xF7);
    p.bg_card        = with_alpha(probe_theme_tokens(draw, sentinel, kCard,    3, p.bg_card,       12,  76), 0xF0);
    p.bg_header      = with_alpha(probe_theme_tokens(draw, sentinel, kHeader,  2, p.bg_header,     16,  86), 0xF5);
    p.bg_elevated    = with_alpha(probe_theme_tokens(draw, sentinel, kIdle,    3, p.bg_elevated,   18,  92), 0xFF);
    p.bg_hover       = with_alpha(probe_theme_tokens(draw, sentinel, kHover,   3, p.bg_hover,      26, 118), 0xFF);
    p.bg_pressed     = with_alpha(probe_theme_tokens(draw, sentinel, kPressed, 2, p.bg_pressed,    32, 132), 0xFF);
    p.bg_input       = with_alpha(probe_theme_tokens(draw, sentinel, kInput,   2, p.bg_input,       6,  50), 0xFF);
    p.text_primary   = probe_theme_tokens(draw, sentinel, kTextPri, 3, p.text_primary,   185, 255);
    p.text_secondary = probe_theme_tokens(draw, sentinel, kTextSec, 2, p.text_secondary, 115, 205);
    p.text_muted     = probe_theme_tokens(draw, sentinel, kTextMut, 2, p.text_muted,      70, 145);

    uint32_t grn = probe_theme_tokens(draw, sentinel, kSuccess, 2, p.green, 90, 235);
    p.green        = with_alpha(grn, 0xFF);
    p.green_soft   = with_alpha(grn, 0x26);
    p.green_border = with_alpha(grn, 0x66);

    uint32_t wrn = probe_theme_tokens(draw, sentinel, kWarning, 2, p.amber, 110, 240);
    p.amber      = with_alpha(wrn, 0xFF);
    p.amber_soft = with_alpha(wrn, 0x28);

    uint32_t dng = probe_theme_tokens(draw, sentinel, kDanger, 3, p.red, 55, 210);
    p.red        = with_alpha(dng, 0xFF);
    p.red_soft   = with_alpha(dng, 0x29);
    p.red_border = with_alpha(dng, 0x6B);

    // Keep harmonized Discord Brand Accent (#5865F2) consistent across all plugin elements
    return p;
}

// Caches resolved UiPalette to avoid repeated cross-DLL theme token lookups per render frame.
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
