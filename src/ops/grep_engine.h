#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pbfiler {

enum class GrepPatternMode {
    Literal,
    RegularExpression
};

struct GrepRequest {
    std::filesystem::path root;
    std::string pattern;
    std::string name_filter = "*";
    GrepPatternMode mode = GrepPatternMode::Literal;
    bool case_sensitive = true;
    bool recursive = true;
    bool include_hidden = false;
    std::uintmax_t file_size_limit = 0; // Zero means unlimited.
    std::size_t block_size = 64 * 1024;
    std::size_t batch_size = 128;
    std::size_t max_excerpt_bytes = 512;
    unsigned worker_limit = 0; // Zero selects at most eight available cores.
};

struct GrepMatch {
    std::filesystem::path path;
    std::uint64_t line = 0;        // One-based.
    std::uint64_t byte_column = 0; // One-based offset in the decoded UTF-8 line.
    std::string excerpt;
};

struct GrepSummary {
    std::uint64_t files_scanned = 0;
    std::uint64_t files_matched = 0;
    std::uint64_t files_skipped_binary = 0;
    std::uint64_t files_skipped_size = 0;
    std::uint64_t bytes_scanned = 0;
    std::uint64_t matches = 0;
    std::string error;
};

class GrepEngine {
public:
    using BatchCallback = std::function<void(std::uint64_t, std::vector<GrepMatch>)>;
    using DoneCallback = std::function<void(std::uint64_t, GrepSummary)>;

    GrepEngine();
    ~GrepEngine();
    GrepEngine(const GrepEngine &) = delete;
    GrepEngine &operator=(const GrepEngine &) = delete;

    std::uint64_t start(GrepRequest request, BatchCallback batch, DoneCallback done);
    void cancel();

private:
    struct Work {
        std::uint64_t generation = 0;
        GrepRequest request;
        BatchCallback batch;
        DoneCallback done;
    };

    void run(std::stop_token stop);
    bool obsolete(std::uint64_t generation) const;

    mutable std::mutex mutex_;
    std::condition_variable_any ready_;
    std::optional<Work> pending_;
    std::atomic<std::uint64_t> generation_{0};
    std::jthread thread_;
};

} // namespace pbfiler
