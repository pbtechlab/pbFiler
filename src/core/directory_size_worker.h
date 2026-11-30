#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace pbfiler {

struct DirectorySizeJob {
    std::size_t entry_index = 0;
    std::filesystem::path path;
};

struct DirectorySizeResult {
    int channel = 0;
    std::uint64_t generation = 0;
    std::size_t entry_index = 0;
    std::uintmax_t bytes = 0;
    bool complete = true;
};

enum class ScanSpeed { Low, Standard, Fast };

// Background lanes share a bounded set of active roots across all panes.
// Cancelling a blocked filesystem call never waits on the UI thread.
class DirectorySizeWorker {
public:
    DirectorySizeWorker();
    ~DirectorySizeWorker();
    DirectorySizeWorker(const DirectorySizeWorker &) = delete;
    DirectorySizeWorker &operator=(const DirectorySizeWorker &) = delete;

    std::uint64_t start(int channel, std::vector<DirectorySizeJob> jobs,
                        ScanSpeed speed = ScanSpeed::Standard, bool resume = false);
    void cancel(int channel);
    void set_paused(int channel, bool paused);
    std::vector<DirectorySizeResult> take_results();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace pbfiler
