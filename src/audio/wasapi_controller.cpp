#include "audio/wasapi_controller.hpp"
#include "core/utf8.hpp"

#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace ogd {

static bool is_discord_pid(DWORD pid) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t buf[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    bool match = false;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
        std::wstring_view path(buf, sz);
        size_t slash = path.find_last_of(L"\\/");
        std::wstring_view exe = (slash == std::wstring_view::npos) ? path : path.substr(slash + 1);
        std::wstring low;
        low.reserve(exe.size());
        for (wchar_t c : exe) low.push_back(static_cast<wchar_t>(std::towlower(c)));
        if (low == L"discord.exe" || low == L"discordptb.exe" || low == L"discordcanary.exe" || low == L"vesktop.exe") {
            match = true;
        }
    }
    CloseHandle(h);
    return match;
}

class SessionEventsSink final : public IAudioSessionEvents {
public:
    explicit SessionEventsSink(std::function<void()> on_signal)
        : on_signal_(std::move(on_signal)) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&ref_));
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IAudioSessionEvents)) {
            *ppv = static_cast<IAudioSessionEvents*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL, LPCGUID) override {
        if (on_signal_) on_signal_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override {
        if (on_signal_) on_signal_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override {
        if (on_signal_) on_signal_();
        return S_OK;
    }

private:
    LONG ref_ = 1;
    std::function<void()> on_signal_;
};

class SessionNotificationSink final : public IAudioSessionNotification {
public:
    explicit SessionNotificationSink(std::function<void()> on_new)
        : on_new_(std::move(on_new)) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&ref_));
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IAudioSessionNotification)) {
            *ppv = static_cast<IAudioSessionNotification*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl*) override {
        if (on_new_) on_new_();
        return S_OK;
    }

private:
    LONG ref_ = 1;
    std::function<void()> on_new_;
};

class DeviceNotificationSink final : public IMMNotificationClient {
public:
    explicit DeviceNotificationSink(std::function<void()> on_changed)
        : on_changed_(std::move(on_changed)) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&ref_));
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { if (on_changed_) on_changed_(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && (role == eConsole || role == eCommunications)) {
            if (on_changed_) on_changed_();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    LONG ref_ = 1;
    std::function<void()> on_changed_;
};

WasapiController::WasapiController() = default;

WasapiController::~WasapiController() {
    stop();
}

void WasapiController::start(ChangeCallback cb) {
    if (running_.exchange(true)) return;
    on_change_ = std::move(cb);
    wake_event_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    worker_ = std::thread([this] { worker_loop(); });
}

void WasapiController::stop() {
    if (!running_.exchange(false)) return;
    if (wake_event_) SetEvent(wake_event_);
    if (worker_.joinable()) worker_.join();
    if (wake_event_) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
}

WasapiState WasapiController::state() const {
    std::lock_guard lk(state_mu_);
    return state_;
}

void WasapiController::signal_refresh() {
    if (wake_event_) SetEvent(wake_event_);
}

void WasapiController::set_volume(float vol_0_to_1) {
    vol_0_to_1 = std::clamp(vol_0_to_1, 0.0f, 1.0f);
    {
        std::lock_guard lk(cmd_mu_);
        has_pending_vol_ = true;
        pending_vol_ = vol_0_to_1;
    }
    {
        std::lock_guard lk(state_mu_);
        state_.volume = vol_0_to_1;
    }
    signal_refresh();
}

void WasapiController::set_muted(bool muted) {
    {
        std::lock_guard lk(cmd_mu_);
        has_pending_mute_ = true;
        pending_mute_ = muted;
    }
    {
        std::lock_guard lk(state_mu_);
        state_.muted = muted;
    }
    signal_refresh();
}

void WasapiController::adjust_volume(float delta) {
    float cur = state().volume;
    set_volume(std::clamp(cur + delta, 0.0f, 1.0f));
}

float WasapiController::query_peak_now() {
    peak_requested_.store(true, std::memory_order_relaxed);
    signal_refresh();
    return peak_.load(std::memory_order_relaxed);
}

void WasapiController::worker_loop() {
    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<DeviceNotificationSink> dev_sink;
    ComPtr<IAudioSessionManager2> mgr;
    ComPtr<SessionNotificationSink> sess_notif;

    struct BoundSession {
        ComPtr<IAudioSessionControl2> ctrl2;
        ComPtr<ISimpleAudioVolume> vol;
        ComPtr<IAudioMeterInformation> meter;
        ComPtr<SessionEventsSink> events;
    };
    std::vector<BoundSession> bound;

    auto release_sessions = [&] {
        for (auto& b : bound) {
            if (b.ctrl2 && b.events) b.ctrl2->UnregisterAudioSessionNotification(b.events.Get());
        }
        bound.clear();
    };

    auto release_mgr = [&] {
        release_sessions();
        if (mgr && sess_notif) mgr->UnregisterSessionNotification(sess_notif.Get());
        sess_notif.Reset();
        mgr.Reset();
    };

    auto rebind = [&] {
        release_mgr();
        if (!enumerator) {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
                return;
            }
            dev_sink.Attach(new DeviceNotificationSink([this] {
                need_rebind_.store(true, std::memory_order_relaxed);
                signal_refresh();
            }));
            enumerator->RegisterEndpointNotificationCallback(dev_sink.Get());
        }

        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || !device) return;
        if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) {
            return;
        }

        sess_notif.Attach(new SessionNotificationSink([this] {
            need_rebind_.store(true, std::memory_order_relaxed);
            signal_refresh();
        }));
        mgr->RegisterSessionNotification(sess_notif.Get());

        ComPtr<IAudioSessionEnumerator> se;
        if (FAILED(mgr->GetSessionEnumerator(&se)) || !se) return;
        int count = 0;
        se->GetCount(&count);
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(se->GetSession(i, &ctrl)) || !ctrl) continue;
            ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;
            DWORD pid = 0;
            if (FAILED(ctrl2->GetProcessId(&pid)) || !is_discord_pid(pid)) continue;

            BoundSession bs;
            bs.ctrl2 = ctrl2;
            ctrl2.As(&bs.vol);
            ctrl2.As(&bs.meter);
            bs.events.Attach(new SessionEventsSink([this] {
                signal_refresh();
            }));
            ctrl2->RegisterAudioSessionNotification(bs.events.Get());
            bound.push_back(std::move(bs));
        }
    };

    while (running_.load(std::memory_order_relaxed)) {
        if (need_rebind_.exchange(false, std::memory_order_relaxed)) {
            rebind();
        }

        // Apply pending volume/mute commands
        bool apply_vol = false;
        float target_vol = 1.0f;
        bool apply_mute = false;
        bool target_mute = false;
        {
            std::lock_guard lk(cmd_mu_);
            if (has_pending_vol_) {
                apply_vol = true;
                target_vol = pending_vol_;
                has_pending_vol_ = false;
            }
            if (has_pending_mute_) {
                apply_mute = true;
                target_mute = pending_mute_;
                has_pending_mute_ = false;
            }
        }

        if ((apply_vol || apply_mute) && bound.empty()) {
            rebind();
        }

        for (auto& b : bound) {
            if (!b.vol) continue;
            if (apply_vol) b.vol->SetMasterVolume(target_vol, nullptr);
            if (apply_mute) b.vol->SetMute(target_mute ? TRUE : FALSE, nullptr);
        }

        // Read current state
        WasapiState next{};
        if (!bound.empty()) {
            next.available = true;
            float sum_vol = 0.0f;
            int cnt = 0;
            bool all_muted = true;
            float max_peak = 0.0f;
            bool want_peak = peak_requested_.exchange(false, std::memory_order_relaxed);
            for (auto& b : bound) {
                if (b.vol) {
                    float v = 1.0f;
                    BOOL m = FALSE;
                    if (SUCCEEDED(b.vol->GetMasterVolume(&v))) {
                        sum_vol += v;
                        ++cnt;
                    }
                    if (SUCCEEDED(b.vol->GetMute(&m))) {
                        if (!m) all_muted = false;
                    }
                }
                if (want_peak && b.meter) {
                    float pk = 0.0f;
                    if (SUCCEEDED(b.meter->GetPeakValue(&pk))) {
                        if (pk > max_peak) max_peak = pk;
                    }
                }
            }
            next.volume = cnt > 0 ? (sum_vol / cnt) : 1.0f;
            next.muted = cnt > 0 ? all_muted : false;
            next.peak = max_peak;
            if (want_peak) {
                peak_.store(max_peak, std::memory_order_relaxed);
            }
        } else {
            {
                std::lock_guard lk(state_mu_);
                next.volume = state_.volume;
                next.muted = state_.muted;
            }
            peak_.store(0.0f, std::memory_order_relaxed);
        }

        // Note: peak meter is read lock-free via peak() by Volume bubble only,
        // so peak changes must NOT trigger full DiscordHub snapshot rebuilds or widget tile redraws!
        bool changed = (apply_vol || apply_mute);
        {
            std::lock_guard lk(state_mu_);
            if (state_.available != next.available ||
                std::fabs(state_.volume - next.volume) > 0.004f ||
                state_.muted != next.muted) {
                changed = true;
            }
            state_ = next;
        }
        if (changed && on_change_) {
            on_change_(next);
        }

        // Pure event-driven sleep! Zero CPU when idle; re-checks sessions if unbound every 5s.
        DWORD timeout = bound.empty() ? 5000 : INFINITE;
        DWORD wr = WaitForSingleObject(wake_event_, timeout);
        if (wr == WAIT_TIMEOUT && bound.empty()) {
            need_rebind_.store(true, std::memory_order_relaxed);
        }
    }

    release_mgr();
    if (enumerator && dev_sink) enumerator->UnregisterEndpointNotificationCallback(dev_sink.Get());
    dev_sink.Reset();
    enumerator.Reset();
    if (SUCCEEDED(hr_com)) CoUninitialize();
}

} // namespace ogd
