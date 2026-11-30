#include "ops/grep_engine.h"

#include "core/path.h"
#include "model/file_list_model.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <fstream>
#include <deque>
#include <memory>
#include <regex>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace pbfiler {
namespace {

enum class TextEncoding { Utf8, Utf16LittleEndian, Utf16BigEndian };

struct EncodingProbe {
    TextEncoding encoding = TextEncoding::Utf8;
    std::size_t bom_bytes = 0;
    bool unsupported_binary = false;
};

unsigned char byte_at(const std::vector<char> &bytes, std::size_t index)
{
    return static_cast<unsigned char>(bytes[index]);
}

EncodingProbe probe_encoding(const std::vector<char> &bytes)
{
    if (bytes.size() >= 4
        && ((byte_at(bytes, 0) == 0xff && byte_at(bytes, 1) == 0xfe
             && byte_at(bytes, 2) == 0x00 && byte_at(bytes, 3) == 0x00)
            || (byte_at(bytes, 0) == 0x00 && byte_at(bytes, 1) == 0x00
                && byte_at(bytes, 2) == 0xfe && byte_at(bytes, 3) == 0xff))) {
        return {TextEncoding::Utf8, 0, true}; // UTF-32 is intentionally unsupported.
    }
    if (bytes.size() >= 3 && byte_at(bytes, 0) == 0xef
        && byte_at(bytes, 1) == 0xbb && byte_at(bytes, 2) == 0xbf) {
        return {TextEncoding::Utf8, 3, false};
    }
    if (bytes.size() >= 2 && byte_at(bytes, 0) == 0xff && byte_at(bytes, 1) == 0xfe) {
        return {TextEncoding::Utf16LittleEndian, 2, false};
    }
    if (bytes.size() >= 2 && byte_at(bytes, 0) == 0xfe && byte_at(bytes, 1) == 0xff) {
        return {TextEncoding::Utf16BigEndian, 2, false};
    }
    return {};
}

bool looks_binary(const char *data, std::size_t size)
{
    if (!data || size == 0) {
        return false;
    }
    std::size_t controls = 0;
    for (std::size_t index = 0; index < size; ++index) {
        const auto value = static_cast<unsigned char>(data[index]);
        if (value == 0) {
            return true;
        }
        if (value < 0x20 && value != '\t' && value != '\n'
            && value != '\r' && value != '\f' && value != '\b') {
            ++controls;
        }
    }
    return controls != 0 && controls * 100 / size > 2;
}

void append_codepoint(std::string &output, std::uint32_t codepoint)
{
    if (codepoint <= 0x7f) {
        output.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
}

class StreamDecoder {
public:
    explicit StreamDecoder(TextEncoding encoding) : encoding_(encoding) {}

    void append(const char *data, std::size_t size, std::string &output, bool final = false)
    {
        if (encoding_ == TextEncoding::Utf8) {
            if (data && size) {
                output.append(data, size);
            }
            return;
        }

        std::size_t index = 0;
        if (trailing_byte_.has_value() && data && size) {
            consume_unit(make_unit(*trailing_byte_, static_cast<unsigned char>(data[0])), output);
            trailing_byte_.reset();
            index = 1;
        }
        while (data && index + 1 < size) {
            consume_unit(make_unit(static_cast<unsigned char>(data[index]),
                                   static_cast<unsigned char>(data[index + 1])), output);
            index += 2;
        }
        if (data && index < size) {
            trailing_byte_ = static_cast<unsigned char>(data[index]);
        }
        if (final) {
            if (high_surrogate_.has_value()) {
                append_codepoint(output, 0xfffd);
                high_surrogate_.reset();
            }
            if (trailing_byte_.has_value()) {
                append_codepoint(output, 0xfffd);
                trailing_byte_.reset();
            }
        }
    }

private:
    std::uint16_t make_unit(unsigned char first, unsigned char second) const
    {
        if (encoding_ == TextEncoding::Utf16LittleEndian) {
            return static_cast<std::uint16_t>(first | (static_cast<std::uint16_t>(second) << 8));
        }
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(first) << 8) | second);
    }

    void consume_unit(std::uint16_t unit, std::string &output)
    {
        if (high_surrogate_.has_value()) {
            if (unit >= 0xdc00 && unit <= 0xdfff) {
                const auto codepoint = 0x10000u
                    + ((static_cast<std::uint32_t>(*high_surrogate_) - 0xd800u) << 10)
                    + (static_cast<std::uint32_t>(unit) - 0xdc00u);
                append_codepoint(output, codepoint);
                high_surrogate_.reset();
                return;
            }
            append_codepoint(output, 0xfffd);
            high_surrogate_.reset();
        }
        if (unit >= 0xd800 && unit <= 0xdbff) {
            high_surrogate_ = unit;
        } else if (unit >= 0xdc00 && unit <= 0xdfff) {
            append_codepoint(output, 0xfffd);
        } else {
            append_codepoint(output, unit);
        }
    }

    TextEncoding encoding_;
    std::optional<unsigned char> trailing_byte_;
    std::optional<std::uint16_t> high_surrogate_;
};

char fold_ascii(char value)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
}

struct LineMatcher {
    GrepPatternMode mode = GrepPatternMode::Literal;
    std::string literal;
    bool case_sensitive = true;
    std::optional<std::regex> expression;

    std::vector<std::pair<std::size_t, std::size_t>> find(std::string_view line) const
    {
        std::vector<std::pair<std::size_t, std::size_t>> matches;
        if (mode == GrepPatternMode::RegularExpression) {
            const std::string value(line);
            for (std::sregex_iterator it(value.begin(), value.end(), *expression), end;
                 it != end; ++it) {
                matches.emplace_back(static_cast<std::size_t>(it->position()),
                                     static_cast<std::size_t>(it->length()));
            }
            return matches;
        }

        std::size_t offset = 0;
        while (offset <= line.size()) {
            std::size_t found = std::string_view::npos;
            if (case_sensitive) {
                found = line.find(literal, offset);
            } else {
                const auto begin = line.begin() + static_cast<std::ptrdiff_t>(offset);
                const auto it = std::search(begin, line.end(), literal.begin(), literal.end(),
                                            [](char left, char right) {
                                                return fold_ascii(left) == fold_ascii(right);
                                            });
                if (it != line.end()) {
                    found = static_cast<std::size_t>(it - line.begin());
                }
            }
            if (found == std::string_view::npos) {
                break;
            }
            matches.emplace_back(found, literal.size());
            offset = found + std::max<std::size_t>(1, literal.size());
        }
        return matches;
    }
};

bool continuation_byte(char value)
{
    return (static_cast<unsigned char>(value) & 0xc0) == 0x80;
}

std::string make_excerpt(std::string_view line, std::size_t match,
                         std::size_t maximum)
{
    if (maximum == 0) {
        return {};
    }
    if (line.size() <= maximum) {
        return std::string(line);
    }
    if (maximum < 8) {
        return std::string(line.substr(0, maximum));
    }
    std::size_t start = match > maximum / 3 ? match - maximum / 3 : 0;
    while (start < line.size() && continuation_byte(line[start])) {
        ++start;
    }
    std::size_t end = std::min(line.size(), start + maximum);
    while (end > start && end < line.size() && continuation_byte(line[end])) {
        --end;
    }
    std::string result;
    if (start != 0) {
        result += "...";
    }
    result.append(line.substr(start, end - start));
    if (end != line.size()) {
        result += "...";
    }
    return result;
}

bool hidden_name(const std::filesystem::path &value)
{
    return path::is_hidden(value);
}

} // namespace

GrepEngine::GrepEngine()
    : thread_([this](std::stop_token stop) { run(stop); })
{
}

GrepEngine::~GrepEngine()
{
    thread_.request_stop();
    ready_.notify_all();
}

std::uint64_t GrepEngine::start(GrepRequest request,
                                BatchCallback batch,
                                DoneCallback done)
{
    const auto generation = generation_.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard lock(mutex_);
        pending_ = Work{generation, std::move(request), std::move(batch), std::move(done)};
    }
    ready_.notify_one();
    return generation;
}

void GrepEngine::cancel()
{
    generation_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        pending_.reset();
    }
    ready_.notify_all();
}

bool GrepEngine::obsolete(std::uint64_t generation) const
{
    return generation_.load(std::memory_order_relaxed) != generation;
}

void GrepEngine::run(std::stop_token stop)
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

        GrepSummary summary;
        LineMatcher matcher;
        matcher.mode = work.request.mode;
        matcher.literal = work.request.pattern;
        matcher.case_sensitive = work.request.case_sensitive;
        if (work.request.pattern.empty()) {
            summary.error = "grep.empty_pattern";
        } else if (work.request.mode == GrepPatternMode::RegularExpression) {
            try {
                auto flags = std::regex_constants::ECMAScript;
                if (!work.request.case_sensitive) {
                    flags |= std::regex_constants::icase;
                }
                matcher.expression.emplace(work.request.pattern, flags);
            } catch (const std::regex_error &) {
                summary.error = "grep.regex_invalid";
            }
        }

        auto finish = [&] {
            if (!obsolete(work.generation) && !stop.stop_requested() && work.done) {
                try {
                    work.done(work.generation, std::move(summary));
                } catch (...) {
                    // Client callbacks must not terminate the persistent worker.
                }
            }
        };
        if (!summary.error.empty()) {
            finish();
            continue;
        }

        const auto batch_size = std::max<std::size_t>(1, work.request.batch_size);
        std::atomic<bool> callback_failed{false};
        std::mutex callback_mutex, summary_mutex;
        std::vector<GrepMatch> pending_results;
        auto next_batch = std::chrono::steady_clock::time_point{};
        auto publish_batch = [&](std::vector<GrepMatch> &batch, GrepSummary &file_summary, bool force=false) -> bool {
            if (batch.empty() && !force) {
                return true;
            }
            if (obsolete(work.generation) || stop.stop_requested() || callback_failed.load()) {
                return false;
            }
            if (!work.batch) {
                batch.clear();
                return true;
            }
            try {
                std::lock_guard lock(callback_mutex);
                pending_results.insert(pending_results.end(),
                    std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                batch.clear();
                const auto now = std::chrono::steady_clock::now();
                if (!pending_results.empty() && (force || pending_results.size() >= batch_size || now >= next_batch)) {
                    work.batch(work.generation, std::move(pending_results));
                    pending_results.clear();
                    next_batch = now + std::chrono::milliseconds(100);
                }
                return true;
            } catch (...) {
                callback_failed = true;
                file_summary.error = "grep.batch_callback_failed";
                return false;
            }
        };
        auto remember_error = [&](const std::error_code &error) {
            std::lock_guard lock(summary_mutex);
            if (error && summary.error.empty()) {
                summary.error = error.message();
            }
        };

        auto &combined_summary = summary;
        auto scan_file = [&](const std::filesystem::path &file) -> bool {
            GrepSummary summary;
            std::vector<GrepMatch> batch;
            batch.reserve(batch_size);
            const auto aggregate = [&](void *) {
                publish_batch(batch, summary);
                std::lock_guard lock(summary_mutex);
                combined_summary.files_scanned += summary.files_scanned;
                combined_summary.files_matched += summary.files_matched;
                combined_summary.files_skipped_binary += summary.files_skipped_binary;
                combined_summary.files_skipped_size += summary.files_skipped_size;
                combined_summary.bytes_scanned += summary.bytes_scanned;
                combined_summary.matches += summary.matches;
                if (combined_summary.error.empty()) combined_summary.error = std::move(summary.error);
            };
            std::unique_ptr<void, decltype(aggregate)> outcome_guard(&summary, aggregate);
            const auto emit_batch = [&] { return publish_batch(batch, summary); };
            if (obsolete(work.generation) || stop.stop_requested()) {
                return false;
            }
            std::error_code size_error;
            const auto file_size = std::filesystem::file_size(file, size_error);
            if (!size_error && work.request.file_size_limit != 0
                && file_size > work.request.file_size_limit) {
                ++summary.files_skipped_size;
                return true;
            }
            std::ifstream input(file, std::ios::binary);
            if (!input) {
                if (summary.error.empty()) {
                    summary.error = "grep.open_failed";
                }
                return true;
            }
            ++summary.files_scanned;

            const auto block_size = std::max<std::size_t>(4, work.request.block_size);
            std::vector<char> probe(8192);
            input.read(probe.data(), static_cast<std::streamsize>(probe.size()));
            probe.resize(static_cast<std::size_t>(input.gcount()));
            const auto encoding = probe_encoding(probe);
            const auto content_offset = std::min(encoding.bom_bytes, probe.size());
            const char *const content = probe.empty()
                ? nullptr : probe.data() + content_offset;
            if (encoding.unsupported_binary
                || (encoding.encoding == TextEncoding::Utf8
                    && looks_binary(content, probe.size() - content_offset))) {
                ++summary.files_skipped_binary;
                return true;
            }
            input.clear();
            input.seekg(static_cast<std::streamoff>(encoding.bom_bytes), std::ios::beg);
            if (!input) {
                if (summary.error.empty()) {
                    summary.error = "grep.seek_failed";
                }
                return true;
            }

            StreamDecoder decoder(encoding.encoding);
            std::string line_buffer;
            std::uint64_t line_number = 1;
            bool matched_file = false;
            auto process_decoded = [&](std::string decoded) -> bool {
                line_buffer += decoded; // Carries an incomplete line across block boundaries.
                std::size_t consumed = 0;
                while (true) {
                    const auto newline = line_buffer.find('\n', consumed);
                    if (newline == std::string::npos) {
                        break;
                    }
                    auto line = std::string_view(line_buffer).substr(consumed, newline - consumed);
                    if (!line.empty() && line.back() == '\r') {
                        line.remove_suffix(1);
                    }
                    for (const auto &[position, length] : matcher.find(line)) {
                        (void)length;
                        matched_file = true;
                        ++summary.matches;
                        batch.push_back({file, line_number,
                                         static_cast<std::uint64_t>(position + 1),
                                         make_excerpt(line, position,
                                                      work.request.max_excerpt_bytes)});
                        if (batch.size() >= batch_size && !emit_batch()) {
                            return false;
                        }
                    }
                    consumed = newline + 1;
                    ++line_number;
                }
                if (consumed != 0) {
                    line_buffer.erase(0, consumed);
                }
                return true;
            };

            std::vector<char> bytes(block_size);
            std::string decoded;
            while (input && !obsolete(work.generation) && !stop.stop_requested()) {
                input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                const auto count = static_cast<std::size_t>(input.gcount());
                if (count == 0) {
                    break;
                }
                summary.bytes_scanned += count;
                decoded.clear();
                decoder.append(bytes.data(), count, decoded);
                if (!process_decoded(std::move(decoded))) {
                    return false;
                }
            }
            decoded.clear();
            decoder.append(nullptr, 0, decoded, true);
            if (!decoded.empty() && !process_decoded(std::move(decoded))) {
                return false;
            }
            if (!line_buffer.empty() && !obsolete(work.generation)
                && !stop.stop_requested()) {
                auto line = std::string_view(line_buffer);
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1);
                }
                for (const auto &[position, length] : matcher.find(line)) {
                    (void)length;
                    matched_file = true;
                    ++summary.matches;
                    batch.push_back({file, line_number,
                                     static_cast<std::uint64_t>(position + 1),
                                     make_excerpt(line, position,
                                                  work.request.max_excerpt_bytes)});
                    if (batch.size() >= batch_size && !emit_batch()) {
                        return false;
                    }
                }
            }
            if (matched_file) {
                ++summary.files_matched;
            }
            return !callback_failed;
        };

        std::mutex queue_mutex;
        std::condition_variable queue_ready;
        std::condition_variable space_ready;
        std::deque<std::filesystem::path> candidates;
        bool enumerated = false;
        const auto cancelled = [&] {
            return obsolete(work.generation) || stop.stop_requested() || callback_failed.load();
        };
        const auto name_filter = FileListModel::compile_name_filter(work.request.name_filter);
        std::vector<std::jthread> workers;
        const auto worker_count = std::min({8u, std::max(1u, std::thread::hardware_concurrency()),
            work.request.worker_limit ? work.request.worker_limit : 8u});
        for (unsigned index = 0; index < worker_count; ++index) workers.emplace_back([&] {
            while (!cancelled()) {
                std::filesystem::path file;
                {
                    std::unique_lock lock(queue_mutex);
                    queue_ready.wait_for(lock, std::chrono::milliseconds(50), [&] {
                        return enumerated || !candidates.empty() || cancelled();
                    });
                    if (cancelled() || (enumerated && candidates.empty())) return;
                    if (candidates.empty()) continue;
                    file = std::move(candidates.front());
                    candidates.pop_front();
                }
                space_ready.notify_one();
                try { scan_file(file); }
                catch (...) {
                    callback_failed = true;
                    std::lock_guard lock(summary_mutex);
                    if (summary.error.empty()) summary.error = "grep.worker_failed";
                    queue_ready.notify_all();
                }
            }
        });
        const auto enqueue_file = [&](const std::filesystem::path &file) {
            std::unique_lock lock(queue_mutex);
            while (candidates.size() >= 1024 && !cancelled())
                space_ready.wait_for(lock, std::chrono::milliseconds(50));
            if (cancelled()) return false;
            candidates.push_back(file);
            lock.unlock();
            queue_ready.notify_one();
            return true;
        };
        auto consider_file = [&](const std::filesystem::directory_entry &entry) -> bool {
            std::error_code error;
            if (!entry.is_regular_file(error)) {
                remember_error(error);
                return true;
            }
            const auto name = path::to_utf8(entry.path().filename());
            if (!name_filter(name)) {
                return true;
            }
            // No line exists in an empty file. Directory-entry size is cached
            // on Windows, avoiding an open/close for every empty item.
            const auto size = entry.file_size(error);
            if (!error && size == 0) {
                std::lock_guard lock(summary_mutex);
                ++summary.files_scanned;
                return true;
            }
            return enqueue_file(entry.path());
        };

        std::error_code root_error;
        const auto root_status = std::filesystem::status(work.request.root, root_error);
        if (root_error) {
            summary.error = root_error.message();
        } else if (std::filesystem::is_regular_file(root_status)) {
            const auto name = path::to_utf8(work.request.root.filename());
            if (name_filter(name)) {
                enqueue_file(work.request.root);
            }
        } else if (!std::filesystem::is_directory(root_status)) {
            summary.error = "grep.root_not_directory";
        } else if (work.request.recursive) {
            auto options = std::filesystem::directory_options::skip_permission_denied;
            std::filesystem::recursive_directory_iterator iterator(
                work.request.root, options, root_error);
            const std::filesystem::recursive_directory_iterator end;
            remember_error(root_error);
            for (; iterator != end && !obsolete(work.generation)
                 && !stop.stop_requested() && !callback_failed; iterator.increment(root_error)) {
                if (root_error) {
                    remember_error(root_error);
                    root_error.clear();
                    continue;
                }
                const auto &entry = *iterator;
                std::error_code item_error;
                const bool directory = entry.is_directory(item_error);
                remember_error(item_error);
                if (directory) {
                    if ((!work.request.include_hidden && hidden_name(entry.path()))
                        || entry.is_symlink(item_error)) {
                        iterator.disable_recursion_pending();
                    }
                    continue;
                }
                if (!work.request.include_hidden && hidden_name(entry.path())) {
                    continue;
                }
                if (!consider_file(entry)) {
                    break;
                }
            }
        } else {
            std::filesystem::directory_iterator iterator(
                work.request.root,
                std::filesystem::directory_options::skip_permission_denied,
                root_error);
            const std::filesystem::directory_iterator end;
            remember_error(root_error);
            for (; iterator != end && !obsolete(work.generation)
                 && !stop.stop_requested() && !callback_failed; iterator.increment(root_error)) {
                if (root_error) {
                    remember_error(root_error);
                    root_error.clear();
                    continue;
                }
                if (!work.request.include_hidden && hidden_name(iterator->path())) {
                    continue;
                }
                if (!consider_file(*iterator)) {
                    break;
                }
            }
        }

        {
            std::lock_guard lock(queue_mutex);
            enumerated = true;
        }
        queue_ready.notify_all();
        for (auto &worker : workers) worker.join();
        std::vector<GrepMatch> tail;
        publish_batch(tail, summary, true);
        finish();
    }
}

} // namespace pbfiler
