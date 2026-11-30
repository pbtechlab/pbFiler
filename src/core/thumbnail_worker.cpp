#include "core/thumbnail_worker.h"

#include "core/path.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <limits>
#include <list>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace pbfiler {
namespace {

constexpr std::uint64_t fnv_offset = 14695981039346656037ull;
constexpr std::uint64_t fnv_prime = 1099511628211ull;
constexpr std::array<char, 8> cache_magic{'P', 'B', 'T', 'H', 'M', 'B', '1', '\0'};
constexpr std::uint32_t cache_version = 1;
constexpr std::uintmax_t cache_header_bytes = 44;

void hash_bytes(std::uint64_t &hash, const void *data, std::size_t size)
{
    const auto *bytes = static_cast<const unsigned char *>(data);
    for (std::size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= fnv_prime;
    }
}

template <typename Integer>
void hash_integer(std::uint64_t &hash, Integer value)
{
    using Unsigned = std::make_unsigned_t<Integer>;
    auto bits = static_cast<Unsigned>(value);
    for (std::size_t index = 0; index < sizeof(bits); ++index) {
        const auto byte = static_cast<unsigned char>((bits >> (index * 8)) & 0xffu);
        hash_bytes(hash, &byte, 1);
    }
}

std::uint64_t hash_payload(const std::vector<std::uint8_t> &rgba)
{
    auto hash = fnv_offset;
    if (!rgba.empty()) {
        hash_bytes(hash, rgba.data(), rgba.size());
    }
    return hash;
}

std::filesystem::path folded_normalized_path(const std::filesystem::path &source)
{
    auto normalized = path::normalize(source);
    if constexpr (std::is_same_v<std::filesystem::path::value_type, wchar_t>) {
        auto native = normalized.native();
        std::transform(native.begin(), native.end(), native.begin(), [](wchar_t ch) {
            return static_cast<wchar_t>(std::towlower(ch));
        });
        normalized = std::filesystem::path(std::move(native));
    }
    return normalized;
}

std::uint64_t calculate_cache_key(const std::filesystem::path &source,
                                  ThumbnailSize size,
                                  std::string &error)
{
    error.clear();
    if (size.width == 0 || size.height == 0) {
        error = "thumbnail.invalid_size";
        return 0;
    }
    if (path::is_shell_namespace(source)) {
        const auto normalized = path::to_utf8(folded_normalized_path(source));
        auto hash = fnv_offset;
        hash_bytes(hash, normalized.data(), normalized.size());
        hash_integer(hash, size.width);
        hash_integer(hash, size.height);
        return hash == 0 ? 1 : hash;
    }
    std::error_code metadata_error;
    const auto status = std::filesystem::status(source, metadata_error);
    if (metadata_error || !std::filesystem::exists(status)) {
        error = metadata_error ? metadata_error.message() : "thumbnail.source_missing";
        return 0;
    }
    const auto modified = std::filesystem::last_write_time(source, metadata_error);
    if (metadata_error) {
        error = metadata_error.message();
        return 0;
    }
    std::uintmax_t file_size = 0;
    if (std::filesystem::is_regular_file(status)) {
        file_size = std::filesystem::file_size(source, metadata_error);
        if (metadata_error) {
            error = metadata_error.message();
            return 0;
        }
    }

    const auto normalized = path::to_utf8(folded_normalized_path(source));
    const auto modified_ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(
        modified.time_since_epoch()).count();
    auto hash = fnv_offset;
    hash_integer(hash, static_cast<std::uint64_t>(normalized.size()));
    hash_bytes(hash, normalized.data(), normalized.size());
    hash_integer(hash, static_cast<std::int64_t>(modified_ticks));
    hash_integer(hash, file_size);
    hash_integer(hash, size.width);
    hash_integer(hash, size.height);
    return hash == 0 ? 1 : hash;
}

std::string hexadecimal_key(std::uint64_t key)
{
    std::ostringstream output;
    output << std::hex << std::setfill('0') << std::setw(16) << key;
    return output.str();
}

void write_u32(std::ostream &output, std::uint32_t value)
{
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        output.put(static_cast<char>((value >> shift) & 0xffu));
    }
}

void write_u64(std::ostream &output, std::uint64_t value)
{
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        output.put(static_cast<char>((value >> shift) & 0xffu));
    }
}

bool read_u32(std::istream &input, std::uint32_t &value)
{
    value = 0;
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        const auto byte = input.get();
        if (byte == std::char_traits<char>::eof()) {
            return false;
        }
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(byte)) << shift;
    }
    return true;
}

bool read_u64(std::istream &input, std::uint64_t &value)
{
    value = 0;
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        const auto byte = input.get();
        if (byte == std::char_traits<char>::eof()) {
            return false;
        }
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(byte)) << shift;
    }
    return true;
}

bool valid_pixel_count(std::uint32_t width, std::uint32_t height,
                       std::size_t bytes, std::size_t maximum)
{
    if (width == 0 || height == 0) {
        return false;
    }
    constexpr auto size_max = std::numeric_limits<std::size_t>::max();
    if (static_cast<std::size_t>(height) > size_max / 4
        || static_cast<std::size_t>(width) > size_max
            / (static_cast<std::size_t>(height) * 4)) {
        return false;
    }
    const auto expected = static_cast<std::size_t>(width)
        * static_cast<std::size_t>(height) * 4;
    return bytes == expected && expected <= maximum;
}

} // namespace

bool ThumbnailPixels::valid() const
{
    return valid_pixel_count(width, height, rgba.size(),
                             std::numeric_limits<std::size_t>::max());
}

struct ThumbnailWorker::Impl {
    struct RequestState {
        std::uint64_t generation = 0;
        std::uint64_t id = 0;
        ThumbnailRequest request;
        Callback callback;
        ThumbnailPriority priority = ThumbnailPriority::Visible;
        std::uint64_t queue_version = 0;
        std::atomic_bool cancelled{false};
        bool active = false;
        bool completed = false;
        bool pause_interrupted = false;
        std::shared_ptr<std::stop_source> active_stop;
    };

    struct QueueItem {
        ThumbnailPriority priority = ThumbnailPriority::Visible;
        std::uint64_t sequence = 0;
        std::uint64_t version = 0;
        std::shared_ptr<RequestState> state;
    };

    struct QueueCompare {
        bool operator()(const QueueItem &left, const QueueItem &right) const
        {
            if (left.priority != right.priority) {
                return static_cast<int>(left.priority) > static_cast<int>(right.priority);
            }
            return left.sequence > right.sequence;
        }
    };

    struct MemoryEntry {
        std::shared_ptr<const ThumbnailPixels> pixels;
        std::size_t bytes = 0;
        std::list<std::uint64_t>::iterator lru;
    };

    struct DiskEntry {
        std::filesystem::path path;
        std::uintmax_t bytes = 0;
        std::filesystem::file_time_type last_use{};
    };

    explicit Impl(ThumbnailProvider provider_value, ThumbnailWorkerOptions options_value)
        : provider(std::move(provider_value)), options(std::move(options_value))
    {
        auto cores = options.physical_core_count;
        if (cores == 0) {
            cores = std::thread::hardware_concurrency();
        }
        if (cores == 0) {
            cores = 2;
        }
        const auto desired = cores > 1 ? cores - 1 : 1;
        const auto configured_limit = std::max<std::size_t>(1, options.max_workers);
        pool_size = std::min({desired, configured_limit, std::size_t{8}});
        workers.reserve(pool_size);
        for (std::size_t index = 0; index < pool_size; ++index) {
            workers.emplace_back([this](std::stop_token stop) { worker_loop(stop); });
        }
    }

    ~Impl()
    {
        std::vector<std::shared_ptr<std::stop_source>> active;
        {
            std::lock_guard lock(queue_mutex);
            stopping = true;
            for (auto &[id, state] : requests) {
                (void)id;
                state->cancelled = true;
                if (state->active_stop) {
                    active.push_back(state->active_stop);
                }
            }
            requests.clear();
            queue = decltype(queue){};
        }
        for (const auto &source : active) {
            source->request_stop();
        }
        for (auto &worker : workers) {
            worker.request_stop();
        }
        queue_ready.notify_all();
        workers.clear(); // jthread joins while all other Impl state is alive.
    }

    void enqueue_locked(const std::shared_ptr<RequestState> &state)
    {
        state->active = false;
        ++state->queue_version;
        queue.push({state->priority, ++queue_sequence,
                    state->queue_version, state});
    }

    bool current_locked(const std::shared_ptr<RequestState> &state) const
    {
        const auto found = requests.find(state->id);
        return found != requests.end() && found->second == state
            && !state->cancelled.load(std::memory_order_relaxed)
            && !state->completed
            && state->generation == generation.load(std::memory_order_relaxed);
    }

    void abandon(const std::shared_ptr<RequestState> &state)
    {
        std::lock_guard lock(queue_mutex);
        state->active = false;
        state->active_stop.reset();
        const auto found = requests.find(state->id);
        if (found != requests.end() && found->second == state) {
            requests.erase(found);
        }
    }

    void requeue(const std::shared_ptr<RequestState> &state)
    {
        {
            std::lock_guard lock(queue_mutex);
            state->active_stop.reset();
            state->pause_interrupted = false;
            if (!current_locked(state)) {
                state->active = false;
                return;
            }
            enqueue_locked(state);
        }
        queue_ready.notify_one();
    }

    void complete(const std::shared_ptr<RequestState> &state, ThumbnailResult result)
    {
        Callback callback;
        {
            std::lock_guard lock(queue_mutex);
            state->active_stop.reset();
            state->pause_interrupted = false;
            if (!current_locked(state)) {
                state->active = false;
                return;
            }
            if (scrolling_paused) {
                enqueue_locked(state);
                queue_ready.notify_one();
                return;
            }
            state->active = false;
            state->completed = true;
            callback = state->callback;
            requests.erase(state->id);
        }
        if (callback) {
            try {
                callback(std::move(result));
            } catch (...) {
                // Client callbacks must not terminate a persistent pool worker.
            }
        }
    }

    std::shared_ptr<const ThumbnailPixels> memory_get(std::uint64_t key)
    {
        std::lock_guard lock(memory_mutex);
        const auto found = memory_cache.find(key);
        if (found == memory_cache.end()) {
            return {};
        }
        memory_lru.splice(memory_lru.begin(), memory_lru, found->second.lru);
        return found->second.pixels;
    }

    void memory_put(std::uint64_t key,
                    const std::shared_ptr<const ThumbnailPixels> &pixels)
    {
        if (!pixels || options.memory_cache_bytes == 0
            || pixels->byte_size() > options.memory_cache_bytes) {
            return;
        }
        std::lock_guard lock(memory_mutex);
        if (const auto existing = memory_cache.find(key); existing != memory_cache.end()) {
            memory_bytes -= existing->second.bytes;
            memory_lru.erase(existing->second.lru);
            memory_cache.erase(existing);
        }
        memory_lru.push_front(key);
        memory_cache.emplace(key, MemoryEntry{pixels, pixels->byte_size(), memory_lru.begin()});
        memory_bytes += pixels->byte_size();
        while (memory_bytes > options.memory_cache_bytes && !memory_lru.empty()) {
            const auto victim_key = memory_lru.back();
            const auto victim = memory_cache.find(victim_key);
            if (victim != memory_cache.end()) {
                memory_bytes -= victim->second.bytes;
                memory_cache.erase(victim);
            }
            memory_lru.pop_back();
        }
    }

    std::filesystem::path disk_path(std::uint64_t key) const
    {
        return options.persistent_cache_directory / (hexadecimal_key(key) + ".pbt");
    }

    void remove_corrupt_locked(const std::filesystem::path &target)
    {
        std::error_code error;
        std::filesystem::remove(target, error);
    }

    std::shared_ptr<const ThumbnailPixels> disk_get(std::uint64_t key)
    {
        if (options.persistent_cache_directory.empty()
            || options.persistent_cache_bytes == 0) {
            return {};
        }
        std::call_once(initial_disk_prune, [this] { prune_disk(); });
        std::lock_guard lock(disk_mutex);
        const auto target = disk_path(key);
        std::ifstream input(target, std::ios::binary);
        if (!input) {
            return {};
        }
        std::array<char, cache_magic.size()> magic{};
        input.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        std::uint32_t version = 0;
        std::uint64_t stored_key = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint64_t payload_bytes = 0;
        std::uint64_t checksum = 0;
        const bool header_valid = input
            && magic == cache_magic
            && read_u32(input, version)
            && read_u64(input, stored_key)
            && read_u32(input, width)
            && read_u32(input, height)
            && read_u64(input, payload_bytes)
            && read_u64(input, checksum)
            && version == cache_version && stored_key == key
            && payload_bytes <= options.max_thumbnail_bytes
            && payload_bytes <= std::numeric_limits<std::size_t>::max()
            && valid_pixel_count(width, height,
                                 static_cast<std::size_t>(payload_bytes),
                                 options.max_thumbnail_bytes);
        if (!header_valid) {
            input.close();
            remove_corrupt_locked(target);
            return {};
        }
        auto pixels = std::make_shared<ThumbnailPixels>();
        pixels->width = width;
        pixels->height = height;
        pixels->rgba.resize(static_cast<std::size_t>(payload_bytes));
        input.read(reinterpret_cast<char *>(pixels->rgba.data()),
                   static_cast<std::streamsize>(pixels->rgba.size()));
        const bool payload_valid = input
            && input.peek() == std::char_traits<char>::eof()
            && hash_payload(pixels->rgba) == checksum;
        if (!payload_valid) {
            input.close();
            remove_corrupt_locked(target);
            return {};
        }
        input.close();
        std::error_code touch_error;
        std::filesystem::last_write_time(
            target, std::filesystem::file_time_type::clock::now(), touch_error);
        return pixels;
    }

    void disk_put(std::uint64_t key, const ThumbnailPixels &pixels)
    {
        if (options.persistent_cache_directory.empty()
            || options.persistent_cache_bytes == 0
            || pixels.byte_size() > options.max_thumbnail_bytes
            || static_cast<std::uintmax_t>(pixels.byte_size()) + cache_header_bytes
                > options.persistent_cache_bytes) {
            return;
        }
        std::lock_guard lock(disk_mutex);
        std::error_code error;
        std::filesystem::create_directories(options.persistent_cache_directory, error);
        if (error) {
            return;
        }
        const auto target = disk_path(key);
        if (std::filesystem::exists(target, error) && !error) {
            return;
        }
        error.clear();
        static std::atomic<std::uint64_t> temporary_sequence{0};
        const auto temporary_name = ".pbfiler-thumb-" + hexadecimal_key(key) + "-"
            + std::to_string(temporary_sequence.fetch_add(1, std::memory_order_relaxed) + 1)
            + ".tmp";
        const auto temporary = options.persistent_cache_directory / temporary_name;
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            if (!output) {
                return;
            }
            output.write(cache_magic.data(), static_cast<std::streamsize>(cache_magic.size()));
            write_u32(output, cache_version);
            write_u64(output, key);
            write_u32(output, pixels.width);
            write_u32(output, pixels.height);
            write_u64(output, static_cast<std::uint64_t>(pixels.rgba.size()));
            write_u64(output, hash_payload(pixels.rgba));
            output.write(reinterpret_cast<const char *>(pixels.rgba.data()),
                         static_cast<std::streamsize>(pixels.rgba.size()));
            output.flush();
            if (!output) {
                output.close();
                std::filesystem::remove(temporary, error);
                return;
            }
        }
        std::filesystem::rename(temporary, target, error);
        if (error) {
            std::error_code target_error;
            const bool won_by_another_worker = std::filesystem::exists(target, target_error)
                && !target_error;
            std::filesystem::remove(temporary, target_error);
            if (!won_by_another_worker) {
                return;
            }
        }
        prune_disk_locked();
    }

    void prune_disk_locked()
    {
        if (options.persistent_cache_directory.empty()) {
            return;
        }
        std::error_code error;
        std::filesystem::directory_iterator iterator(
            options.persistent_cache_directory,
            std::filesystem::directory_options::skip_permission_denied,
            error);
        const std::filesystem::directory_iterator end;
        if (error) {
            return;
        }
        std::vector<DiskEntry> entries;
        std::uintmax_t total = 0;
        for (; iterator != end; iterator.increment(error)) {
            if (error) {
                error.clear();
                continue;
            }
            const auto &item = *iterator;
            const auto filename = path::to_utf8(item.path().filename());
            if (item.path().extension() == ".tmp"
                && filename.rfind(".pbfiler-thumb-", 0) == 0) {
                std::filesystem::remove(item.path(), error);
                error.clear();
                continue;
            }
            if (item.path().extension() != ".pbt" || !item.is_regular_file(error)) {
                error.clear();
                continue;
            }
            const auto bytes = item.file_size(error);
            if (error) {
                error.clear();
                continue;
            }
            const auto last_use = item.last_write_time(error);
            entries.push_back({item.path(), bytes,
                               error ? std::filesystem::file_time_type::min() : last_use});
            error.clear();
            total += bytes;
        }
        std::sort(entries.begin(), entries.end(), [](const auto &left, const auto &right) {
            return left.last_use < right.last_use;
        });
        for (const auto &entry : entries) {
            if (total <= options.persistent_cache_bytes) {
                break;
            }
            if (std::filesystem::remove(entry.path, error) && !error) {
                total = entry.bytes > total ? 0 : total - entry.bytes;
            }
            error.clear();
        }
    }

    void prune_disk()
    {
        std::lock_guard lock(disk_mutex);
        prune_disk_locked();
    }

    void worker_loop(std::stop_token worker_stop)
    {
        while (!worker_stop.stop_requested()) {
            std::shared_ptr<RequestState> state;
            {
                std::unique_lock lock(queue_mutex);
                queue_ready.wait(lock, worker_stop, [this] {
                    return stopping || (!scrolling_paused && !queue.empty());
                });
                if (worker_stop.stop_requested() || stopping) {
                    return;
                }
                while (!queue.empty()) {
                    auto item = queue.top();
                    queue.pop();
                    if (!item.state || item.version != item.state->queue_version
                        || item.state->active || !current_locked(item.state)) {
                        continue;
                    }
                    state = std::move(item.state);
                    state->active = true;
                    state->pause_interrupted = false;
                    break;
                }
            }
            if (!state) {
                continue;
            }
            process(state, worker_stop);
        }
    }

    void process(const std::shared_ptr<RequestState> &state,
                 std::stop_token worker_stop)
    {
        ThumbnailResult result;
        result.generation = state->generation;
        result.request_id = state->id;
        if (options.cache_by_source_metadata) {
            std::string key_error;
            const auto key = calculate_cache_key(state->request.path, state->request.size, key_error);
            result.cache_key = key;
            if (key == 0) {
                result.status = ThumbnailStatus::SourceUnavailable;
                result.error = key_error.empty() ? "thumbnail.source_unavailable" : key_error;
                complete(state, std::move(result));
                return;
            }

            if (auto cached = memory_get(key)) {
                result.status = ThumbnailStatus::ReadyMemoryCache;
                result.pixels = std::move(cached);
                complete(state, std::move(result));
                return;
            }
            if (auto cached = disk_get(key)) {
                memory_put(key, cached);
                result.status = ThumbnailStatus::ReadyPersistentCache;
                result.pixels = std::move(cached);
                complete(state, std::move(result));
                return;
            }
        }

        auto provider_stop = std::make_shared<std::stop_source>();
        {
            std::lock_guard lock(queue_mutex);
            if (!current_locked(state)) {
                state->active = false;
                return;
            }
            if (scrolling_paused) {
                enqueue_locked(state);
                queue_ready.notify_one();
                return;
            }
            state->active_stop = provider_stop;
            state->pause_interrupted = false;
        }
        std::stop_callback stop_with_worker(worker_stop, [provider_stop] {
            provider_stop->request_stop();
        });
        auto timed_out = std::make_shared<std::atomic_bool>(false);
        std::jthread timeout_thread;
        if (options.item_timeout > std::chrono::milliseconds::zero()) {
            const auto timeout = options.item_timeout;
            timeout_thread = std::jthread(
                [provider_stop, timed_out, timeout](std::stop_token timer_stop) {
                    std::mutex timer_mutex;
                    std::condition_variable_any timer_ready;
                    std::unique_lock lock(timer_mutex);
                    timer_ready.wait_for(lock, timer_stop, timeout, [] { return false; });
                    if (!timer_stop.stop_requested()) {
                        timed_out->store(true, std::memory_order_relaxed);
                        provider_stop->request_stop();
                    }
                });
        }

        ThumbnailPixels generated;
        std::string provider_error;
        try {
            generated = provider(state->request.path, state->request.size,
                                 provider_stop->get_token());
        } catch (const std::exception &error) {
            provider_error = error.what();
        } catch (...) {
            provider_error = "thumbnail.provider_failed";
        }
        if (timeout_thread.joinable()) {
            timeout_thread.request_stop();
            timeout_thread.join();
        }

        bool pause_interrupted = false;
        bool still_current = false;
        {
            std::lock_guard lock(queue_mutex);
            pause_interrupted = state->pause_interrupted;
            state->active_stop.reset();
            still_current = current_locked(state);
        }
        if (!still_current || worker_stop.stop_requested()) {
            abandon(state);
            return;
        }
        if (pause_interrupted) {
            if (options.cache_by_source_metadata && !timed_out->load(std::memory_order_relaxed)
                && provider_error.empty() && generated.valid()
                && generated.byte_size() <= options.max_thumbnail_bytes) {
                auto pixels = std::make_shared<const ThumbnailPixels>(std::move(generated));
                memory_put(result.cache_key, pixels);
                disk_put(result.cache_key, *pixels);
            }
            requeue(state);
            return;
        }
        if (timed_out->load(std::memory_order_relaxed)) {
            result.status = ThumbnailStatus::TimedOut;
            result.error = "thumbnail.timeout";
            complete(state, std::move(result));
            return;
        }
        if (!provider_error.empty()) {
            result.status = ThumbnailStatus::ProviderFailed;
            result.error = std::move(provider_error);
            complete(state, std::move(result));
            return;
        }
        if (generated.width == 0 && generated.height == 0 && generated.rgba.empty()) {
            result.status = ThumbnailStatus::Unsupported;
            result.error = "thumbnail.unsupported";
            complete(state, std::move(result));
            return;
        }
        if (!generated.valid() || generated.byte_size() > options.max_thumbnail_bytes) {
            result.status = ThumbnailStatus::InvalidImage;
            result.error = "thumbnail.invalid_image";
            complete(state, std::move(result));
            return;
        }

        auto pixels = std::make_shared<const ThumbnailPixels>(std::move(generated));
        if (options.cache_by_source_metadata) {
            memory_put(result.cache_key, pixels);
            disk_put(result.cache_key, *pixels);
        }
        result.status = ThumbnailStatus::ReadyGenerated;
        result.pixels = std::move(pixels);
        complete(state, std::move(result));
    }

    ThumbnailProvider provider;
    ThumbnailWorkerOptions options;
    std::size_t pool_size = 1;

    mutable std::mutex queue_mutex;
    std::condition_variable_any queue_ready;
    std::priority_queue<QueueItem, std::vector<QueueItem>, QueueCompare> queue;
    std::unordered_map<std::uint64_t, std::shared_ptr<RequestState>> requests;
    std::uint64_t next_request_id = 0;
    std::uint64_t queue_sequence = 0;
    std::atomic<std::uint64_t> generation{0};
    bool scrolling_paused = false;
    bool stopping = false;

    mutable std::mutex memory_mutex;
    std::unordered_map<std::uint64_t, MemoryEntry> memory_cache;
    std::list<std::uint64_t> memory_lru;
    std::size_t memory_bytes = 0;

    std::mutex disk_mutex;
    std::once_flag initial_disk_prune;
    std::vector<std::jthread> workers;
};

ThumbnailWorker::ThumbnailWorker(ThumbnailProvider provider,
                                 ThumbnailWorkerOptions options)
    : impl_(std::make_unique<Impl>(std::move(provider), std::move(options)))
{
}

ThumbnailWorker::~ThumbnailWorker() = default;

std::uint64_t ThumbnailWorker::begin_generation()
{
    const auto next = impl_->generation.fetch_add(1, std::memory_order_relaxed) + 1;
    std::vector<std::shared_ptr<std::stop_source>> active;
    {
        std::lock_guard lock(impl_->queue_mutex);
        for (auto &[id, state] : impl_->requests) {
            (void)id;
            state->cancelled = true;
            if (state->active_stop) {
                active.push_back(state->active_stop);
            }
        }
        impl_->requests.clear();
        impl_->queue = decltype(impl_->queue){};
    }
    for (const auto &source : active) {
        source->request_stop();
    }
    impl_->queue_ready.notify_all();
    return next;
}

std::uint64_t ThumbnailWorker::current_generation() const
{
    return impl_->generation.load(std::memory_order_relaxed);
}

std::uint64_t ThumbnailWorker::request(std::uint64_t generation,
                                       ThumbnailRequest request,
                                       Callback callback)
{
    if (!impl_->provider || request.size.width == 0 || request.size.height == 0) {
        return 0;
    }
    auto state = std::make_shared<Impl::RequestState>();
    state->generation = generation;
    state->request = std::move(request);
    state->request.path = path::normalize(state->request.path);
    state->priority = state->request.priority;
    state->callback = std::move(callback);
    {
        std::lock_guard lock(impl_->queue_mutex);
        if (impl_->stopping
            || generation != impl_->generation.load(std::memory_order_relaxed)) {
            return 0;
        }
        state->id = ++impl_->next_request_id;
        impl_->requests.emplace(state->id, state);
        impl_->enqueue_locked(state);
    }
    impl_->queue_ready.notify_one();
    return state->id;
}

void ThumbnailWorker::cancel(std::uint64_t request_id)
{
    std::shared_ptr<std::stop_source> active;
    {
        std::lock_guard lock(impl_->queue_mutex);
        const auto found = impl_->requests.find(request_id);
        if (found == impl_->requests.end()) {
            return;
        }
        found->second->cancelled = true;
        active = found->second->active_stop;
        impl_->requests.erase(found);
    }
    if (active) {
        active->request_stop();
    }
}

void ThumbnailWorker::cancel_generation(std::uint64_t generation)
{
    std::vector<std::shared_ptr<std::stop_source>> active;
    {
        std::lock_guard lock(impl_->queue_mutex);
        for (auto iterator = impl_->requests.begin(); iterator != impl_->requests.end();) {
            auto &state = iterator->second;
            if (state->generation != generation) {
                ++iterator;
                continue;
            }
            state->cancelled = true;
            if (state->active_stop) {
                active.push_back(state->active_stop);
            }
            iterator = impl_->requests.erase(iterator);
        }
    }
    for (const auto &source : active) {
        source->request_stop();
    }
}

void ThumbnailWorker::promote_visible(std::uint64_t request_id)
{
    {
        std::lock_guard lock(impl_->queue_mutex);
        const auto found = impl_->requests.find(request_id);
        if (found == impl_->requests.end()) {
            return;
        }
        auto &state = found->second;
        state->priority = ThumbnailPriority::Visible;
        if (!state->active && !state->completed
            && !state->cancelled.load(std::memory_order_relaxed)) {
            impl_->enqueue_locked(state);
        }
    }
    impl_->queue_ready.notify_one();
}

void ThumbnailWorker::pause_for_scrolling()
{
    std::vector<std::shared_ptr<std::stop_source>> active;
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->scrolling_paused = true;
        for (auto &[id, state] : impl_->requests) {
            (void)id;
            if (state->active) {
                state->pause_interrupted = true;
                if (state->active_stop) {
                    active.push_back(state->active_stop);
                }
            }
        }
    }
    for (const auto &source : active) {
        source->request_stop();
    }
}

void ThumbnailWorker::resume_after_scrolling()
{
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->scrolling_paused = false;
    }
    impl_->queue_ready.notify_all();
}

bool ThumbnailWorker::paused() const
{
    std::lock_guard lock(impl_->queue_mutex);
    return impl_->scrolling_paused;
}

void ThumbnailWorker::clear_memory_cache()
{
    std::lock_guard lock(impl_->memory_mutex);
    impl_->memory_cache.clear();
    impl_->memory_lru.clear();
    impl_->memory_bytes = 0;
}

std::size_t ThumbnailWorker::memory_cache_usage() const
{
    std::lock_guard lock(impl_->memory_mutex);
    return impl_->memory_bytes;
}

void ThumbnailWorker::prune_persistent_cache()
{
    impl_->prune_disk();
}

std::size_t ThumbnailWorker::worker_count() const
{
    return impl_->pool_size;
}

std::uint64_t ThumbnailWorker::make_cache_key(const std::filesystem::path &source,
                                              ThumbnailSize size,
                                              std::string &error)
{
    return calculate_cache_key(source, size, error);
}

} // namespace pbfiler
