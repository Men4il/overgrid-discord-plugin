#include "overgrid_plugin_sdk.h"

#include "capture/uia_screenshare.hpp"
#include "discord/discord_hub.hpp"
#include "ui/bubble_window.hpp"
#include "ui/dock_tab.hpp"
#include "ui/rpc_setup_dialog.hpp"
#include "ui/widget_view.hpp"

#include <atomic>
#include <memory>
#include <string>

namespace {

struct PluginContext {
    OvergridHostApi api{};
    std::atomic<bool> shutting_down{ false };
    std::unique_ptr<ogd::DiscordHub> hub;
    std::unique_ptr<ogd::BubbleWindow> bubble;
    std::unique_ptr<ogd::WidgetView> widget;
    std::unique_ptr<ogd::DockTabView> dock_tab;
};

std::unique_ptr<PluginContext> g_ctx;

// --- Widget callbacks ---
void cb_widget_render(const char* tile_id, float w, float h, const OvergridDrawApi* d, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->widget) c->widget->on_render(tile_id, w, h, d);
}
int cb_widget_click(const char* tile_id, float x, float y, float w, float h, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->widget) ? c->widget->on_click_legacy(tile_id, x, y, w, h) : 0;
}
int cb_widget_pointer(const char* tile_id, const OvergridPointerEvent* ev, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->widget) ? c->widget->on_pointer(tile_id, ev) : 0;
}
int cb_widget_wheel(const char* tile_id, float x, float y, float dx, float dy, uint32_t mods, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->widget) ? c->widget->on_wheel(tile_id, x, y, dx, dy, mods) : 0;
}
int cb_widget_key(const char* tile_id, const OvergridKeyEvent* ev, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->widget) ? c->widget->on_key(tile_id, ev) : 0;
}
void cb_widget_created(const char* tile_id, const OvergridTileSnapshot*, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->widget) c->widget->on_tile_created(tile_id);
}
void cb_widget_destroyed(const char* tile_id, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->widget) c->widget->on_tile_destroyed(tile_id);
}
void cb_widget_vis(const char* tile_id, OvergridTileVisibility vis, int, int, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->widget) c->widget->on_tile_visibility_changed(tile_id, vis);
}

// --- DockBar tab callbacks ---
void cb_dock_icon(float w, float h, int active, int hovered, const OvergridDrawApi* d, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->dock_tab) c->dock_tab->render_icon(w, h, active, hovered, d);
}
void cb_dock_drawer(float w, float h, const OvergridDrawApi* d, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->dock_tab) c->dock_tab->render_drawer(w, h, d);
}
int cb_dock_click(float x, float y, float w, float h, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->dock_tab) ? c->dock_tab->on_click_legacy(x, y, w, h) : 0;
}
int cb_dock_pointer(const OvergridPointerEvent* ev, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->dock_tab) ? c->dock_tab->on_pointer(ev) : 0;
}
int cb_dock_wheel(float x, float y, float dx, float dy, uint32_t mods, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    return (c && c->dock_tab) ? c->dock_tab->on_wheel(x, y, dx, dy, mods) : 0;
}

// --- Hooks ---
void cb_hook_overlay_toggle(void* ctx_struct, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    auto* ov = static_cast<OvergridOverlayToggleCtx*>(ctx_struct);
    if (c && c->bubble && ov && ov->target_open == 0) {
        c->bubble->hide(true);
    }
}
void cb_hook_dockbar_vis(void*, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->bubble && c->bubble->is_open()) {
        c->bubble->start_topmost_guard(1100);
    }
}
void cb_hook_gpu_lost(void*, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->bubble) c->bubble->on_gpu_device_lost();
}
void cb_hook_gpu_restored(void*, void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->bubble) c->bubble->on_gpu_device_restored();
}

// --- Hotkeys & Tray ---
void cb_hk_mute(void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->hub) c->hub->toggle_mute();
    if (c && c->bubble && c->bubble->is_open()) c->bubble->bring_to_front(true);
}
void cb_hk_deaf(void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->hub) c->hub->toggle_deaf();
    if (c && c->bubble && c->bubble->is_open()) c->bubble->bring_to_front(true);
}
void cb_hk_disconnect(void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->hub) c->hub->disconnect_voice();
}
void cb_hk_stream(void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->bubble) c->bubble->hide(true);
    if (c && c->hub) c->hub->quick_toggle_screen_share();
}
void cb_tray_setup(void* ud) {
    auto* c = static_cast<PluginContext*>(ud);
    if (c && c->hub) ogd::RpcSetupDialog::show(*c->hub);
}
void cb_tray_open_discord(void*) {
    ogd::UiaScreenShare::focus_discord_window();
}

} // namespace

extern "C" {

__declspec(dllexport) int overgrid_plugin_init(const OvergridHostApi* api) {
    if (!api || api->abi_version < OVERGRID_PLUGIN_ABI_VERSION) return -1;

    ogd::UiaScreenShare::init();

    auto ctx = std::make_unique<PluginContext>();
    ctx->api = *api;

    ctx->hub = std::make_unique<ogd::DiscordHub>();
    ctx->bubble = std::make_unique<ogd::BubbleWindow>(&ctx->api, *ctx->hub);
    ctx->widget = std::make_unique<ogd::WidgetView>(&ctx->api, *ctx->hub, *ctx->bubble);
    ctx->dock_tab = std::make_unique<ogd::DockTabView>(&ctx->api, *ctx->hub, *ctx->bubble);

    PluginContext* raw = ctx.get();

    std::string data_dir = api->plugin_data_dir_utf8 ? api->plugin_data_dir_utf8 : "";
    ctx->hub->start(
        data_dir,
        [raw] {
            if (!raw || raw->shutting_down.load(std::memory_order_acquire)) return;
            if (raw->bubble) raw->bubble->notify_state_changed();
            if (raw->widget) raw->widget->invalidate_all_tiles();
            else if (raw->api.request_redraw) raw->api.request_redraw(raw->api.host_handle);
        },
        [raw](bool is_err, const std::string& msg) {
            if (!raw || raw->shutting_down.load(std::memory_order_acquire)) return;
            if (is_err && raw->api.log_error) raw->api.log_error(raw->api.host_handle, raw->api.plugin_id, msg.c_str());
            else if (!is_err && raw->api.log_info) raw->api.log_info(raw->api.host_handle, raw->api.plugin_id, msg.c_str());
        },
        [raw](const std::string& title, const std::string& msg, const std::string& icon) {
            if (!raw || raw->shutting_down.load(std::memory_order_acquire)) return;
            if (raw->api.show_notification) {
                raw->api.show_notification(raw->api.host_handle, title.c_str(), msg.c_str(), icon.c_str());
            }
        },
        [raw](uint64_t key) {
            if (!raw || raw->shutting_down.load(std::memory_order_acquire)) return;
            if (raw->api.abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && raw->api.evict_cached_image) {
                raw->api.evict_cached_image(raw->api.host_handle, key);
            }
        });

    // 1. Register compact 2-row Discord widget (v4 with v3 fallback)
    OvergridWidgetDesc base_w{};
    base_w.type_id = "discord_voice_card";
    base_w.display_name = "Discord Голос";
    base_w.icon_utf8 = "🎙";
    base_w.default_width = 268.0;
    base_w.default_height = 86.0;
    base_w.refresh_interval_ms = 0; // Pure event-driven -> 0.0% idle CPU!
    base_w.on_render = cb_widget_render;
    base_w.on_click = cb_widget_click;
    base_w.user_data = raw;

    if (api->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api->register_widget_v4) {
        OvergridWidgetDescV4 w4{};
        w4.struct_size = sizeof(w4);
        w4.base = base_w;
        w4.on_pointer_event = cb_widget_pointer;
        w4.on_wheel = cb_widget_wheel;
        w4.on_key_event = cb_widget_key;
        w4.on_tile_created = cb_widget_created;
        w4.on_tile_destroyed = cb_widget_destroyed;
        w4.on_tile_visibility_changed = cb_widget_vis;
        api->register_widget_v4(api->host_handle, api->plugin_id, &w4);
    } else if (api->register_widget) {
        api->register_widget(api->host_handle, api->plugin_id, &base_w);
    }

    // 2. Register Edge-Fused DockBar tab (v4 with v3.1 fallback)
    OvergridDockTabDesc base_tab{};
    base_tab.id = "discord_quick";
    base_tab.tooltip_utf8 = "Discord — Голос и стрим";
    base_tab.drawer_width = 274.0f;
    base_tab.drawer_height = 196.0f;
    base_tab.on_render_icon = cb_dock_icon;
    base_tab.on_render_drawer = cb_dock_drawer;
    base_tab.on_click_drawer = cb_dock_click;
    base_tab.user_data = raw;

    if (api->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api->register_dock_tab_v4) {
        OvergridDockTabDescV4 t4{};
        t4.struct_size = sizeof(t4);
        t4.base = base_tab;
        t4.on_pointer_event = cb_dock_pointer;
        t4.on_wheel = cb_dock_wheel;
        api->register_dock_tab_v4(api->host_handle, api->plugin_id, &t4);
    } else if (api->register_dock_tab) {
        api->register_dock_tab(api->host_handle, api->plugin_id, &base_tab);
    }

    // 3. Register Global Hotkeys (v4)
    if (api->abi_version >= OVERGRID_PLUGIN_ABI_VERSION_V4 && api->register_hotkey) {
        OvergridHotkeyDescV4 hk_mute{
            "discord.toggle_mute", "Discord: Вкл/выкл микрофон",
            OVERGRID_MOD_CTRL | OVERGRID_MOD_SHIFT, 'M', cb_hk_mute, raw
        };
        OvergridHotkeyDescV4 hk_deaf{
            "discord.toggle_deaf", "Discord: Вкл/выкл звук",
            OVERGRID_MOD_CTRL | OVERGRID_MOD_SHIFT, 'D', cb_hk_deaf, raw
        };
        OvergridHotkeyDescV4 hk_disc{
            "discord.disconnect", "Discord: Отключиться от канала",
            OVERGRID_MOD_CTRL | OVERGRID_MOD_SHIFT, 'L', cb_hk_disconnect, raw
        };
        OvergridHotkeyDescV4 hk_stream{
            "discord.toggle_stream", "Discord: Быстрая демонстрация экрана",
            OVERGRID_MOD_CTRL | OVERGRID_MOD_SHIFT, 'S', cb_hk_stream, raw
        };
        api->register_hotkey(api->host_handle, api->plugin_id, &hk_mute);
        api->register_hotkey(api->host_handle, api->plugin_id, &hk_deaf);
        api->register_hotkey(api->host_handle, api->plugin_id, &hk_disc);
        api->register_hotkey(api->host_handle, api->plugin_id, &hk_stream);
    }

    // 4. Register Hooks (Overlay toggle, DockBar visibility, GPU Device Lost/Restored)
    if (api->register_hook) {
        api->register_hook(api->host_handle, api->plugin_id, OVERGRID_HOOK_OVERLAY_TOGGLING, 0, cb_hook_overlay_toggle, raw);
        api->register_hook(api->host_handle, api->plugin_id, OVERGRID_HOOK_DOCKBAR_VISIBILITY, 0, cb_hook_dockbar_vis, raw);
        api->register_hook(api->host_handle, api->plugin_id, OVERGRID_HOOK_GPU_DEVICE_LOST, 0, cb_hook_gpu_lost, raw);
        api->register_hook(api->host_handle, api->plugin_id, OVERGRID_HOOK_GPU_DEVICE_RESTORED, 0, cb_hook_gpu_restored, raw);
    }

    // 5. Tray items
    if (api->register_tray_item) {
        api->register_tray_item(api->host_handle, api->plugin_id, "Discord: Войти / Аккаунт...", cb_tray_setup, raw);
        api->register_tray_item(api->host_handle, api->plugin_id, "Discord: Открыть окно", cb_tray_open_discord, raw);
    }

    if (api->log_info) {
        api->log_info(api->host_handle, api->plugin_id, "Overgrid Discord plugin v1.0.0 initialized (C++23/DirectComposition).");
    }

    g_ctx = std::move(ctx);
    return 0;
}

__declspec(dllexport) void overgrid_plugin_shutdown(void) {
    if (g_ctx) {
        g_ctx->shutting_down.store(true, std::memory_order_release);
    }
    ogd::UiaScreenShare::shutdown();
    ogd::RpcSetupDialog::close_if_open();
    if (g_ctx) {
        if (g_ctx->hub) g_ctx->hub->stop();
        if (g_ctx->bubble) g_ctx->bubble->shutdown();
        g_ctx.reset();
    }
}

} // extern "C"
