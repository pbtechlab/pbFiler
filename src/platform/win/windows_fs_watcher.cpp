#include "core/fs_watcher.h"
#include "core/latest_task_worker.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

namespace pbfiler {
namespace {

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE value) : value_(value) {}
    ~UniqueHandle()
    {
        if (value_ && value_ != INVALID_HANDLE_VALUE) {
            CloseHandle(value_);
        }
    }

    UniqueHandle(const UniqueHandle &) = delete;
    UniqueHandle &operator=(const UniqueHandle &) = delete;
    UniqueHandle(UniqueHandle &&other) noexcept
        : value_(std::exchange(other.value_, INVALID_HANDLE_VALUE)) {}
    UniqueHandle &operator=(UniqueHandle &&other) noexcept
    {
        if (this != &other) {
            if (value_ && value_ != INVALID_HANDLE_VALUE) {
                CloseHandle(value_);
            }
            value_ = std::exchange(other.value_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }

    HANDLE get() const noexcept { return value_; }
    explicit operator bool() const noexcept
    {
        return value_ && value_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE value_ = INVALID_HANDLE_VALUE;
};

std::error_code windows_error(DWORD value)
{
    return {static_cast<int>(value), std::system_category()};
}

struct WinWatchSession {
    FsWatchGeneration generation = 0;
    std::filesystem::path directory;
    FsWatchOptions options;
    FsChangeCallback callback;
    UniqueHandle stop_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<bool> active{true};
    std::mutex handle_mutex;
    HANDLE directory_handle = INVALID_HANDLE_VALUE;

    void set_handle(HANDLE value)
    {
        std::lock_guard lock(handle_mutex);
        directory_handle = value;
    }

    void clear_handle(HANDLE value)
    {
        std::lock_guard lock(handle_mutex);
        if (directory_handle == value) {
            directory_handle = INVALID_HANDLE_VALUE;
        }
    }

    void cancel_io() noexcept
    {
        std::lock_guard lock(handle_mutex);
        if (directory_handle && directory_handle != INVALID_HANDLE_VALUE) {
            CancelIoEx(directory_handle, nullptr);
        }
    }
};

class RegisteredDirectoryHandle {
public:
    RegisteredDirectoryHandle(std::shared_ptr<WinWatchSession> session,
                              HANDLE handle)
        : session_(std::move(session)), handle_(handle)
    {
        session_->set_handle(handle_);
    }

    ~RegisteredDirectoryHandle()
    {
        session_->clear_handle(handle_);
    }

    RegisteredDirectoryHandle(const RegisteredDirectoryHandle &) = delete;
    RegisteredDirectoryHandle &operator=(const RegisteredDirectoryHandle &) = delete;

private:
    std::shared_ptr<WinWatchSession> session_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

FsChange rescan_change(const std::filesystem::path &directory,
                       std::error_code error = {})
{
    return {FsChangeKind::RescanRequired, directory, {}, error};
}

} // namespace

struct FsWatcher::Impl {
    mutable std::mutex api_mutex;
    std::atomic<FsWatchGeneration> next_generation{0};
    std::atomic<FsWatchGeneration> active_generation{0};
    std::shared_ptr<WinWatchSession> session;
    LatestTaskWorker worker{2};

    static void dispatch(const std::shared_ptr<WinWatchSession> &target,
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
            // A client callback is an isolation boundary. The watcher remains
            // usable and no exception reaches the worker thread entry point.
        }
    }

    void stop_locked() noexcept
    {
        if (session) {
            session->active.store(false, std::memory_order_release);
        }
        worker.cancel();
        session.reset();
    }

    static bool append_record(const std::shared_ptr<WinWatchSession> &target,
                              const FILE_NOTIFY_INFORMATION &record,
                              std::optional<std::filesystem::path> &rename_old,
                              std::vector<FsChange> &changes)
    {
        const auto characters = static_cast<std::size_t>(record.FileNameLength)
            / sizeof(wchar_t);
        const std::filesystem::path path = target->directory
            / std::wstring(record.FileName, characters);

        const auto unresolved_rename = [&] {
            if (rename_old) {
                changes.push_back(rescan_change(target->directory));
                rename_old.reset();
            }
        };
        switch (record.Action) {
        case FILE_ACTION_ADDED:
            unresolved_rename();
            changes.push_back({FsChangeKind::Added, path, {}, {}});
            break;
        case FILE_ACTION_REMOVED:
            unresolved_rename();
            changes.push_back({FsChangeKind::Removed, path, {}, {}});
            break;
        case FILE_ACTION_MODIFIED:
            unresolved_rename();
            changes.push_back({FsChangeKind::Modified, path, {}, {}});
            break;
        case FILE_ACTION_RENAMED_OLD_NAME:
            unresolved_rename();
            rename_old = path;
            break;
        case FILE_ACTION_RENAMED_NEW_NAME:
            if (!rename_old) {
                changes.push_back(rescan_change(target->directory));
            } else {
                changes.push_back(
                    {FsChangeKind::Renamed, path, *rename_old, {}});
                rename_old.reset();
            }
            break;
        default:
            changes.push_back(rescan_change(target->directory));
            rename_old.reset();
            break;
        }
        return changes.size() <= target->options.maximum_batch_changes;
    }

    static std::vector<FsChange> parse_buffer(
        const std::shared_ptr<WinWatchSession> &target,
        const std::vector<std::byte> &buffer, DWORD bytes,
        std::optional<std::filesystem::path> &rename_old)
    {
        std::vector<FsChange> changes;
        std::size_t offset = 0;
        const auto available = static_cast<std::size_t>(bytes);
        constexpr auto header_size = offsetof(FILE_NOTIFY_INFORMATION, FileName);
        while (offset + header_size <= available) {
            const auto *record = reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(
                buffer.data() + offset);
            const auto record_size = header_size
                + static_cast<std::size_t>(record->FileNameLength);
            if (record->FileNameLength % sizeof(wchar_t) != 0
                || offset + record_size > available) {
                return {rescan_change(target->directory)};
            }
            if (!append_record(target, *record, rename_old, changes)) {
                rename_old.reset();
                return {rescan_change(target->directory)};
            }
            if (!record->NextEntryOffset) {
                return changes;
            }
            if (record->NextEntryOffset < record_size
                || offset + record->NextEntryOffset > available) {
                rename_old.reset();
                return {rescan_change(target->directory)};
            }
            offset += record->NextEntryOffset;
        }
        rename_old.reset();
        return {rescan_change(target->directory)};
    }

    static void run(
                    const std::shared_ptr<WinWatchSession> &target,
                    std::stop_token stop) noexcept
    {
        try {
            if (stop.stop_requested() || !target->active.load()) return;
            if (!target->stop_event) {
                dispatch(target, {rescan_change(target->directory,
                    windows_error(GetLastError()))});
                target->active.store(false);
                return;
            }
            UniqueHandle directory(CreateFileW(path::for_io(target->directory).c_str(),
                FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
            if (!directory) {
                dispatch(target, {rescan_change(target->directory,
                    windows_error(GetLastError()))});
                target->active.store(false, std::memory_order_release);
                return;
            }
            RegisteredDirectoryHandle registered(target, directory.get());
            std::stop_callback cancel_on_stop(stop,
                [target] { SetEvent(target->stop_event.get()); });
            if (stop.stop_requested()) {
                target->active.store(false, std::memory_order_release);
                return;
            }

            UniqueHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event) {
                dispatch(target, {rescan_change(target->directory,
                    windows_error(GetLastError()))});
                target->active.store(false, std::memory_order_release);
                return;
            }
            std::vector<std::byte> buffer(target->options.native_buffer_bytes);
            std::optional<std::filesystem::path> rename_old;
            constexpr DWORD filters = FILE_NOTIFY_CHANGE_FILE_NAME
                | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES
                | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE
                | FILE_NOTIFY_CHANGE_CREATION;

            auto on_ready = std::move(target->options.on_ready);
            while (!stop.stop_requested()
                   && target->active.load(std::memory_order_acquire)) {
                ResetEvent(event.get());
                OVERLAPPED operation{};
                operation.hEvent = event.get();
                const BOOL started = ReadDirectoryChangesW(directory.get(),
                    buffer.data(), static_cast<DWORD>(buffer.size()),
                    target->options.recursive, filters, nullptr, &operation, nullptr);
                if (!started) {
                    const auto error = GetLastError();
                    if (error != ERROR_OPERATION_ABORTED || !stop.stop_requested()) {
                        dispatch(target, {rescan_change(target->directory,
                            error == ERROR_NOTIFY_ENUM_DIR || error == ERROR_MORE_DATA
                                ? std::error_code{} : windows_error(error))});
                    }
                    break;
                }
                if (on_ready) {
                    on_ready(path::directory_handle_identity(directory.get()));
                    on_ready = {};
                }
                const HANDLE events[] = {event.get(), target->stop_event.get()};
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0) {
                    // Cancellation and closing a slow network handle stay on
                    // the worker, including completion of the OVERLAPPED I/O.
                    target->cancel_io();
                    DWORD ignored = 0;
                    GetOverlappedResult(directory.get(), &operation, &ignored, TRUE);
                    break;
                }
                DWORD bytes = 0;
                if (!GetOverlappedResult(directory.get(), &operation, &bytes, FALSE)) {
                    const auto error = GetLastError();
                    if (error == ERROR_OPERATION_ABORTED && stop.stop_requested()) {
                        break;
                    }
                    rename_old.reset();
                    dispatch(target, {rescan_change(target->directory,
                        error == ERROR_NOTIFY_ENUM_DIR || error == ERROR_MORE_DATA
                            ? std::error_code{} : windows_error(error))});
                    if (error != ERROR_NOTIFY_ENUM_DIR && error != ERROR_MORE_DATA) {
                        break;
                    }
                    continue;
                }
                if (!bytes) {
                    rename_old.reset();
                    dispatch(target,
                        {rescan_change(target->directory)});
                    continue;
                }
                dispatch(target,
                    parse_buffer(target, buffer, bytes, rename_old));
            }
        } catch (...) {
            dispatch(target, {rescan_change(target->directory)});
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

    options.native_buffer_bytes = std::clamp<std::size_t>(
        options.native_buffer_bytes, 4 * 1024, 64 * 1024);
    options.maximum_batch_changes = std::max<std::size_t>(
        options.maximum_batch_changes, 1);
    auto target = std::make_shared<WinWatchSession>();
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
