#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace pbfiler {

struct ThumbnailSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct ThumbnailPixels {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;

    std::size_t byte_size() const { return rgba.size(); }
    bool valid() const;
};

// Providers must be read-only with respect to source and must observe the stop
// token. The worker itself writes only below persistent_cache_directory.
using ThumbnailProvider = std::function<ThumbnailPixels(
    const std::filesystem::path &, ThumbnailSize, std::stop_token)>;

enum class ThumbnailPriority {
    Visible,
    Prefetch
};

struct ThumbnailRequest {
    std::filesystem::path path;
    ThumbnailSize size;
    ThumbnailPriority priority = ThumbnailPriority::Visible;
};

enum class ThumbnailStatus {
    ReadyGenerated,
    ReadyMemoryCache,
    ReadyPersistentCache,
    SourceUnavailable,
    Unsupported,
    InvalidImage,
    TimedOut,
    ProviderFailed
};

struct ThumbnailResult {
    std::uint64_t generation = 0;
    std::uint64_t request_id = 0;
    std::uint64_t cache_key = 0;
    ThumbnailStatus status = ThumbnailStatus::Unsupported;
    std::shared_ptr<const ThumbnailPixels> pixels;
    std::string error;
};

struct ThumbnailWorkerOptions {
    // Shell icons may depend on the link itself or Shell state, even with an offline target.
    // Their UI owns invalidation and opts out of the file preview cache.
    bool cache_by_source_metadata = true;
    // Supply the physical-core count from platform integration when known.
    // Zero falls back to std::thread::hardware_concurrency().
    std::size_t physical_core_count = 0;
    std::size_t max_workers = 8; // Always clamped to the PLAN maximum of 8.
    std::chrono::milliseconds item_timeout{5000};
    std::size_t memory_cache_bytes = 256ull * 1024ull * 1024ull;
    std::filesystem::path persistent_cache_directory;
    std::uintmax_t persistent_cache_bytes = 2ull * 1024ull * 1024ull * 1024ull;
    std::size_t max_thumbnail_bytes = 64ull * 1024ull * 1024ull;
};

class ThumbnailWorker {
public:
    using Callback = std::function<void(ThumbnailResult)>;

    explicit ThumbnailWorker(ThumbnailProvider provider,
                             ThumbnailWorkerOptions options = {});
    ~ThumbnailWorker();
    ThumbnailWorker(const ThumbnailWorker &) = delete;
    ThumbnailWorker &operator=(const ThumbnailWorker &) = delete;

    // Starts a new visible-set generation and cancels every older request.
    std::uint64_t begin_generation();
    std::uint64_t current_generation() const;

    // Returns zero when generation is stale, dimensions are zero, or no
    // provider was supplied. Callbacks run on a pool thread.
    std::uint64_t request(std::uint64_t generation,
                          ThumbnailRequest request,
                          Callback callback);
    void cancel(std::uint64_t request_id);
    void cancel_generation(std::uint64_t generation);
    void promote_visible(std::uint64_t request_id);

    // Pausing cooperatively stops active providers and requeues unfinished
    // requests. No new callback is delivered until resume_after_scrolling().
    void pause_for_scrolling();
    void resume_after_scrolling();
    bool paused() const;

    void clear_memory_cache();
    std::size_t memory_cache_usage() const;
    void prune_persistent_cache();
    std::size_t worker_count() const;

    // Stable FNV-1a key over normalized path, mtime, file size and resolution.
    // Virtual Shell items use their identifier and resolution without filesystem metadata.
    // Returns zero and sets error when filesystem source metadata cannot be read.
    static std::uint64_t make_cache_key(const std::filesystem::path &source,
                                        ThumbnailSize size,
                                        std::string &error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pbfiler
