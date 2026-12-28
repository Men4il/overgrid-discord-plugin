#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>

namespace ogd {

struct WasapiState {
    bool available = false;
    float volume = 1.0f; // 0.0..1.0
    bool muted = false;
    float peak = 0.0f;
};

class WasapiController {
public:
    using ChangeCallback = std::function<void(const WasapiState&)>;

    WasapiController();
    ~WasapiController();

    void start(ChangeCallback cb);
    void stop();

    WasapiState state() const;
    void set_volume(float vol_0_to_1);
    void set_muted(bool muted);
    void adjust_volume(float delta);
    float query_peak_now(); // On-demand only (0% CPU when Volume bubble is closed)
    float peak() const { return peak_.load(std::memory_order_relaxed); }

private:
    void worker_loop();
    void signal_refresh();

    ChangeCallback on_change_;
    mutable std::mutex state_mu_;
    WasapiState state_{};

    std::atomic<bool> running_{false};
    HANDLE wake_event_ = nullptr;
    std::thread worker_;

    // Pending commands from UI thread -> WASAPI MTA thread
    std::mutex cmd_mu_;
    bool has_pending_vol_ = false;
    float pending_vol_ = 1.0f;
    bool has_pending_mute_ = false;
    bool pending_mute_ = false;
    std::atomic<bool> need_rebind_{true};
    std::atomic<bool> peak_requested_{false};
    std::atomic<float> peak_{0.0f};
};

} // namespace ogd
