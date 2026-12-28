#pragma once

#include "core/models.hpp"
#include "discord/discord_hub.hpp"
#include "overgrid_plugin_sdk.h"
#include "ui/theme.hpp"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ogd {

enum class BubbleKind : uint8_t {
    None = 0,
    Members = 1,
    Channels = 2,
    ScreenShare = 3,
    Volume = 4,
    Ping = 5,
    Auth = 6
};

struct BubbleAnchor {
    RECT tile_screen_px{}; // Anchor tile rectangle in physical screen pixels
    float dpi_scale = 1.0f;
    std::string tile_id;
    bool center_on_screen = false;
};

class BubbleWindow {
public:
    BubbleWindow(const OvergridHostApi* api, DiscordHub& hub);
    ~BubbleWindow();

    void init();
    void shutdown();

    void toggle(BubbleKind kind, const BubbleAnchor& anchor, const UiPalette& palette);
    void open_auth(const BubbleAnchor& anchor, const UiPalette& palette);
    void open_auth_centered();
    void hide(bool immediate = false);

    bool is_open() const { return visible_ && kind_ != BubbleKind::None; }
    BubbleKind active_kind() const { return visible_ ? kind_ : BubbleKind::None; }
    const std::string& active_tile_id() const { return anchor_.tile_id; }

    void notify_state_changed();
    void bring_to_front(bool defer = true);
    void start_topmost_guard(DWORD duration_ms = 650);
    void on_gpu_device_lost();
    void on_gpu_device_restored();

private:
    enum class DragKind : uint8_t {
        None = 0,
        WasapiVol,
        OutputVol,
        InputVol,
        MemberVol
    };

    struct HitRect {
        float x = 0, y = 0, w = 0, h = 0;
        bool contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    struct HoverHit {
        int action_idx = -1;
        int slider_idx = -1;
        int extra_idx  = -1;
        bool operator==(const HoverHit& o) const = default;
    };

    struct SliderHit {
        DragKind kind = DragKind::None;
        std::string user_id;
        HitRect track;
        float min_v = 0.0f;
        float max_v = 100.0f;
    };

    struct ActionHit {
        HitRect rect;
        std::function<void()> on_click;
        bool hand_cursor = true;
    };

    struct CachedD2DBitmap {
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
        Microsoft::WRL::ComPtr<ID2D1BitmapBrush> brush;
    };

    static LRESULT CALLBACK wnd_proc_static(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    static LRESULT CALLBACK mouse_hook_proc(int code, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK call_wnd_ret_proc(int code, WPARAM wp, LPARAM lp);
    void install_outside_hook();
    void remove_outside_hook();
    void invalidate_anchor_tile() const;
    bool is_window_above_and_overlapping(HWND other) const;
    bool is_occluded_by_host() const;
    void ensure_topmost_now();
    void stop_topmost_guard();

    bool ensure_gpu_resources();
    void release_gpu_resources();
    bool resize_swapchain(int px_w, int px_h);

    void compute_bubble_size(float& out_w_dip, float& out_h_dip) const;
    void position_window(float w_dip, float h_dip);
    void set_timer_interval(UINT ms);
    void start_anim_timer();
    void stop_anim_timer();
    void on_timer();

    HoverHit hit_test_hover(float x, float y) const;
    void render();
    void render_members(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h);
    void render_channels(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h, const D2D1::Matrix3x2F& base_mat);
    void render_screenshare(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h);
    void render_volume(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h);
    void render_ping(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h);
    void render_auth(ID2D1DeviceContext* dc, const DiscordSnapshot& snap, float w, float h);

    void set_activatable(bool activatable);
    void init_auth_form();
    void submit_auth_login();
    void auth_paste_clipboard();
    void auth_copy_clipboard(const std::string& utf8) const;
    bool handle_auth_keydown(WPARAM vk);
    bool handle_auth_char(wchar_t ch);
    float measure_auth_text_x(size_t char_index) const;
    size_t hit_test_auth_caret(float rel_x) const;
    void update_cursor_for_hover();

    void draw_text(ID2D1DeviceContext* dc, const std::string& utf8, const D2D1_RECT_F& rc,
                   float size, bool bold, bool mono, uint32_t argb,
                   DWRITE_TEXT_ALIGNMENT align_h = DWRITE_TEXT_ALIGNMENT_LEADING,
                   DWRITE_PARAGRAPH_ALIGNMENT align_v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    float measure_text_width(const std::string& utf8, float size, bool bold, bool mono) const;

    void draw_slider(ID2D1DeviceContext* dc, float x, float y, float w, float h,
                     float norm_0_1, uint32_t fill_col, float peak_0_1 = 0.0f,
                     bool show_center_detent = false);

    CachedD2DBitmap* get_or_upload_bitmap(ID2D1DeviceContext* dc, uint64_t key, const uint8_t* bgra, int bw, int bh);

    void apply_drag_at(float dip_x, bool force_send = false);
    void refresh_capture_sources();
    void rebuild_merged_sources(const DiscordSnapshot& snap);

    const OvergridHostApi* api_ = nullptr;
    DiscordHub& hub_;

    HWND hwnd_ = nullptr;
    HHOOK mouse_hook_ = nullptr;
    HHOOK wnd_hook_ = nullptr;
    bool in_zorder_fix_ = false;
    HCURSOR cursor_arrow_ = nullptr;
    HCURSOR cursor_hand_ = nullptr;
    HCURSOR cursor_ibeam_ = nullptr;

    BubbleKind kind_ = BubbleKind::None;
    BubbleAnchor anchor_{};
    UiPalette pal_{};

    bool visible_ = false;
    bool closing_ = false;
    float anim_t_ = 0.0f; // 0..1
    double last_tick_sec_ = 0.0;
    float width_dip_ = 300.0f;
    float height_dip_ = 280.0f;
    int px_w_ = 0;
    int px_h_ = 0;
    bool open_above_ = false;
    float last_rendered_peak_ = -1.0f;

    float hover_x_ = -10000.0f;
    float hover_y_ = -10000.0f;
    std::atomic<bool> mouse_tracked_{false};
    RECT window_rect_px_{};
    HoverHit last_hover_{};
    float scroll_y_ = 0.0f;
    float max_scroll_y_ = 0.0f;
    float guild_scroll_y_ = 0.0f;
    float max_guild_scroll_y_ = 0.0f;
    bool ss_show_apps_ = false; // false = Monitors, true = Apps
    bool ss_show_keybind_setup_ = false;
    StreamSettings ss_settings_{};
    std::vector<CaptureSource> capture_sources_;
    uint64_t capture_gen_ = 0;
    std::vector<CaptureSource> merged_sources_;
    uint64_t merged_snap_rev_ = 0;
    uint64_t merged_capture_gen_ = 0;
    bool merged_for_apps_ = false;

    // In-overlay Auth (OAuth2 PKCE) form state
    bool auth_tab_api_ = false;
    bool auth_status_menu_open_ = false;
    std::string auth_client_id_;
    size_t auth_caret_ = 0;
    bool auth_input_focused_ = false;
    bool auth_select_all_ = false;
    bool auth_rpc_scopes_ = true;
    double auth_copied_until_sec_ = 0.0;
    double auth_caret_blink_t0_ = 0.0;
    std::string auth_validation_err_;
    HitRect auth_input_rect_{};
    float auth_text_origin_x_ = 0.0f;
    float auth_text_scroll_x_ = 0.0f;
    bool has_palette_ = false;

    // Members bubble accordion state
    std::string expanded_member_id_;

    // Interactive hitboxes rebuilt each render
    std::vector<ActionHit> actions_;
    std::vector<SliderHit> sliders_;
    std::vector<HitRect> hover_rects_;

    // Active slider drag
    DragKind drag_kind_ = DragKind::None;
    std::string drag_user_id_;
    HitRect drag_track_{};
    float drag_min_ = 0.0f;
    float drag_max_ = 100.0f;
    float drag_value_ = 0.0f;
    double last_drag_send_sec_ = 0.0;

    // Shared or standalone GPU objects
    bool own_d3d_ = false;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device_;
    Microsoft::WRL::ComPtr<ID2D1Factory1> d2d_factory_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2d_device_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> d2d_ctx_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> star_geo_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapchain_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target_bmp_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_device_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcomp_target_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcomp_visual_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;

    std::unordered_map<uint64_t, CachedD2DBitmap> bmp_cache_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<IDWriteTextFormat>> tf_cache_;
    UINT timer_interval_ms_ = 0;
    bool guard_timer_running_ = false;
    double guard_until_sec_ = 0.0;
    std::atomic<bool> state_msg_pending_{false};
    std::atomic<bool> topmost_msg_pending_{false};
};

} // namespace ogd
