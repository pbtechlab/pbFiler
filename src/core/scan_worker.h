#pragma once

#include "core/file_entry.h"
#include "core/latest_task_worker.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <thread>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace pbfiler {

struct ScanOptions {
    bool include_hidden = true;
    bool follow_directory_symlinks = false;
    std::size_t batch_size = 256;
};

// Used by directory notifications to read just the affected item off the UI thread.
std::optional<FileEntry> read_file_entry(const std::filesystem::path &file,
                                        std::error_code &error);

class ScanWorker {
public:
    using BatchCallback = std::function<void(std::uint64_t, std::vector<FileEntry>)>;
    using DoneCallback = std::function<void(std::uint64_t, std::string)>;
    using StatusCallback = std::function<void(std::uint64_t, std::string, std::error_code)>;

    ScanWorker();
    ~ScanWorker();
    ScanWorker(const ScanWorker &) = delete;
    ScanWorker &operator=(const ScanWorker &) = delete;

    std::uint64_t scan(std::filesystem::path directory, ScanOptions options,
                       BatchCallback on_batch, DoneCallback on_done);
    std::uint64_t scan_with_status(std::filesystem::path directory, ScanOptions options,
                                   BatchCallback on_batch, StatusCallback on_done);
    void cancel();
    // Worker-side consumers with stack-bound callbacks can drain an entered
    // callback without waiting for a native directory read that has not returned.
    void cancel_and_wait_for_callbacks();

private:
    struct Request {
        std::uint64_t generation = 0;
        std::filesystem::path directory;
        ScanOptions options;
        BatchCallback on_batch;
        StatusCallback on_done;
    };

    static void run(Request request,
        const std::shared_ptr<std::atomic<std::uint64_t>> &generation,
        std::stop_token stop);

    std::shared_ptr<std::atomic<std::uint64_t>> generation_ =
        std::make_shared<std::atomic<std::uint64_t>>(0);
    std::shared_ptr<std::mutex> callback_mutex_ = std::make_shared<std::mutex>();
    // A blocked native enumeration leaves a lane available for a new location.
    LatestTaskWorker worker_{2};
};

} // namespace pbfiler
