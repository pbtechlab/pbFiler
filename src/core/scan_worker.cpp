#include "core/scan_worker.h"

#include "core/path.h"
#include "platform/platform_actions.h"

#include <algorithm>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "platform/win/shell_namespace.h"
#endif

namespace pbfiler {
namespace {
#if defined(_WIN32)
FileEntry from_find_data(const std::filesystem::path &file, const WIN32_FIND_DATAW &data)
{
    FileEntry entry;
    entry.path = file;
    entry.name = path::to_utf8(file.filename());
    entry.extension = path::to_utf8(file.extension());
    entry.hidden = (!entry.name.empty() && entry.name.front() == '.')
        || (data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM));
    entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    entry.symlink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    entry.read_only = (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    if (!entry.directory) entry.size = (std::uintmax_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    const auto ticks = (std::uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32)
        | data.ftLastWriteTime.dwLowDateTime;
#if defined(_MSC_VER)
    // MSVC filesystem's clock uses the same 100 ns epoch as FILETIME.
    entry.modified = std::filesystem::file_time_type(std::filesystem::file_time_type::duration(ticks));
#else
    const auto system_time = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>(ticks - 116444736000000000LL)));
    entry.modified = std::chrono::time_point_cast<std::filesystem::file_time_type::duration>(
        system_time - std::chrono::system_clock::now() + std::filesystem::file_time_type::clock::now());
#endif
    return entry;
}

std::string volume_kind(const std::filesystem::path &volume)
{
    switch (GetDriveTypeW(volume.root_path().c_str())) {
    case DRIVE_FIXED: return "local";
    case DRIVE_REMOVABLE: return "removable";
    case DRIVE_REMOTE: return "network";
    case DRIVE_CDROM: return "optical";
    case DRIVE_RAMDISK: return "ramdisk";
    default: return "drive";
    }
}
#endif
}

std::optional<FileEntry> read_file_entry(const std::filesystem::path &file, std::error_code &error)
{
    error.clear();
#if defined(_WIN32)
    WIN32_FIND_DATAW data{};
    const auto handle = FindFirstFileExW(path::for_io(file).c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (handle == INVALID_HANDLE_VALUE) {
        error = {static_cast<int>(GetLastError()), std::system_category()};
        return {};
    }
    FindClose(handle);
    return from_find_data(file, data);
#else
    std::filesystem::directory_entry item(file, error);
    if (error) return {};
    FileEntry entry;
    entry.path = file;
    entry.name = path::to_utf8(file.filename());
    entry.extension = path::to_utf8(file.extension());
    entry.hidden = path::is_hidden(file);
    const auto status = item.symlink_status(error);
    if (error) return {};
    entry.directory = item.is_directory(error);
    entry.symlink = std::filesystem::is_symlink(status);
    entry.read_only = (status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none;
    if (!entry.directory) { entry.size = item.file_size(error); if (error) entry.size = 0; }
    entry.modified = item.last_write_time(error);
    error.clear();
    return entry;
#endif
}

ScanWorker::ScanWorker() = default;
ScanWorker::~ScanWorker() { cancel(); }

std::uint64_t ScanWorker::scan(std::filesystem::path directory, ScanOptions options,
    BatchCallback on_batch, DoneCallback on_done)
{
    return scan_with_status(std::move(directory), options, std::move(on_batch),
        [callback = std::move(on_done)](auto id, std::string message, std::error_code) {
            if (callback) callback(id, std::move(message));
        });
}

std::uint64_t ScanWorker::scan_with_status(std::filesystem::path directory, ScanOptions options,
    BatchCallback on_batch, StatusCallback on_done)
{
    const auto next = generation_->fetch_add(1, std::memory_order_relaxed) + 1;
    auto callback_mutex = callback_mutex_ = std::make_shared<std::mutex>();
    Request request{next, std::move(directory), options,
        [generation = generation_, next, callback_mutex, callback = std::move(on_batch)](auto id, auto entries) mutable {
            std::lock_guard lock(*callback_mutex);
            if (generation->load() == next && callback) callback(id, std::move(entries));
        },
        [generation = generation_, next, callback_mutex, callback = std::move(on_done)](auto id, auto message, auto code) mutable {
            std::lock_guard lock(*callback_mutex);
            if (generation->load() == next && callback) callback(id, std::move(message), code);
        }};
    worker_.submit([request = std::move(request), generation = generation_](std::stop_token stop) mutable {
        if (!stop.stop_requested()) run(std::move(request), generation, stop);
    });
    return next;
}

void ScanWorker::cancel()
{
    generation_->fetch_add(1, std::memory_order_relaxed);
    worker_.cancel();
}

void ScanWorker::cancel_and_wait_for_callbacks()
{
    cancel();
    std::lock_guard lock(*callback_mutex_);
}

void ScanWorker::run(Request request,
    const std::shared_ptr<std::atomic<std::uint64_t>> &generation, std::stop_token stop)
{
        std::vector<FileEntry> batch;
        batch.reserve(std::max<std::size_t>(1, request.options.batch_size));
#if defined(_WIN32)
        if (path::is_shell_namespace(request.directory)) {
            const bool volume_overview = path::equivalent_lexical(
                request.directory, L"shell:MyComputerFolder");
            std::string shell_error;
            platform::enumerate_shell_folder(request.directory, request.options.include_hidden,
                [&](FileEntry entry) {
                    if (stop.stop_requested() || generation->load(std::memory_order_relaxed) != request.generation) return false;
                    if (volume_overview && entry.directory && entry.path.is_absolute()) {
                        entry.volume = true;
                        entry.volume_kind = volume_kind(entry.path);
                        ULARGE_INTEGER available{}, capacity{}, free{};
                        if (GetDiskFreeSpaceExW(entry.path.c_str(), &available, &capacity, &free)) {
                            entry.volume_capacity = capacity.QuadPart;
                            entry.volume_available = available.QuadPart;
                        }
                    }
                    batch.push_back(std::move(entry));
                    // Publish each drive as soon as its small capacity query
                    // completes. A slow mapped/network volume must not hold
                    // back already available local drives.
                    const auto batch_size = volume_overview
                        ? std::size_t{1}
                        : std::max<std::size_t>(1, request.options.batch_size);
                    if (batch.size() >= batch_size) {
                        if (request.on_batch) request.on_batch(request.generation, std::move(batch));
                        batch.clear();
                    }
                    return true;
                }, shell_error);
            if (generation->load(std::memory_order_relaxed) == request.generation && !stop.stop_requested()) {
                if (!batch.empty() && request.on_batch) request.on_batch(request.generation, std::move(batch));
                if (request.on_done) request.on_done(request.generation, std::move(shell_error), {});
            }
            return;
        }
#endif
#if defined(__APPLE__)
        if (path::equivalent_lexical(request.directory,
                                    std::filesystem::path("/Volumes"))) {
            for (const auto &volume : platform::storage_volumes()) {
                if (stop.stop_requested()
                    || generation->load(std::memory_order_relaxed) != request.generation) {
                    break;
                }
                FileEntry entry;
                entry.path = volume.path;
                entry.name = volume.label;
                entry.directory = true;
                entry.shell_item = true;
                entry.volume = true;
                entry.volume_kind = volume.path == std::filesystem::path("/")
                    ? "local" : "external";
                entry.volume_capacity = volume.capacity;
                entry.volume_available = volume.available;
                batch.push_back(std::move(entry));
                if (batch.size() >= std::max<std::size_t>(1, request.options.batch_size)) {
                    if (request.on_batch) request.on_batch(request.generation, std::move(batch));
                    batch.clear();
                    batch.reserve(std::max<std::size_t>(1, request.options.batch_size));
                }
            }
            if (generation->load(std::memory_order_relaxed) == request.generation
                && !stop.stop_requested()) {
                if (!batch.empty() && request.on_batch) {
                    request.on_batch(request.generation, std::move(batch));
                }
                if (request.on_done) request.on_done(request.generation, {}, {});
            }
            return;
        }
#endif
        if (path::is_unc_server_root(request.directory)) {
            std::error_code share_error;
            const auto shares = platform::network_shares(
                request.directory, share_error);
            for (const auto &share : shares) {
                if (stop.stop_requested() || generation->load(std::memory_order_relaxed) != request.generation) {
                    break;
                }
                FileEntry entry;
                entry.path = share.path;
                entry.name = share.name;
                entry.directory = true;
                entry.hidden = !entry.name.empty()
                    && (entry.name.front() == '.' || entry.name.back() == '$');
                if (!request.options.include_hidden && entry.hidden) continue;
                batch.push_back(std::move(entry));
            }
            if (generation->load(std::memory_order_relaxed) == request.generation && !stop.stop_requested()) {
                if (!batch.empty() && request.on_batch) {
                    request.on_batch(request.generation, std::move(batch));
                }
                if (request.on_done) {
                    request.on_done(request.generation, share_error ? share_error.message() : std::string{}, share_error);
                }
            }
            return;
        }
#if defined(_WIN32)
        WIN32_FIND_DATAW data{};
        const auto pattern = path::for_io(request.directory / L"*");
        auto handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (handle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER)
            handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
                FindExSearchNameMatch, nullptr, 0);
        DWORD enumeration_error = ERROR_NO_MORE_FILES;
        if (handle == INVALID_HANDLE_VALUE) enumeration_error = GetLastError();
        else {
            do {
                if (stop.stop_requested() || generation->load(std::memory_order_relaxed) != request.generation) break;
                if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
                auto entry = from_find_data(request.directory / data.cFileName, data);
                if (!request.options.include_hidden && entry.hidden) continue;
                batch.push_back(std::move(entry));
                if (batch.size() >= std::max<std::size_t>(1, request.options.batch_size)) {
                    if (request.on_batch) request.on_batch(request.generation, std::move(batch));
                    batch.clear();
                    batch.reserve(std::max<std::size_t>(1, request.options.batch_size));
                }
            } while (FindNextFileW(handle, &data));
            enumeration_error = GetLastError();
            FindClose(handle);
        }
        if (generation->load(std::memory_order_relaxed) == request.generation && !stop.stop_requested()) {
            if (!batch.empty() && request.on_batch) request.on_batch(request.generation, std::move(batch));
            std::error_code ec;
            if (enumeration_error != ERROR_NO_MORE_FILES && enumeration_error != ERROR_FILE_NOT_FOUND)
                ec = {static_cast<int>(enumeration_error), std::system_category()};
            if (request.on_done) request.on_done(request.generation, ec ? ec.message() : std::string{}, ec);
        }
#else
        std::error_code error;
        std::filesystem::directory_iterator iterator(
            request.directory,
            request.options.follow_directory_symlinks
                ? std::filesystem::directory_options::follow_directory_symlink
                : std::filesystem::directory_options::none,
            error);

        if (error) {
            if (generation->load(std::memory_order_relaxed) == request.generation && request.on_done) {
                request.on_done(request.generation, error.message(), error);
            }
            return;
        }

        for (const std::filesystem::directory_iterator end; iterator != end && !error;
             iterator.increment(error)) {
            const auto &item = *iterator;
            if (stop.stop_requested() || generation->load(std::memory_order_relaxed) != request.generation) {
                break;
            }
            FileEntry entry;
            entry.path = item.path();
            entry.name = path::to_utf8(item.path().filename());
            entry.extension = path::to_utf8(item.path().extension());
            entry.hidden = path::is_hidden(entry.path);
            if (!request.options.include_hidden && entry.hidden) {
                continue;
            }

            std::error_code item_error;
            const auto status = item.symlink_status(item_error);
            if (!item_error) {
                entry.directory = item.is_directory(item_error);
                entry.symlink = std::filesystem::is_symlink(status);
                entry.read_only = (status.permissions() & std::filesystem::perms::owner_write)
                    == std::filesystem::perms::none;
            }
            if (!entry.directory) {
                entry.size = item.file_size(item_error);
                if (item_error) {
                    entry.size = 0;
                    item_error.clear();
                }
            }
            entry.modified = item.last_write_time(item_error);
            batch.push_back(std::move(entry));

            if (batch.size() >= request.options.batch_size) {
                if (request.on_batch) {
                    request.on_batch(request.generation, std::move(batch));
                }
                batch.clear();
                batch.reserve(std::max<std::size_t>(1, request.options.batch_size));
            }
        }

        if (generation->load(std::memory_order_relaxed) == request.generation && !stop.stop_requested()) {
            if (!batch.empty() && request.on_batch) {
                request.on_batch(request.generation, std::move(batch));
            }
            if (request.on_done) {
                request.on_done(request.generation, error ? error.message() : std::string{}, error);
            }
        }
#endif
}

} // namespace pbfiler
