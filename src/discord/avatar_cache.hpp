#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct IWICImagingFactory;

namespace ogd {

struct CachedBitmap {
    uint64_t cache_key = 0;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra; // Premultiplied 32bpp BGRA
};

class AvatarCache {
public:
    using ReadyCallback = std::function<void()>;
    using EvictCallback = std::function<void(uint64_t cache_key)>;

    AvatarCache();
    ~AvatarCache();

    void start(ReadyCallback on_ready, EvictCallback on_evict);
    void stop();

    // Non-blocking lookup; enqueues async download if not cached yet.
    std::shared_ptr<const CachedBitmap> get_or_fetch(const std::string& url);

    static uint64_t hash_key(const std::string& url);

private:
    void worker_loop();
    bool download_url(void* winhttp_session, const std::string& url, std::vector<uint8_t>& out_bytes);
    bool decode_to_bgra(IWICImagingFactory* wic, const std::vector<uint8_t>& encoded, int target_size, CachedBitmap& out);

    ReadyCallback on_ready_;
    EvictCallback on_evict_;

    mutable std::shared_mutex map_mu_;
    std::unordered_map<std::string, std::shared_ptr<const CachedBitmap>> map_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> running_{false};
    std::thread worker_;

    std::deque<std::string> lru_;
    std::unordered_set<std::string> pending_set_;
    std::deque<std::string> queue_;
};

} // namespace ogd
