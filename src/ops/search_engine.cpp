#include "ops/search_engine.h"

#include "core/path.h"
#include "core/scan_worker.h"
#include "model/file_list_model.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <memory>
#include <stdexcept>
#include <array>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace pbfiler {
namespace {

class SearchPattern {
public:
    SearchPattern(std::string_view pattern, bool insensitive) {
        int error = 0; PCRE2_SIZE offset = 0;
        code_.reset(pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(),
            PCRE2_UTF | PCRE2_UCP | PCRE2_AUTO_CALLOUT | PCRE2_MULTILINE
                | (insensitive ? PCRE2_CASELESS : 0), &error, &offset, nullptr));
        if (!code_) {
            std::array<PCRE2_UCHAR, 256> message{};
            pcre2_get_error_message(error, message.data(), message.size());
            throw std::runtime_error("PCRE2 @" + std::to_string(offset) + ": "
                + reinterpret_cast<const char *>(message.data()));
        }
    }
    class Matcher {
    public:
      explicit Matcher(const SearchPattern *pattern)
        : code_(pattern ? pattern->code_.get() : nullptr),
          data_(code_ ? pcre2_match_data_create_from_pattern(code_, nullptr) : nullptr, pcre2_match_data_free),
          context_(code_ ? pcre2_match_context_create(nullptr) : nullptr, pcre2_match_context_free) {
        if (!code_) return;
        if (!data_ || !context_) throw std::runtime_error("PCRE2 allocation failed");
        pcre2_set_match_limit(context_.get(), 1000000);
        pcre2_set_depth_limit(context_.get(), 1000);
        pcre2_set_heap_limit(context_.get(), 8192);
        pcre2_set_callout(context_.get(), [](pcre2_callout_block *, void *value) {
            return (*static_cast<const std::function<bool()> *>(value))() ? PCRE2_ERROR_CALLOUT : 0;
        }, nullptr);
      }
      bool matches(std::string_view text, const std::function<bool()> &cancelled) {
        pcre2_set_callout(context_.get(), [](pcre2_callout_block *, void *value) {
            return (*static_cast<const std::function<bool()> *>(value))() ? PCRE2_ERROR_CALLOUT : 0;
        }, const_cast<std::function<bool()> *>(&cancelled));
        const auto result = pcre2_match(code_, reinterpret_cast<PCRE2_SPTR>(text.data()),
            text.size(), 0, 0, data_.get(), context_.get());
        if (cancelled()) return false;
        if (result == PCRE2_ERROR_MATCHLIMIT || result == PCRE2_ERROR_DEPTHLIMIT || result == PCRE2_ERROR_HEAPLIMIT)
            throw std::runtime_error("search.regex_limit");
        return result >= 0;
      }
    private:
      pcre2_code *code_;
      std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)> data_;
      std::unique_ptr<pcre2_match_context, decltype(&pcre2_match_context_free)> context_;
    };
private:
    std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)> code_{nullptr, pcre2_code_free};
};

void append_utf8(std::string &out, std::uint32_t cp) {
    if (cp <= 0x7f) out += static_cast<char>(cp);
    else if (cp <= 0x7ff) { out += static_cast<char>(0xc0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 63)); }
    else if (cp <= 0xffff) { out += static_cast<char>(0xe0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 63)); out += static_cast<char>(0x80 | (cp & 63)); }
    else { out += static_cast<char>(0xf0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 63)); out += static_cast<char>(0x80 | ((cp >> 6) & 63)); out += static_cast<char>(0x80 | (cp & 63)); }
}

std::string decode_search_text(std::string bytes) {
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(bytes[i]); };
    if (bytes.size() >= 2 && ((byte(0) == 0xff && byte(1) == 0xfe) || (byte(0) == 0xfe && byte(1) == 0xff))) {
        const bool little = byte(0) == 0xff;
        std::string result;
        const auto unit = [&](std::size_t i) -> std::uint32_t { return little ? byte(i) | (byte(i+1) << 8) : (byte(i) << 8) | byte(i+1); };
        for (std::size_t i = 2; i+1 < bytes.size(); i += 2) {
            auto cp = unit(i);
            if (cp >= 0xd800 && cp <= 0xdbff && i+3 < bytes.size()) {
                const auto low = unit(i+2);
                if (low >= 0xdc00 && low <= 0xdfff) { cp = 0x10000 + ((cp-0xd800) << 10) + low-0xdc00; i += 2; }
            }
            if (cp >= 0xd800 && cp <= 0xdfff) cp = 0xfffd;
            append_utf8(result, cp);
        }
        return result;
    }
    if (bytes.size() >= 3 && byte(0) == 0xef && byte(1) == 0xbb && byte(2) == 0xbf) bytes.erase(0,3);
#if defined(_WIN32)
    if (!bytes.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0) == 0) {
        const auto size = MultiByteToWideChar(932, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
        std::wstring wide(size, L'\0');
        MultiByteToWideChar(932, 0, bytes.data(), static_cast<int>(bytes.size()), wide.data(), size);
        return path::to_utf8(std::filesystem::path(wide));
    }
#endif
    return bytes;
}

bool regex_content_matches(const std::filesystem::path &file, const SearchRequest &request,
                           SearchPattern::Matcher &pattern, const std::function<bool()> &cancelled,
                           std::optional<std::uintmax_t> known_size = {}) {
    std::error_code error;
    const auto size = known_size ? *known_size : std::filesystem::file_size(file, error);
    if (error || size > request.content_size_limit) return false;
    std::ifstream input(file, std::ios::binary);
    if (!input) return false;
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, 64 * 1024> buffer{};
    while (input && !cancelled()) {
        input.read(buffer.data(), buffer.size());
        bytes.append(buffer.data(), static_cast<std::size_t>(input.gcount()));
        if (bytes.size() > request.content_size_limit) return false;
    }
    if (cancelled()) return false;
    return pattern.matches(decode_search_text(std::move(bytes)), cancelled);
}

std::vector<std::string> content_patterns(std::string_view text)
{
    std::vector<std::string> patterns{std::string(text)};
    std::u16string utf16;
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        std::uint32_t code = first;
        int continuation = 0;
        if (first >= 0xC2 && first <= 0xDF) { code = first & 0x1F; continuation = 1; }
        else if (first >= 0xE0 && first <= 0xEF) { code = first & 0x0F; continuation = 2; }
        else if (first >= 0xF0 && first <= 0xF4) { code = first & 7; continuation = 3; }
        else if (first >= 0x80) return patterns;
        if (i + continuation > text.size()) return patterns;
        for (int n = 0; n < continuation; ++n) {
            const auto next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xC0) != 0x80) return patterns;
            code = (code << 6) | (next & 0x3F);
        }
        if ((continuation == 1 && code < 0x80) || (continuation == 2 && code < 0x800)
            || (continuation == 3 && code < 0x10000) || code > 0x10FFFF
            || (code >= 0xD800 && code <= 0xDFFF)) return patterns;
        if (code > 0xFFFF) {
            code -= 0x10000;
            utf16.push_back(static_cast<char16_t>(0xD800 + (code >> 10)));
            utf16.push_back(static_cast<char16_t>(0xDC00 + (code & 1023)));
        } else utf16.push_back(static_cast<char16_t>(code));
    }
    std::string little, big;
    for (const auto ch : utf16) {
        little += static_cast<char>(ch & 255); little += static_cast<char>(ch >> 8);
        big += static_cast<char>(ch >> 8); big += static_cast<char>(ch & 255);
    }
    patterns.push_back(std::move(little)); patterns.push_back(std::move(big));
#if defined(_WIN32)
    const std::wstring wide(utf16.begin(), utf16.end());
    BOOL substituted = FALSE;
    const auto bytes = WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, &substituted);
    if (bytes > 0 && !substituted) {
        std::string sjis(static_cast<std::size_t>(bytes), '\0');
        if (WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, wide.data(), static_cast<int>(wide.size()),
                sjis.data(), bytes, nullptr, &substituted) > 0 && !substituted)
            patterns.push_back(std::move(sjis));
    }
#endif
    return patterns;
}

bool is_hidden_item(const std::filesystem::path &item, std::string_view name)
{
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(item.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES
        && (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
#else
    return path::is_hidden(item);
#endif
}

class LiteralContentMatcher {
public:
    explicit LiteralContentMatcher(const std::vector<std::string> &patterns) : patterns_(patterns) {
        for (const auto &pattern : patterns)
            if (!pattern.empty()) overlap_ = std::max(overlap_, pattern.size() - 1);
        buffer_.resize(64 * 1024 + overlap_);
    }
    bool matches(const std::filesystem::path &file, const SearchRequest &request,
                 const std::function<bool()> &cancelled, std::optional<std::uintmax_t> known_size = {}) {
        if (request.content.empty()) return true;
        std::error_code error;
        const auto size = known_size ? *known_size : std::filesystem::file_size(file, error);
        if (error || size == 0 || size > request.content_size_limit) return false;
        std::ifstream input(file, std::ios::binary);
        if (!input) return false;
        std::size_t carry = 0;
        while (input && !cancelled()) {
            input.read(buffer_.data() + carry, 64 * 1024);
            const auto count = static_cast<std::size_t>(input.gcount());
            if (!count) break;
            const std::string_view block(buffer_.data(), carry + count);
            for (const auto &pattern : patterns_)
                if (block.find(pattern) != std::string_view::npos) return true;
            carry = std::min(overlap_, block.size());
            std::memmove(buffer_.data(), buffer_.data() + block.size() - carry, carry);
        }
        return false;
    }
private:
    const std::vector<std::string> &patterns_;
    std::vector<char> buffer_;
    std::size_t overlap_ = 0;
};

} // namespace

std::string SearchEngine::validate(const SearchRequest &request)
{
    try {
        if (request.name_regular_expression && !request.name_filter.empty()) SearchPattern expression(request.name_filter, true);
        if (request.content_regular_expression && !request.content.empty()) SearchPattern expression(request.content, false);
    } catch (const std::exception &error) { return error.what(); }
    return {};
}

SearchEngine::SearchEngine()
    : thread_([this](std::stop_token stop) { run(stop); })
{
}

SearchEngine::~SearchEngine()
{
    thread_.request_stop();
    ready_.notify_all();
}

std::uint64_t SearchEngine::start(SearchRequest request, BatchCallback batch, DoneCallback done, ProgressCallback progress)
{
    const auto generation = generation_.fetch_add(1) + 1;
    {
        std::lock_guard lock(mutex_);
        pending_ = Work{generation, std::move(request), std::move(batch), std::move(done), std::move(progress)};
    }
    ready_.notify_one();
    return generation;
}

void SearchEngine::cancel()
{
    generation_.fetch_add(1);
    std::lock_guard lock(mutex_);
    pending_.reset();
}

bool SearchEngine::obsolete(std::uint64_t generation) const
{
    return generation_.load() != generation;
}

void SearchEngine::run(std::stop_token stop)
{
    while (!stop.stop_requested()) {
        Work work;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, stop, [this] { return pending_.has_value(); });
            if (stop.stop_requested()) {
                return;
            }
            work = std::move(*pending_);
            pending_.reset();
        }
        std::unique_ptr<SearchPattern> name_pattern, content_pattern;
        try {
            if (work.request.name_regular_expression && !work.request.name_filter.empty()) name_pattern = std::make_unique<SearchPattern>(work.request.name_filter, true);
            if (work.request.content_regular_expression && !work.request.content.empty()) content_pattern = std::make_unique<SearchPattern>(work.request.content, false);
        } catch (const std::exception &error) {
            if (!obsolete(work.generation) && work.done) work.done(work.generation, error.what());
            continue;
        }
        std::atomic<bool> worker_failed{false};
        const std::function<bool()> cancelled = [&] { return stop.stop_requested() || obsolete(work.generation) || worker_failed.load(); };
        const auto name_filter = FileListModel::compile_name_filter(work.request.name_filter);
        const auto literal_patterns = content_patterns(work.request.content);
        struct Candidate {
            std::filesystem::path path;
            bool directory = false;
            std::optional<FileEntry> metadata;
        };
        struct SharedScan {
            std::mutex mutex;
            std::condition_variable ready;
            std::deque<Candidate> candidates;
            std::vector<FileEntry> batch;
            std::string last_error;
            SearchProgress progress;
            bool enumerated = false;
        } shared;
        std::condition_variable space_ready;
        shared.batch.reserve(128);
        std::mutex callback_mutex;
        std::atomic<std::int64_t> next_progress{0};

        const auto remember_error = [&](std::string error) {
            if (error.empty()) return;
            std::lock_guard lock(shared.mutex);
            shared.last_error = std::move(error);
        };
        const auto progress = [&](bool force = false) {
            if (!work.progress || cancelled()) return;
            const auto now = std::chrono::steady_clock::now();
            const auto ticks = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            if (!force && ticks < next_progress.load(std::memory_order_relaxed)) return;
            std::lock_guard callback_lock(callback_mutex);
            if (!force && ticks < next_progress.load(std::memory_order_relaxed)) return;
            next_progress.store(ticks + 100, std::memory_order_relaxed);
            SearchProgress snapshot;
            std::vector<FileEntry> partial;
            {
                std::lock_guard lock(shared.mutex);
                snapshot = shared.progress;
                partial.swap(shared.batch);
            }
            try { if (!partial.empty() && work.batch) work.batch(work.generation, std::move(partial)); }
            catch (const std::exception &failure) { remember_error(failure.what()); }
            catch (...) { remember_error("search batch callback failed"); }
            try { work.progress(work.generation, snapshot); }
            catch (const std::exception &failure) { remember_error(failure.what()); }
            catch (...) { remember_error("search progress callback failed"); }
        };
        const auto publish = [&](std::vector<FileEntry> ready_batch) {
            if (ready_batch.empty() || cancelled()) return;
            try {
                std::lock_guard callback_lock(callback_mutex);
                if (work.batch) work.batch(work.generation, std::move(ready_batch));
            } catch (const std::exception &error) { remember_error(error.what()); }
            catch (...) { remember_error("search batch callback failed"); }
        };
        const auto add_result = [&](FileEntry entry) {
            std::vector<FileEntry> ready_batch;
            {
                std::lock_guard lock(shared.mutex);
                ++shared.progress.hits;
                ++shared.progress.scanned;
                shared.batch.push_back(std::move(entry));
                if (shared.batch.size() >= 128) ready_batch.swap(shared.batch);
            }
            publish(std::move(ready_batch));
        };
        const auto worker = [&] {
          try {
            SearchPattern::Matcher content_matcher(content_pattern.get());
            LiteralContentMatcher literal_matcher(literal_patterns);
            while (!cancelled()) {
                Candidate candidate;
                {
                    std::unique_lock lock(shared.mutex);
                    shared.ready.wait_for(lock, std::chrono::milliseconds(50), [&] {
                        return shared.enumerated || !shared.candidates.empty() || cancelled();
                    });
                    if (cancelled()) return;
                    if (shared.candidates.empty()) {
                        if (shared.enumerated) return;
                        continue;
                    }
                    candidate = std::move(shared.candidates.front());
                    shared.candidates.pop_front();
                }
                // Only the producer waits for capacity; avoid waking every
                // matcher for each file removed from a mostly empty queue.
                space_ready.notify_one();
                bool counted = false;
                try {
                    const auto known_size = candidate.metadata
                        ? std::optional<std::uintmax_t>(candidate.metadata->size) : std::nullopt;
                    const bool content_matches = candidate.directory || (content_pattern
                        ? regex_content_matches(candidate.path, work.request, content_matcher, cancelled, known_size)
                        : literal_matcher.matches(candidate.path, work.request, cancelled, known_size));
                    if (content_matches && !cancelled()) {
                        std::error_code error;
                        auto entry = candidate.metadata ? std::move(candidate.metadata)
                            : read_file_entry(candidate.path, error);
                        if (entry) {
                            add_result(std::move(*entry));
                            counted = true;
                        }
                        else if (error != std::errc::no_such_file_or_directory) remember_error(error.message());
                    }
                } catch (const std::exception &failure) { remember_error(failure.what()); }
                if (!counted) { std::lock_guard lock(shared.mutex); ++shared.progress.scanned; }
                progress();
            }
          } catch (const std::exception &failure) {
              remember_error(failure.what());
              worker_failed.store(true);
              shared.ready.notify_all();
          }
        };
        const auto hardware = std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::jthread> workers;
        const auto automatic_limit = work.request.content.empty() ? 1u : 8u;
        const auto worker_count = std::min({8u, hardware, work.request.worker_limit ? work.request.worker_limit : automatic_limit});
        for (unsigned index = 0; index < worker_count; ++index) workers.emplace_back(worker);

        // Enumeration and matching proceed separately. The queue bounds memory
        // during slow content reads, while total becomes exact as soon as all
        // candidate paths have been discovered, without a second directory walk.
        std::vector<std::filesystem::path> directories{work.request.root};
        SearchPattern::Matcher name_matcher(name_pattern.get());
#if defined(_WIN32)
        // FindFirstFileEx already returns size, timestamps and attributes.
        // Reuse ScanWorker's native enumeration instead of reopening every
        // matching path for metadata and hidden/reparse-point checks.
        std::mutex enumeration_mutex;
        std::condition_variable enumeration_ready;
        bool directory_complete = false;
        ScanWorker enumerator;
#endif
        while (!directories.empty() && !cancelled()) {
            const auto directory_path = std::move(directories.back());
            directories.pop_back();
#if defined(_WIN32)
            directory_complete = false;
            ScanOptions options;
            options.include_hidden = work.request.include_hidden;
            options.batch_size = 512;
            enumerator.scan(directory_path, options, [&](auto, std::vector<FileEntry> entries) {
                for (auto &entry : entries) {
                    if (cancelled()) return;
                    if (entry.directory && work.request.recursive && !entry.symlink)
                        directories.push_back(entry.path);
                    if ((entry.directory && !work.request.include_directories)
                        || (!entry.directory && !work.request.include_files)
                        || (entry.directory && !work.request.content.empty())) continue;
                    bool matched = false;
                    try { matched = name_pattern ? name_matcher.matches(entry.name, cancelled) : name_filter(entry.name); }
                    catch (const std::exception &failure) { remember_error(failure.what()); }
                    {
                        std::unique_lock lock(shared.mutex);
                        ++shared.progress.total;
                        if (!matched) {
                            ++shared.progress.scanned;
                            lock.unlock();
                            progress();
                            continue;
                        }
                        while (shared.candidates.size() >= 4096 && !cancelled())
                            space_ready.wait_for(lock, std::chrono::milliseconds(50));
                        if (cancelled()) return;
                        auto file = entry.path;
                        const bool directory = entry.directory;
                        shared.candidates.push_back({std::move(file), directory, std::move(entry)});
                    }
                    shared.ready.notify_one();
                    progress();
                }
            }, [&](auto, std::string error) {
                remember_error(std::move(error));
                { std::lock_guard lock(enumeration_mutex); directory_complete = true; }
                enumeration_ready.notify_one();
            });
            std::unique_lock lock(enumeration_mutex);
            while (!directory_complete && !cancelled())
                enumeration_ready.wait_for(lock, std::chrono::milliseconds(50));
            lock.unlock();
            // The enumerator can outlive a stalled OS read. Its callbacks
            // reference this worker's stack, so drain an already entered one.
            enumerator.cancel_and_wait_for_callbacks();
#else
            std::error_code error;
            std::filesystem::directory_iterator iterator(directory_path,
                std::filesystem::directory_options::skip_permission_denied, error);
            if (error) remember_error(error.message());
            const std::filesystem::directory_iterator end;
            while (!error && iterator != end && !cancelled()) {
                const auto item = *iterator;
                iterator.increment(error);
                if (error) remember_error(error.message());
                const auto item_path = item.path();
                const auto name = path::to_utf8(item_path.filename());
                if (!work.request.include_hidden && is_hidden_item(item_path, name)) continue;
                std::error_code item_error;
                const auto status = item.symlink_status(item_error);
                if (item_error) { remember_error(item_error.message()); continue; }
                const bool directory = std::filesystem::is_directory(status);
                if (directory && work.request.recursive && !std::filesystem::is_symlink(status)) directories.push_back(item_path);
                if ((directory && !work.request.include_directories) || (!directory && !work.request.include_files)
                    || (directory && !work.request.content.empty())) continue;
                bool matched = false;
                try { matched = name_pattern ? name_matcher.matches(name, cancelled) : name_filter(name); }
                catch (const std::exception &failure) { remember_error(failure.what()); }
                {
                    std::unique_lock lock(shared.mutex);
                    ++shared.progress.total;
                    if (!matched) {
                        ++shared.progress.scanned;
                        lock.unlock();
                        progress();
                        continue;
                    }
                    while (shared.candidates.size() >= 4096 && !cancelled())
                        space_ready.wait_for(lock, std::chrono::milliseconds(50));
                    if (cancelled()) break;
                    shared.candidates.push_back({item_path, directory});
                }
                shared.ready.notify_one();
                progress();
            }
#endif
        }
        {
            std::lock_guard lock(shared.mutex);
            shared.enumerated = true;
            shared.progress.total_known = !cancelled();
        }
        shared.ready.notify_all();
        progress(true);
        for (auto &search_worker : workers) search_worker.join();

        if (!obsolete(work.generation) && !stop.stop_requested()) {
            std::vector<FileEntry> tail;
            std::string last_error;
            {
                std::lock_guard lock(shared.mutex);
                tail.swap(shared.batch);
                last_error = std::move(shared.last_error);
            }
            publish(std::move(tail));
            progress(true);
            if (work.done) work.done(work.generation, std::move(last_error));
        }
    }
}

} // namespace pbfiler
