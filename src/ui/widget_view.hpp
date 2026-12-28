#pragma once

#include "discord/discord_hub.hpp"
#include "overgrid_plugin_sdk.h"
#include "ui/bubble_window.hpp"
#include "ui/theme.hpp"

#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ogd {

class WidgetView {
public:
    WidgetView(const OvergridHostApi* api, DiscordHub& hub, BubbleWindow& bubble);

    void on_render(const char* tile_id, float width, float height, const OvergridDrawApi* draw);
    int  on_pointer(const char* tile_id, const OvergridPointerEvent* ev);
    int  on_click_legacy(const char* tile_id, float local_x, float local_y, float width, float height);
    int  on_wheel(const char* tile_id, float local_x, float local_y, float delta_x, float delta_y, uint32_t modifiers);
    int  on_key(const char* tile_id, const OvergridKeyEvent* ev);
    void on_tile_created(const char* tile_id);
    void on_tile_destroyed(const char* tile_id);
    void on_tile_visibility_changed(const char* tile_id, OvergridTileVisibility vis);

    void invalidate_tile(const char* tile_id);
    void invalidate_all_tiles();

private:
    enum class HitZone : uint8_t {
        None = 0,
        ChannelHeader,
        AvatarStack,
        PingPill,
        BtnMic,
        BtnDeaf,
        BtnStream,
        BtnVolume,
        BtnMembers,
        BtnChannels,
        BtnDisconnect
    };

    struct TileUiState {
        HitZone hovered = HitZone::None;
        HitZone pressed = HitZone::None;
        bool pointer_dirty = false;
        float pointer_x = -10000.0f;
        float pointer_y = -10000.0f;
    };

    struct StringHash {
        using is_transparent = void;
        size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
    };

    struct RectF {
        float x = 0, y = 0, w = 0, h = 0;
        bool contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    struct Layout {
        RectF header_channel;
        RectF header_avatars;
        RectF header_ping;
        RectF btn_mic;
        RectF btn_deaf;
        RectF btn_stream;
        RectF btn_volume;
        RectF btn_members;
        RectF btn_channels;
        RectF btn_disconnect;
        bool show_disconnect = false;
    };

    Layout compute_layout(float w, float h, const DiscordSnapshot& snap) const;
    HitZone hit_test(const Layout& l, float x, float y) const;
    BubbleAnchor make_anchor(const char* tile_id, float local_x, float local_y, float width, float height) const;
    void handle_left_click(const char* tile_id, float x, float y, float w, float h);
    void show_tile_context_menu(const char* tile_id, float x, float y, float w, float h);

    static void on_context_menu_select(int item_id, void* user_data);

    const OvergridHostApi* api_ = nullptr;
    DiscordHub& hub_;
    BubbleWindow& bubble_;
    PaletteCache palette_cache_{};
    UiPalette last_palette_{};
    BubbleAnchor last_ctx_anchor_{};
    mutable std::mutex tiles_mu_;
    std::unordered_map<std::string, TileUiState, StringHash, std::equal_to<>> tiles_;
};

} // namespace ogd
