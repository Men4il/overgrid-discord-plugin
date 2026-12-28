#include "discord/avatar_cache.hpp"
#include "core/utf8.hpp"

#include <windows.h>
#include <winhttp.h>
#include <wincodec.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace ogd {

static constexpr size_t kMaxAvatars = 160;

// Windows WIC natively decodes PNG/JPEG/GIF, while WebP fails unless an optional MS Store codec is installed.
// Convert Discord CDN .webp URLs to .png so server icons & avatars decode reliably on every Windows machine.
static std::string normalize_discord_cdn_url(std::string url) {
    if (url.find("cdn.discordapp.com/") != std::string::npos) {
        size_t pos = url.find(".webp");
        if (pos != std::string::npos) {
            url.replace(pos, 5, ".png");
        }
    }
    return url;
}

uint64_t AvatarCache::hash_key(const std::string& url) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : url) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    // Tag high bits to avoid collisions with other plugins' keys
    return (h & 0x00FFFFFFFFFFFFFFULL) | 0xD15C000000000000ULL;
}

AvatarCache::AvatarCache() = default;

AvatarCache::~AvatarCache() {
    stop();
}

void AvatarCache::start(ReadyCallback on_ready, EvictCallback on_evict) {
    if (running_.exchange(true)) return;
    on_ready_ = std::move(on_ready);
    on_evict_ = std::move(on_evict);
    worker_ = std::thread([this] { worker_loop(); });
}

void AvatarCache::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

std::shared_ptr<const CachedBitmap> AvatarCache::get_or_fetch(const std::string& url) {
    if (url.empty()) return nullptr;
    {
        std::shared_lock slk(map_mu_);
        auto it = map_.find(url);
        if (it != map_.end()) {
            return it->second;
        }
    }
    std::lock_guard lk(mu_);
    if (pending_set_.insert(url).second) {
        queue_.push_back(url);
        cv_.notify_one();
    }
    return nullptr;
}

bool AvatarCache::download_url(void* winhttp_session, const std::string& url, std::vector<uint8_t>& out_bytes) {
    HINTERNET sess = static_cast<HINTERNET>(winhttp_session);
    if (!sess) return false;

    std::string fetch_url = normalize_discord_cdn_url(url);
    std::wstring wurl = utf8_to_wide(fetch_url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) return false;

    HINTERNET conn = WinHttpConnect(sess, host, uc.nPort, 0);
    if (!conn) return false;

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!req) { WinHttpCloseHandle(conn); return false; }

    bool ok = false;
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(req, &avail) && avail > 0 && out_bytes.size() < 2 * 1024 * 1024) {
                size_t prev = out_bytes.size();
                out_bytes.resize(prev + avail);
                DWORD rd = 0;
                if (!WinHttpReadData(req, out_bytes.data() + prev, avail, &rd)) break;
                out_bytes.resize(prev + rd);
            }
            ok = !out_bytes.empty();
        }
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return ok;
}

bool AvatarCache::decode_to_bgra(IWICImagingFactory* wic, const std::vector<uint8_t>& encoded, int target_size, CachedBitmap& out) {
    if (!wic) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(encoded.data()), static_cast<DWORD>(encoded.size())))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
    if (FAILED(scaler->Initialize(frame.Get(), target_size, target_size, WICBitmapInterpolationModeFant))) {
        return false;
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out.width = target_size;
    out.height = target_size;
    out.bgra.resize(static_cast<size_t>(target_size) * target_size * 4);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(target_size * 4),
                                static_cast<UINT>(out.bgra.size()), out.bgra.data()))) {
        return false;
    }
    return true;
}

void AvatarCache::worker_loop() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));

    HINTERNET sess = WinHttpOpen(L"OvergridDiscord/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (sess) {
        WinHttpSetTimeouts(sess, 4000, 4000, 6000, 6000);
    }

    while (running_.load(std::memory_order_relaxed)) {
        std::string url;
        {
            std::unique_lock lk(mu_);
            cv_.wait(lk, [&] { return !running_.load(std::memory_order_relaxed) || !queue_.empty(); });
            if (!running_.load(std::memory_order_relaxed)) break;
            url = std::move(queue_.front());
            queue_.pop_front();
        }

        std::vector<uint8_t> raw;
        auto bmp = std::make_shared<CachedBitmap>();
        bool ok = download_url(sess, url, raw) && decode_to_bgra(wic.Get(), raw, 64, *bmp);
        if (ok) {
            bmp->cache_key = hash_key(url);
        }

        uint64_t evicted_key = 0;
        {
            std::lock_guard lk(mu_);
            pending_set_.erase(url);
            if (ok) {
                std::unique_lock mlk(map_mu_);
                map_[url] = bmp;
                lru_.push_back(url);
                while (lru_.size() > kMaxAvatars) {
                    std::string old_url = std::move(lru_.front());
                    lru_.pop_front();
                    auto it = map_.find(old_url);
                    if (it != map_.end()) {
                        evicted_key = it->second->cache_key;
                        map_.erase(it);
                    }
                }
            }
        }
        if (evicted_key && on_evict_) on_evict_(evicted_key);
        if (ok && on_ready_) on_ready_();
    }

    if (sess) WinHttpCloseHandle(sess);
    wic.Reset();
    if (SUCCEEDED(hr)) CoUninitialize();
}

} // namespace ogd
