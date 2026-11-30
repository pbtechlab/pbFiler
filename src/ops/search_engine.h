#pragma once

#include "core/file_entry.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <thread>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pbfiler {

struct SearchRequest {
    std::filesystem::path root;
    std::string name_filter;
    std::string content;
    bool recursive = true;
    bool include_hidden = false;
    bool include_files = true;
    bool include_directories = true;
    bool name_regular_expression = false;
    bool content_regular_expression = false;
    // Zero selects a bounded pool based on available CPU cores.
    unsigned worker_limit = 0;
    std::uintmax_t content_size_limit = 64 * 1024 * 1024;
};

struct SearchProgress {
    std::uint64_t total = 0;
    std::uint64_t scanned = 0;
    std::uint64_t hits = 0;
    bool total_known = false;
};

class SearchEngine {
public:
    using BatchCallback = std::function<void(std::uint64_t, std::vector<FileEntry>)>;
    using DoneCallback = std::function<void(std::uint64_t, std::string)>;
    using ProgressCallback = std::function<void(std::uint64_t, SearchProgress)>;

    SearchEngine();
    ~SearchEngine();
    std::uint64_t start(SearchRequest request, BatchCallback batch, DoneCallback done,
                        ProgressCallback progress = {});
    void cancel();
    static std::string validate(const SearchRequest &request);

private:
    struct Work {
        std::uint64_t generation;
        SearchRequest request;
        BatchCallback batch;
        DoneCallback done;
        ProgressCallback progress;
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
