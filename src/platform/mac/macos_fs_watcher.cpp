#include "core/fs_watcher.h"
#include "core/latest_task_worker.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace pbfiler {
namespace {

// This intentionally contains no Apple API. It is the low-frequency fallback
// behind FsWatcher and can be replaced by an FSEvents session without changing
// callers, generations, cancellation, or the callback contract.
struct PollStamp {
    bool directory = false;
    std::uintmax_t size = 0;
    std::filesystem::file_time_type modified{};
    std::filesystem::perms permissions = std::filesystem::perms::unknown;

    friend bool operator==(const PollStamp &, const PollStamp &) = default;
};

using PollSnapshot = std::map<std::filesystem::path, PollStamp>;

struct SnapshotResult {
    PollSnapshot entries;
    std::error_code error;
    bool cancelled = false;
};

PollStamp read_stamp(const std::filesystem::directory_entry &entry,
                     std::error_code &error)
{
    PollStamp stamp;
    const auto status = entry.symlink_status(error);
    if (error) {
        return stamp;
    }
    stamp.directory = entry.is_directory(error);
    if (error) {
        return stamp;
    }
    stamp.permissions = status.permissions();
    stamp.modified = entry.last_write_time(error);
    if (error) {
        return stamp;
    }
    if (!stamp.directory && entry.is_regular_file(error)) {
        if (error) {
            return stamp;
        }
        stamp.size = entry.file_size(error);
    }
    return stamp;
}

SnapshotResult snapshot_directory(const std::filesystem::path &directory,
                                  bool recursive, std::stop_token stop)
{
    SnapshotResult result;
    if (stop.stop_requested()) {
        result.cancelled = true;
        return result;
    }
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error)) {
        result.error = error ? error
            : std::make_error_code(std::errc::not_a_directory);
        return result;
    }
    const auto options = std::filesystem::directory_options::skip_permission_denied;
    if (recursive) {
        std::filesystem::recursive_directory_iterator iterator(
            directory, options, error);
        const std::filesystem::recursive_directory_iterator end;
        if (error) {
            result.error = error;
            return result;
        }
        while (iterator != end) {
            if (stop.stop_requested()) {
                result.cancelled = true;
                return result;
            }
            const auto entry = *iterator;
            iterator.increment(error);
            if (error) {
                result.error = error;
                return result;
            }
            std::error_code stamp_error;
            auto stamp = read_stamp(entry, stamp_error);
            if (!stamp_error) {
                result.entries.emplace(entry.path().lexically_normal(), stamp);
            } else if (stamp_error != std::errc::no_such_file_or_directory) {
                result.error = stamp_error;
                return result;
            }
        }
    } else {
        std::filesystem::directory_iterator iterator(directory, options, error);
        const std::filesystem::directory_iterator end;
        if (error) {
            result.error = error;
            return result;
        }
        while (iterator != end) {
            if (stop.stop_requested()) {
                result.cancelled = true;
                return result;
            }
            const auto entry = *iterator;
            iterator.increment(error);
            if (error) {
                result.error = error;
                return result;
            }
            std::error_code stamp_error;
            auto stamp = read_stamp(entry, stamp_error);
            if (!stamp_error) {
                result.entries.emplace(entry.path().lexically_normal(), stamp);
            } else if (stamp_error != std::errc::no_such_file_or_directory) {
                result.error = stamp_error;
                return result;
            }
        }
    }
    return result;
}

std::vector<FsChange> compare_snapshots(const std::filesystem::path &directory,
                                        const PollSnapshot &before,
                                        const PollSnapshot &after,
                                        std::size_t maximum)
{
    std::vector<FsChange> changes;
    auto old_entry = before.begin();
    auto new_entry = after.begin();
    while (old_entry != before.end() || new_entry != after.end()) {
        if (new_entry == after.end()
            || (old_entry != before.end() && old_entry->first < new_entry->first)) {
            changes.push_back({FsChangeKind::Removed, old_entry->first, {}, {}});
            ++old_entry;
        } else if (old_entry == before.end() || new_entry->first < old_entry->first) {
            changes.push_back({FsChangeKind::Added, new_entry->first, {}, {}});
            ++new_entry;
        } else {
            if (!(old_entry->second == new_entry->second)) {
                changes.push_back(
                    {FsChangeKind::Modified, new_entry->first, {}, {}});
            }
            ++old_entry;
            ++new_entry;
        }
        if (changes.size() > maximum) {
            return {{FsChangeKind::RescanRequired, directory, {}, {}}};
        }
    }
    return changes;
}

struct PollWatchSession {
    FsWatchGeneration generation = 0;
    std::filesystem::path directory;
    FsWatchOptions options;
    FsChangeCallback callback;
    std::atomic<bool> active{true};
    std::mutex wait_mutex;
    std::condition_variable_any wake;

    void stop() noexcept
    {
        active.store(false, std::memory_order_release);
        wake.notify_all();
    }
};

} // namespace

struct FsWatcher::Impl {
    mutable std::mutex api_mutex;
    std::atomic<FsWatchGeneration> next_generation{0};
    std::atomic<FsWatchGeneration> active_generation{0};
    std::shared_ptr<PollWatchSession> session;
    LatestTaskWorker worker{2};

    static void dispatch(const std::shared_ptr<PollWatchSession> &target,
                  std::vector<FsChange> changes) noexcept
    {
        if (changes.empty() || !target->active.load(std::memory_order_acquire)) {
            return;
        }
        try {
            if (target->callback) {
                target->callback(target->generation, std::move(changes));
            }
        } catch (...) {
            // Never let a UI/client exception terminate the polling worker.
        }
    }

    void stop_locked() noexcept
    {
        if (session) {
            session->stop();
        }
        worker.cancel();
        session.reset();
    }

    static void run(
                    const std::shared_ptr<PollWatchSession> &target,
                    std::stop_token stop) noexcept
    {
        try {
            if (stop.stop_requested() || !target->active.load()) return;
            auto previous = snapshot_directory(
                target->directory, target->options.recursive, stop);
            if (previous.cancelled) {
                target->active.store(false, std::memory_order_release);
                return;
            }
            bool baseline_valid = !previous.error;
            if (previous.error) {
                dispatch(target, {{FsChangeKind::RescanRequired,
                    target->directory, {}, previous.error}});
            }

            std::unique_lock wait_lock(target->wait_mutex);
            while (!stop.stop_requested()
                   && target->active.load(std::memory_order_acquire)) {
                const bool stopped = target->wake.wait_for(wait_lock, stop,
                    target->options.polling_interval, [&] {
                        return !target->active.load(std::memory_order_acquire);
                    });
                if (stopped || stop.stop_requested()) {
                    break;
                }
                wait_lock.unlock();
                auto current = snapshot_directory(
                    target->directory, target->options.recursive, stop);
                if (current.cancelled) {
                    break;
                }
                if (current.error) {
                    dispatch(target, {{FsChangeKind::RescanRequired,
                        target->directory, {}, current.error}});
                    baseline_valid = false;
                } else if (!baseline_valid) {
                    // The directory recovered, but changes during the outage
                    // cannot be reconstructed reliably.
                    dispatch(target, {{FsChangeKind::RescanRequired,
                        target->directory, {}, {}}});
                    previous = std::move(current);
                    baseline_valid = true;
                } else {
                    dispatch(target, compare_snapshots(target->directory,
                        previous.entries, current.entries,
                        target->options.maximum_batch_changes));
                    previous = std::move(current);
                }
                wait_lock.lock();
            }
        } catch (...) {
            dispatch(target, {{FsChangeKind::RescanRequired,
                target->directory, {}, {}}});
        }
        target->active.store(false, std::memory_order_release);
    }
};

FsWatcher::FsWatcher() : impl_(std::make_unique<Impl>()) {}

FsWatcher::~FsWatcher()
{
    cancel();
}

FsWatchGeneration FsWatcher::watch(std::filesystem::path directory,
                                   FsWatchOptions options,
                                   FsChangeCallback callback)
{
    std::lock_guard lock(impl_->api_mutex);
    const auto generation = impl_->next_generation.fetch_add(
        1, std::memory_order_relaxed) + 1;
    impl_->active_generation.store(generation, std::memory_order_release);
    impl_->stop_locked();

    options.polling_interval = std::clamp(options.polling_interval,
        std::chrono::milliseconds{250}, std::chrono::milliseconds{60'000});
    options.maximum_batch_changes = std::max<std::size_t>(
        options.maximum_batch_changes, 1);
    auto target = std::make_shared<PollWatchSession>();
    target->generation = generation;
    target->directory = std::move(directory).lexically_normal();
    target->options = options;
    target->callback = std::move(callback);
    impl_->session = target;
    impl_->worker.submit(
        [target](std::stop_token stop) {
            Impl::run(target, stop);
        });
    return generation;
}

void FsWatcher::cancel() noexcept
{
    try {
        std::lock_guard lock(impl_->api_mutex);
        const auto generation = impl_->next_generation.fetch_add(
            1, std::memory_order_relaxed) + 1;
        impl_->active_generation.store(generation, std::memory_order_release);
        impl_->stop_locked();
    } catch (...) {
    }
}

FsWatchGeneration FsWatcher::generation() const noexcept
{
    return impl_->active_generation.load(std::memory_order_acquire);
}

bool FsWatcher::watching() const noexcept
{
    try {
        std::lock_guard lock(impl_->api_mutex);
        return impl_->session
            && impl_->session->active.load(std::memory_order_acquire);
    } catch (...) {
        return false;
    }
}

} // namespace pbfiler
