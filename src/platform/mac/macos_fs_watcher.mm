#include "core/fs_watcher.h"
#include "core/latest_task_worker.h"

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace pbfiler {
namespace {

struct MacWatchSession {
    FsWatchGeneration generation = 0;
    std::filesystem::path directory;
    std::filesystem::path resolved_directory;
    FsWatchOptions options;
    FsChangeCallback callback;
    std::atomic<bool> active{true};
    std::function<void(std::vector<FsChange>)> deliver;
    std::mutex wait_mutex;
    std::condition_variable_any wake;

    void stop() noexcept
    {
        active.store(false, std::memory_order_release);
        wake.notify_all();
    }
};

std::filesystem::path filesystem_path(CFStringRef value)
{
    if (!value) return {};
    const auto maximum = CFStringGetMaximumSizeOfFileSystemRepresentation(value);
    if (maximum <= 0) return {};
    std::vector<char> buffer(static_cast<std::size_t>(maximum), '\0');
    if (!CFStringGetFileSystemRepresentation(value, buffer.data(), maximum)) {
        return {};
    }
    return std::filesystem::path(buffer.data()).lexically_normal();
}

bool belongs_to_non_recursive_watch(const std::filesystem::path &root,
                                    const std::filesystem::path &event)
{
    if (event == root) return true;
    const auto relative = event.lexically_relative(root);
    if (relative.empty() || relative == ".") return false;
    auto iterator = relative.begin();
    if (iterator == relative.end() || *iterator == "..") return false;
    return ++iterator == relative.end();
}

FsChange rescan_change(const std::filesystem::path &directory,
                       std::error_code error = {})
{
    return {FsChangeKind::RescanRequired, directory, {}, error};
}

bool requires_rescan(FSEventStreamEventFlags flags) noexcept
{
    constexpr auto loss = kFSEventStreamEventFlagMustScanSubDirs
        | kFSEventStreamEventFlagUserDropped
        | kFSEventStreamEventFlagKernelDropped
        | kFSEventStreamEventFlagEventIdsWrapped
        | kFSEventStreamEventFlagRootChanged
        | kFSEventStreamEventFlagMount
        | kFSEventStreamEventFlagUnmount;
    return (flags & loss) != 0;
}

void fsevents_callback(ConstFSEventStreamRef, void *info,
                       std::size_t event_count, void *event_paths,
                       const FSEventStreamEventFlags event_flags[],
                       const FSEventStreamEventId[])
{
    auto *target = static_cast<MacWatchSession *>(info);
    if (!target || !target->active.load(std::memory_order_acquire)
        || !target->deliver) {
        return;
    }

    auto paths = static_cast<CFArrayRef>(event_paths);
    std::vector<FsChange> changes;
    changes.reserve(std::min<std::size_t>(
        event_count, target->options.maximum_batch_changes));
    bool rescan = false;
    for (std::size_t index = 0; index < event_count; ++index) {
        const auto flags = event_flags[index];
        if ((flags & kFSEventStreamEventFlagHistoryDone) != 0) continue;
        if (requires_rescan(flags)) {
            rescan = true;
            break;
        }
        auto path = filesystem_path(static_cast<CFStringRef>(
            CFArrayGetValueAtIndex(paths, static_cast<CFIndex>(index))));
        if (path.empty()) {
            rescan = true;
            break;
        }
        // FSEvents reports physical paths. Clients index entries by the path
        // they opened, including aliases such as /tmp -> /private/tmp.
        const auto relative = path.lexically_relative(target->resolved_directory);
        if (relative.empty() || *relative.begin() == "..") continue;
        path = relative == "." ? target->directory : target->directory / relative;
        if (!target->options.recursive
            && !belongs_to_non_recursive_watch(target->directory, path)) {
            continue;
        }

        const bool created =
            (flags & kFSEventStreamEventFlagItemCreated) != 0;
        const bool removed =
            (flags & kFSEventStreamEventFlagItemRemoved) != 0;
        const bool renamed =
            (flags & kFSEventStreamEventFlagItemRenamed) != 0;
        if (renamed || (created && removed)) {
            // FSEvents supplies no reliable old/new pairing. A rescan is the
            // only way to preserve FsChange's rename contract.
            rescan = true;
            break;
        }
        if (created) {
            changes.push_back({FsChangeKind::Added, std::move(path), {}, {}});
        } else if (removed) {
            changes.push_back({FsChangeKind::Removed, std::move(path), {}, {}});
        } else {
            constexpr auto metadata_or_content =
                kFSEventStreamEventFlagItemModified
                | kFSEventStreamEventFlagItemInodeMetaMod
                | kFSEventStreamEventFlagItemFinderInfoMod
                | kFSEventStreamEventFlagItemChangeOwner
                | kFSEventStreamEventFlagItemXattrMod;
            if ((flags & metadata_or_content) != 0) {
                changes.push_back(
                    {FsChangeKind::Modified, std::move(path), {}, {}});
            } else {
                rescan = true;
                break;
            }
        }
        if (changes.size() > target->options.maximum_batch_changes) {
            rescan = true;
            break;
        }
    }
    if (rescan) {
        changes.clear();
        changes.push_back(rescan_change(target->directory));
    }
    if (!changes.empty() && target->active.load(std::memory_order_acquire)) {
        try {
            target->deliver(std::move(changes));
        } catch (...) {
            // The C callback boundary cannot propagate exceptions to FSEvents.
        }
    }
}

} // namespace

struct FsWatcher::Impl {
    mutable std::mutex api_mutex;
    std::atomic<FsWatchGeneration> next_generation{0};
    std::atomic<FsWatchGeneration> active_generation{0};
    std::shared_ptr<MacWatchSession> session;
    LatestTaskWorker worker{2};

    static void dispatch(const std::shared_ptr<MacWatchSession> &target,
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
            // Client exceptions cannot terminate the native watch thread.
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
                    const std::shared_ptr<MacWatchSession> &target,
                    std::stop_token stop) noexcept
    {
        @autoreleasepool {
            if (stop.stop_requested() || !target->active.load()) return;
            std::error_code directory_error;
            target->resolved_directory = std::filesystem::weakly_canonical(target->directory, directory_error);
            if (directory_error) target->resolved_directory = target->directory;
            directory_error.clear();
            if (!std::filesystem::is_directory(
                    target->directory, directory_error)) {
                dispatch(target, {rescan_change(target->directory,
                    directory_error ? directory_error
                        : std::make_error_code(std::errc::not_a_directory))});
                target->active.store(false, std::memory_order_release);
                return;
            }

            const auto native = target->resolved_directory.native();
            CFStringRef directory = CFStringCreateWithFileSystemRepresentation(
                kCFAllocatorDefault, native.c_str());
            if (!directory) {
                dispatch(target, {rescan_change(target->directory,
                    std::make_error_code(std::errc::invalid_argument))});
                target->active.store(false, std::memory_order_release);
                return;
            }
            const void *path_values[] = {directory};
            CFArrayRef paths = CFArrayCreate(kCFAllocatorDefault, path_values, 1,
                                             &kCFTypeArrayCallBacks);
            CFRelease(directory);
            if (!paths) {
                dispatch(target, {rescan_change(target->directory,
                    std::make_error_code(std::errc::not_enough_memory))});
                target->active.store(false, std::memory_order_release);
                return;
            }

            FSEventStreamContext context{};
            context.info = target.get();
            constexpr auto create_flags =
                kFSEventStreamCreateFlagUseCFTypes
                | kFSEventStreamCreateFlagNoDefer
                | kFSEventStreamCreateFlagWatchRoot
                | kFSEventStreamCreateFlagFileEvents;
            const auto latency = std::chrono::duration<double>(
                target->options.polling_interval).count();
            const auto identity = target->options.on_ready
                ? path::directory_identity(target->resolved_directory) : std::nullopt;
            FSEventStreamRef stream = FSEventStreamCreate(kCFAllocatorDefault,
                &fsevents_callback, &context, paths,
                kFSEventStreamEventIdSinceNow, latency, create_flags);
            CFRelease(paths);
            if (!stream) {
                dispatch(target, {rescan_change(target->directory,
                    std::make_error_code(std::errc::io_error))});
                target->active.store(false, std::memory_order_release);
                return;
            }

            dispatch_queue_t queue = dispatch_queue_create(
                "com.pbtechlab.pbFiler.fs-watcher", DISPATCH_QUEUE_SERIAL);
            FSEventStreamSetDispatchQueue(stream, queue);
            if (!FSEventStreamStart(stream)) {
                dispatch(target, {rescan_change(target->directory,
                    std::make_error_code(std::errc::io_error))});
                FSEventStreamInvalidate(stream);
                FSEventStreamRelease(stream);
                target->active.store(false, std::memory_order_release);
                return;
            }

            if (target->options.on_ready) target->options.on_ready(identity);
            std::unique_lock wait_lock(target->wait_mutex);
            target->wake.wait(wait_lock, stop, [&] {
                return !target->active.load(std::memory_order_acquire);
            });
            wait_lock.unlock();
            FSEventStreamStop(stream);
            FSEventStreamInvalidate(stream);
            FSEventStreamRelease(stream);
            target->active.store(false, std::memory_order_release);
        }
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
        std::chrono::milliseconds{50}, std::chrono::milliseconds{60'000});
    options.maximum_batch_changes = std::max<std::size_t>(
        options.maximum_batch_changes, 1);
    auto normalized_directory = directory.lexically_normal();

    auto target = std::make_shared<MacWatchSession>();
    target->generation = generation;
    target->directory = std::move(normalized_directory).lexically_normal();
    target->options = options;
    target->callback = std::move(callback);
    std::weak_ptr<MacWatchSession> weak_target = target;
    target->deliver = [weak_target](
                          std::vector<FsChange> changes) mutable {
        if (auto value = weak_target.lock()) {
            Impl::dispatch(value, std::move(changes));
        }
    };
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
