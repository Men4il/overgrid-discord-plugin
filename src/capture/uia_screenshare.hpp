#pragma once

#include "core/models.hpp"
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>

namespace ogd {

// Vanilla Discord Screen Share controller combining:
//  1) Zero-focus Native Discord Keybind Relay (SendInput -> e.g. F19 bound to "Toggle Screen Share")
//  2) Smart 1-Step UI Automation (InvokePattern-first, pre-warmed Chromium AXTree,
//     direct 1-click game stream / stop stream, or reliable 1-step native Discord picker opener).
class UiaScreenShare {
public:
    using ResultCallback    = std::function<void(bool ok, const std::string& message)>;
    using CountdownCallback = std::function<void(int seconds_left)>;

    static void init();
    static void shutdown();

    static bool is_discord_running();
    static HWND find_discord_main_window();
    static void focus_discord_window();

    // Non-blocking background pre-warm so Chromium builds its AXTree before the user clicks.
    static void prewarm_accessibility_async();

    // Human-readable keybind label, e.g. "F19", "Ctrl+Shift+F9".
    static std::string format_keybind(uint32_t vk, uint32_t mods);

    // Zero-focus keybind relay to vanilla Discord's "Toggle Screen Share / Go Live" hotkey.
    // If focus_target is non-null, briefly focuses that app window first so Discord picks it up.
    static void trigger_discord_keybind_async(uint32_t vk, uint32_t mods, uintptr_t focus_target, ResultCallback on_done);

    // Guided setup helper: counts down (e.g. 3..2..1) and emits the keystroke so Discord's
    // "Record Keybind" dialog captures virtual keys like F19 without a physical key on the keyboard.
    static void send_bind_key_after_delay_async(uint32_t vk, uint32_t mods, int delay_sec,
                                                CountdownCallback on_tick, ResultCallback on_done);

    // Smart vanilla UIA: tries 1-click "Stream <App>" first; otherwise opens Discord's native
    // Go Live picker in 1 reliable step so the user clicks their monitor/app once.
    static void start_stream_smart_async(const CaptureSource& target, const StreamSettings& settings, ResultCallback on_done);

    // Explicitly open Discord's native Go Live picker in 1 step (always works for monitors & any app).
    static void open_picker_async(ResultCallback on_done);

    // 1-click stop of active stream via UIA InvokePattern (restores previous window/focus).
    static void stop_stream_async(ResultCallback on_done);
};

} // namespace ogd
