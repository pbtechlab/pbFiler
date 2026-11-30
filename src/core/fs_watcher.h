#pragma once

#include "core/path.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <system_error>
#include <vector>

namespace pbfiler {

enum class FsChangeKind {
    Added,
    Removed,
    Modified,
    Renamed,
    // The native journal/buffer could not describe every change. Consumers
    // must discard incremental assumptions and rescan the watched directory.
    RescanRequired,
};

struct FsChange {
    FsChangeKind kind = FsChangeKind::Modified;
    std::filesystem::path path;
    // Set only for Renamed; path is the new name and previous_path the old.
    std::filesystem::path previous_path;
    // Optional platform error for RescanRequired. A clear error_code means an
    // overflow or ambiguous event rather than a persistent I/O failure.
    std::error_code error;
};

struct FsWatchOptions {
    bool recursive = false;
    // ReadDirectoryChangesW is capped at 64 KiB because larger buffers fail on
    // remote shares. Native implementations may clamp this further.
    std::size_t native_buffer_bytes = 64 * 1024;
    // Used by the portable macOS fallback. The future FSEvents adapter can map
    // this to its latency setting without changing the public API.
    std::chrono::milliseconds polling_interval{1000};
    // Avoid delivering an unbounded allocation after a storm. A larger native
    // result is represented by one RescanRequired event.
    std::size_t maximum_batch_changes = 4096;
    // Called on the worker once native notifications cover this directory.
    std::function<void(std::optional<path::DirectoryIdentity>)> on_ready;
};

using FsWatchGeneration = std::uint64_t;
using FsChangeCallback = std::function<void(
    FsWatchGeneration, std::vector<FsChange>)>;

// Platform implementations run all blocking work on a private worker thread.
// Callbacks run on that worker; UI consumers must marshal them to Slint's event
// loop and reject a generation that is no longer current. Implementations also
// suppress callbacks from invalidated sessions before invoking this function.
class FsWatcher {
public:
    FsWatcher();
    ~FsWatcher();

    FsWatcher(const FsWatcher &) = delete;
    FsWatcher &operator=(const FsWatcher &) = delete;

    // Replaces any current watch and returns its monotonically increasing
    // generation. An empty callback is accepted but no events are delivered.
    FsWatchGeneration watch(std::filesystem::path directory,
                            FsWatchOptions options,
                            FsChangeCallback callback);
    void cancel() noexcept;

    FsWatchGeneration generation() const noexcept;
    bool watching() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pbfiler
