#pragma once

#include "discord/discord_hub.hpp"
#include "overgrid_plugin_sdk.h"
#include "ui/bubble_window.hpp"

namespace ogd {

// Custom icon + interactive drawer inside Overgrid's Edge-Fused DockBar
class DockTabView {
public:
    DockTabView(const OvergridHostApi* api, DiscordHub& hub, BubbleWindow& bubble);

    void render_icon(float w, float h, int is_active, int is_hovered, const OvergridDrawApi* d);
    void render_drawer(float w, float h, const OvergridDrawApi* d);
    int  on_pointer(const OvergridPointerEvent* ev);
    int  on_click_legacy(float x, float y, float w, float h);
    int  on_wheel(float x, float y, float dx, float dy, uint32_t mods);

private:
    enum class DockZone : uint8_t {
        None = 0,
        Mic,
        Deaf,
        Stream,
        Leave,
        Volume,
        Setup
    };

    struct RectF {
        float x = 0, y = 0, w = 0, h = 0;
        bool contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    DockZone hit_test(float x, float y) const;
    void handle_click(float x, float y, float w, float h);
    void request_redraw() const;

    const OvergridHostApi* api_ = nullptr;
    DiscordHub& hub_;
    BubbleWindow& bubble_;
    PaletteCache palette_cache_{};
    UiPalette last_pal_{};

    DockZone hovered_zone_ = DockZone::None;
    DockZone pressed_zone_ = DockZone::None;
    bool pointer_dirty_ = false;
    float pointer_x_ = -10000.0f;
    float pointer_y_ = -10000.0f;

    RectF btn_mic_{};
    RectF btn_deaf_{};
    RectF btn_stream_{};
    RectF btn_leave_{};
    RectF btn_setup_{};
    RectF vol_track_{};
};

} // namespace ogd
