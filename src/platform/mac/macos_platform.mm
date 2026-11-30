#include "platform/platform_actions.h"

#include "core/path.h"
#include "ops/file_history.h"
#include "platform/mac/default_filer.h"
#include "platform/mac/launch_arguments.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <CoreServices/CoreServices.h>
#import <NetFS/NetFS.h>

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#include <sys/event.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace pbfiler::platform {
std::function<std::error_code()> mac_file_user_force_quit_action(unsigned long pid)
{
    @autoreleasepool {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (!app || app.processIdentifier == NSProcessInfo.processInfo.processIdentifier
            || app.activationPolicy != NSApplicationActivationPolicyRegular
            || [app.bundleIdentifier isEqualToString:@"com.apple.finder"]) return {};
        return [app, pid]() -> std::error_code {
            @autoreleasepool {
                if (app.terminated) return std::make_error_code(std::errc::no_such_process);
                const int queue = kqueue();
                if (queue < 0) return {errno, std::generic_category()};
                struct Close { int fd; ~Close() { close(fd); } } close_queue{queue};
                struct kevent event{};
                EV_SET(&event, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
                if (kevent(queue, &event, 1, nullptr, 0, nullptr) < 0)
                    return {errno, std::generic_category()};
                if (app.terminated) return std::make_error_code(std::errc::no_such_process);
                if (![app forceTerminate]) return std::make_error_code(std::errc::operation_not_permitted);
                const timespec timeout{5, 0};
                const int count = kevent(queue, nullptr, 0, &event, 1, &timeout);
                if (count < 0) return {errno, std::generic_category()};
                if (!count) return std::make_error_code(std::errc::timed_out);
                if (event.flags & EV_ERROR) return {static_cast<int>(event.data), std::generic_category()};
                return {};
            }
        };
    }
}

bool restore_trash_item(const std::filesystem::path &from, const std::filesystem::path &to, std::string &error)
{
    std::error_code ec;
    if(std::filesystem::exists(to,ec)){error="history.conflict";return false;}
    std::filesystem::rename(from,to,ec);error=ec?ec.message():"";return !ec;
}
namespace {

NSString *const kPbFilerClipboardOperation =
    @"com.pbtechlab.pbFiler.file-operation";

std::string utf8(NSString *value)
{
    if (!value) return {};
    const char *bytes = value.UTF8String;
    return bytes ? std::string(bytes) : std::string{};
}

std::string exception_text(NSException *exception)
{
    if (!exception) return "macOS operation failed";
    const auto reason = utf8(exception.reason);
    return reason.empty() ? utf8(exception.name) : reason;
}

std::string error_text(NSError *error, std::string_view fallback)
{
    if (!error) return std::string(fallback);
    auto result = utf8(error.localizedDescription);
    return result.empty() ? std::string(fallback) : result;
}

AccessIssue cocoa_access_issue(NSError *error)
{
    for (int depth = 0; error && depth < 4; ++depth, error = error.userInfo[NSUnderlyingErrorKey]) {
        if ([error.domain isEqualToString:NSPOSIXErrorDomain])
            return access_issue({static_cast<int>(error.code), std::generic_category()});
        if ([error.domain isEqualToString:NSCocoaErrorDomain]
            && (error.code == NSFileReadNoPermissionError || error.code == NSFileWriteNoPermissionError))
            return AccessIssue::Denied;
    }
    return AccessIssue::Other;
}

NSURL *file_url(const std::filesystem::path &path, bool directory = false)
{
    if (path.empty()) return nil;
    const auto &native = path.native();
    return [NSURL fileURLWithFileSystemRepresentation:native.c_str()
                                           isDirectory:directory
                                          relativeToURL:nil];
}

std::filesystem::path path_from_url(NSURL *url)
{
    if (!url || !url.fileURL) return {};
    const char *value = url.fileSystemRepresentation;
    return value ? std::filesystem::path(value) : std::filesystem::path{};
}

void publish_progress(const OperationControl &control,
                      const OperationResult &result,
                      const std::filesystem::path &current) noexcept
{
    if (!control.progress) return;
    try {
        control.progress({result.total,
            result.succeeded + result.failed + result.skipped,
            current, result.completed_bytes, result.total_bytes});
    } catch (...) {
        // Observers cannot unwind through Foundation or filesystem calls.
    }
}

std::filesystem::path unique_destination(
    const std::filesystem::path &preferred)
{
    std::error_code error;
    if (!std::filesystem::exists(preferred, error) && !error) return preferred;
    const auto parent = preferred.parent_path();
    const auto stem = preferred.stem().native();
    const auto extension = preferred.extension().native();
    for (std::uint32_t copy = 2; copy < 10000; ++copy) {
        const auto suffix = std::filesystem::path(
            " (" + std::to_string(copy) + ")").native();
        const auto candidate = parent / (stem + suffix + extension);
        error.clear();
        if (!std::filesystem::exists(candidate, error) && !error) {
            return candidate;
        }
    }
    return {};
}

bool unsafe_destination(const std::filesystem::path &source,
                        const std::filesystem::path &destination,
                        ClipboardAction action) noexcept
{
    try {
        if (action == ClipboardAction::Move
            && path::equivalent_lexical(source.parent_path(), destination)) {
            return true;
        }
        std::error_code error;
        return std::filesystem::is_directory(source, error) && !error
            && path::is_same_or_descendant(destination, source);
    } catch (...) {
        return true;
    }
}

OperationResult perform_workspace_copy_or_move(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    ClipboardAction action, CollisionPolicy collisions,
    const OperationControl &control)
{
    OperationResult result;
    result.total = sources.size();
    publish_progress(control, result, {});
    if (control.stop.stop_requested()) {
        result.cancelled = true;
        return result;
    }
    std::error_code destination_error;
    if (!std::filesystem::is_directory(destination, destination_error)) {
        result.failed = result.total;
        result.message = destination_error ? destination_error.message()
                                           : "file.destination_unavailable";
        return result;
    }
    struct Group {
        std::filesystem::path parent;
        std::vector<std::filesystem::path> items;
        bool duplicate = false;
    };
    std::vector<Group> groups;
    const auto add_group = [&groups](const std::filesystem::path &source,
                                     bool duplicate) {
        const auto parent = path::normalize(source.parent_path());
        auto group = std::find_if(groups.begin(), groups.end(),
            [&parent, duplicate](const auto &candidate) {
                return candidate.duplicate == duplicate
                    && path::equivalent_lexical(candidate.parent, parent);
            });
        if (group == groups.end()) {
            groups.push_back({parent, {source}, duplicate});
        } else {
            group->items.push_back(source);
        }
    };
    NSFileManager *manager = NSFileManager.defaultManager;
    for (const auto &source : sources) {
        if (control.stop.stop_requested()) {
            result.cancelled = true;
            break;
        }
        std::error_code source_error;
        if (!std::filesystem::exists(source, source_error) || source_error) {
            ++result.failed;
            if (result.message.empty()) {
                result.message = source_error ? source_error.message()
                                              : "file.source_unavailable";
            }
            publish_progress(control, result, source);
            continue;
        }
        if (unsafe_destination(source, destination, action)) {
            ++result.failed;
            if (result.message.empty()) result.message = "file.same_destination";
            publish_progress(control, result, source);
            continue;
        }
        const auto target = destination / source.filename();
        std::error_code target_error;
        const bool target_exists = std::filesystem::exists(target, target_error);
        if (target_error) {
            ++result.failed;
            if (result.message.empty()) result.message = target_error.message();
            publish_progress(control, result, source);
            continue;
        }
        auto decision = collisions;
        if (target_exists && decision == CollisionPolicy::Ask) {
            if (control.resolve_collision) {
                const auto answer = control.resolve_collision(source, target);
                if (!answer) {
                    result.cancelled = true;
                    break;
                }
                decision = *answer;
            } else {
                // Finder's collision dialog is not exposed as public API.
                // Keep both is the only non-destructive unattended choice.
                decision = CollisionPolicy::KeepBoth;
            }
        }
        if (target_exists && decision == CollisionPolicy::Skip) {
            ++result.skipped;
            publish_progress(control, result, source);
            continue;
        }
        if (target_exists && decision == CollisionPolicy::Replace) {
            if (path::equivalent_lexical(source, target)) {
                ++result.failed;
                if (result.message.empty()) result.message = "file.same_destination";
                publish_progress(control, result, source);
                continue;
            }
            const auto staging = destination / path::from_utf8(
                ".pbfiler-replace-" + utf8(NSUUID.UUID.UUIDString));
            NSError *operation_error = nil;
            BOOL succeeded = [manager copyItemAtURL:file_url(source)
                                               toURL:file_url(staging)
                                               error:&operation_error];
            if (succeeded) {
                succeeded = [manager replaceItemAtURL:file_url(target)
                                        withItemAtURL:file_url(staging)
                                       backupItemName:nil
                                              options:0
                                     resultingItemURL:nil
                                                error:&operation_error];
            }
            if (succeeded && action == ClipboardAction::Move) {
                succeeded = [manager removeItemAtURL:file_url(source)
                                               error:&operation_error];
            }
            if (!succeeded) [manager removeItemAtURL:file_url(staging) error:nil];
            if (succeeded) ++result.succeeded;
            else {
                ++result.failed;
                if (result.message.empty()) {
                    result.message = error_text(operation_error,
                                                "file.replace_failed");
                    if (action == ClipboardAction::Move)
                        result.first_failure = FileFailure{"history.move", source, target, result.message,
                                                           cocoa_access_issue(operation_error)};
                }
            }
            publish_progress(control, result, source);
            continue;
        }
        if (target_exists && decision == CollisionPolicy::KeepBoth) {
            if (action == ClipboardAction::Copy
                && path::equivalent_lexical(source.parent_path(), destination)) {
                add_group(source, true);
                continue;
            }
            const auto unique = unique_destination(target);
            NSError *operation_error = nil;
            const BOOL succeeded = !unique.empty()
                && (action == ClipboardAction::Move
                    ? [manager moveItemAtURL:file_url(source)
                                       toURL:file_url(unique)
                                       error:&operation_error]
                    : [manager copyItemAtURL:file_url(source)
                                       toURL:file_url(unique)
                                       error:&operation_error]);
            if (succeeded) ++result.succeeded;
            else {
                ++result.failed;
                if (result.message.empty()) {
                    result.message = error_text(operation_error,
                                                "file.operation_failed");
                    if (action == ClipboardAction::Move)
                        result.first_failure = FileFailure{"history.move", source, unique, result.message,
                                                           cocoa_access_issue(operation_error)};
                }
            }
            publish_progress(control, result, source);
            continue;
        }
        add_group(source, false);
    }
    @autoreleasepool {
        NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
        for (const auto &group : groups) {
            if (control.stop.stop_requested()) {
                result.cancelled = true;
                break;
            }
            NSMutableArray<NSString *> *names =
                [NSMutableArray arrayWithCapacity:group.items.size()];
            for (const auto &source : group.items) {
                const auto name = path::to_utf8(source.filename());
                [names addObject:[NSString stringWithUTF8String:
                    name.c_str()]];
            }
            NSInteger tag = 0;
            const BOOL accepted = [workspace
                performFileOperation:group.duplicate ? NSWorkspaceDuplicateOperation
                                                     : action == ClipboardAction::Move
                                                   ? NSWorkspaceMoveOperation
                                                   : NSWorkspaceCopyOperation
                source:[NSString stringWithUTF8String:
                    path::to_utf8(group.parent).c_str()]
                destination:group.duplicate ? @"" : [NSString stringWithUTF8String:
                    path::to_utf8(destination).c_str()]
                files:names
                tag:&tag];
            if (accepted && tag >= 0) result.succeeded += group.items.size();
            else {
                result.failed += group.items.size();
                if (action == ClipboardAction::Move && !result.first_failure) {
                    // NSWorkspace reports only group-level failure here.
                    const bool single = group.items.size() == 1;
                    result.first_failure = FileFailure{"history.move", single ? group.items.front() : group.parent,
                        single ? destination / group.items.front().filename() : destination, "file.operation_failed"};
                }
                if (result.message.empty()) result.message = "file.operation_failed";
            }
            publish_progress(control, result,
                             group.items.empty() ? std::filesystem::path{}
                                                 : group.items.back());
        }
    }
    return result;
}

OperationResult perform_workspace_trash(
    const std::vector<std::filesystem::path> &targets,
    const OperationControl &control)
{
    OperationResult result;
    result.total = targets.size();
    publish_progress(control, result, {});
    @autoreleasepool {
        NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
        if (control.stop.stop_requested()) {
            result.cancelled = true;
            return result;
        }
        NSMutableArray<NSURL *> *urls =
            [NSMutableArray arrayWithCapacity:targets.size()];
        for (const auto &target : targets) [urls addObject:file_url(target)];
        std::mutex wait_mutex;
        std::condition_variable wait_ready;
        bool finished = false;
        std::vector<std::pair<std::filesystem::path,
                              std::filesystem::path>> recycled;
        std::string failure;
        auto *wait_mutex_ptr = &wait_mutex;
        auto *wait_ready_ptr = &wait_ready;
        auto *finished_ptr = &finished;
        auto *recycled_ptr = &recycled;
        AccessIssue issue = AccessIssue::Other;
        auto *issue_ptr = &issue;
        auto *failure_ptr = &failure;
        [workspace recycleURLs:urls completionHandler:
            ^(NSDictionary<NSURL *, NSURL *> *new_urls, NSError *error) {
                std::lock_guard lock(*wait_mutex_ptr);
                for (NSURL *original in new_urls) {
                    recycled_ptr->emplace_back(path_from_url(original),
                                               path_from_url(new_urls[original]));
                }
                if (error) {
                    *failure_ptr = error_text(error, "file.trash_failed");
                    *issue_ptr = cocoa_access_issue(error);
                }
                *finished_ptr = true;
                wait_ready_ptr->notify_all();
            }];
        if (NSThread.isMainThread) {
            for (;;) {
                {
                    std::lock_guard lock(wait_mutex);
                    if (finished) break;
                }
                [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode
                    beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
            }
        } else {
            std::unique_lock lock(wait_mutex);
            wait_ready.wait(lock, [&] { return finished; });
        }
        result.succeeded = recycled.size();
        result.failed = result.total - result.succeeded;
        result.message = std::move(failure);
        if (result.failed) {
            for (const auto &target : targets) {
                if (std::none_of(recycled.begin(), recycled.end(), [&](const auto &item) {
                    return path::equivalent_lexical(target, item.first);
                })) {
                    result.first_failure = FileFailure{"history.delete", target, {},
                        result.message.empty() ? "file.trash_failed" : result.message, issue};
                    break;
                }
            }
        }
        for (const auto &[original, stored] : recycled) {
            if (control.trashed) control.trashed(original, stored);
            publish_progress(control, result, original);
        }
    }
    return result;
}

std::string shell_quote(std::string_view value)
{
    std::string result("'");
    for (const char character : value) {
        if (character == '\'') result += "'\"'\"'";
        else result.push_back(character);
    }
    result.push_back('\'');
    return result;
}

bool replace_all(std::string &value, std::string_view needle,
                 std::string_view replacement)
{
    bool replaced = false;
    std::size_t position = 0;
    while ((position = value.find(needle, position)) != std::string::npos) {
        value.replace(position, needle.size(), replacement);
        position += replacement.size();
        replaced = true;
    }
    return replaced;
}

std::string applescript_quote(std::string_view value)
{
    std::string result;
    result.reserve(value.size() + 8);
    for (const char character : value) {
        switch (character) {
        case '\\': result += "\\\\"; break;
        case '"': result += "\\\""; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        default: result.push_back(character); break;
        }
    }
    return result;
}

std::filesystem::path directory_path(NSSearchPathDirectory directory,
                                     const std::filesystem::path &fallback)
{
    NSArray<NSURL *> *urls = [NSFileManager.defaultManager
        URLsForDirectory:directory inDomains:NSUserDomainMask];
    if (urls.count > 0) {
        const auto value = path_from_url(urls.firstObject);
        if (!value.empty()) return value;
    }
    return fallback;
}

} // namespace

std::optional<std::filesystem::path> pick_file(FilePickerKind kind,
    void *, std::string_view title, const std::filesystem::path &initial,
    std::string &error)
{
    error.clear();
    @try {
        const bool save = kind == FilePickerKind::BookmarkExport;
        NSSavePanel *panel = save ? [NSSavePanel savePanel] : [NSOpenPanel openPanel];
        panel.title = [[NSString alloc] initWithBytes:title.data() length:title.size() encoding:NSUTF8StringEncoding];
        if (kind == FilePickerKind::BookmarkIcon) panel.allowedFileTypes = @[@"png", @"ico", @"jpg", @"jpeg", @"bmp", @"gif", @"tif", @"tiff"];
        else panel.allowedFileTypes = save ? @[@"json"] : @[@"json", @"hfcbook"];
        if (!save) {
            NSOpenPanel *open = (NSOpenPanel *)panel;
            open.canChooseDirectories = NO; open.allowsMultipleSelection = NO;
        }
        if (!initial.empty()) panel.directoryURL = file_url(initial.parent_path(), true);
        if (save) panel.nameFieldStringValue = @"bookmarks.json";
        if ([panel runModal] != NSModalResponseOK) return std::nullopt;
        return path_from_url(panel.URL);
    } @catch (NSException *exception) {
        error = exception_text(exception); return std::nullopt;
    }
}

std::filesystem::path executable_path()
{
    @autoreleasepool {
        @try {
            if (NSURL *url = NSBundle.mainBundle.executableURL) {
                const auto result = path_from_url(url);
                if (!result.empty()) return result;
            }
        } @catch (NSException *) {
        }
    }
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size) {
        std::vector<char> buffer(size + 1, '\0');
        if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
            std::error_code error;
            auto result = std::filesystem::weakly_canonical(buffer.data(), error);
            return error ? std::filesystem::path(buffer.data()) : result;
        }
    }
    return std::filesystem::current_path() / "pbFiler";
}

std::filesystem::path home_directory()
{
    @autoreleasepool {
        const auto home = utf8(NSHomeDirectory());
        if (!home.empty()) return std::filesystem::path(home);
    }
    if (const char *home = std::getenv("HOME")) return home;
    return executable_path().parent_path();
}

std::chrono::milliseconds double_click_interval()
{
    return std::chrono::milliseconds(static_cast<long long>(NSEvent.doubleClickInterval * 1000));
}

bool shift_key_pressed()
{
    return (NSEvent.modifierFlags & NSEventModifierFlagShift) != 0;
}

std::filesystem::path user_data_directory()
{
    if (const char *directory = std::getenv("PBFILER_DATA_DIR"); directory && *directory)
        return path::normalize(path::from_utf8(directory));
    @autoreleasepool {
        const auto base = directory_path(
            NSApplicationSupportDirectory,
            home_directory() / "Library/Application Support");
        return base / "pbFiler";
    }
}

std::vector<KnownLocation> known_locations()
{
    @autoreleasepool {
        const auto home = home_directory();
        return {
            {"volumes", "sidebar.volumes", "desktop", std::filesystem::path("/Volumes")},
            {"home", "sidebar.home", "home", home},
            {"desktop", "sidebar.desktop", "desktop",
             directory_path(NSDesktopDirectory, home / "Desktop")},
            {"documents", "sidebar.documents", "document",
             directory_path(NSDocumentDirectory, home / "Documents")},
            {"downloads", "sidebar.downloads", "download",
             directory_path(NSDownloadsDirectory, home / "Downloads")},
        };
    }
}

std::vector<StorageVolume> storage_volumes()
{
    std::vector<StorageVolume> result;
    @autoreleasepool {
        @try {
            NSArray<NSURLResourceKey> *keys = @[
                NSURLVolumeNameKey,
                NSURLVolumeTotalCapacityKey,
                NSURLVolumeAvailableCapacityKey
            ];
            NSArray<NSURL *> *volumes = [NSFileManager.defaultManager
                mountedVolumeURLsIncludingResourceValuesForKeys:keys
                options:NSVolumeEnumerationSkipHiddenVolumes];
            for (NSURL *url in volumes) {
                StorageVolume volume;
                volume.path = path_from_url(url);
                if (volume.path.empty()) continue;

                NSString *name = nil;
                NSNumber *capacity = nil;
                NSNumber *available = nil;
                [url getResourceValue:&name forKey:NSURLVolumeNameKey error:nil];
                [url getResourceValue:&capacity forKey:NSURLVolumeTotalCapacityKey error:nil];
                [url getResourceValue:&available forKey:NSURLVolumeAvailableCapacityKey error:nil];
                if (name.length) {
                    volume.label = path::to_utf8(std::filesystem::path(name.UTF8String));
                } else if (volume.path == std::filesystem::path("/")) {
                    volume.label = "/";
                } else {
                    volume.label = path::to_utf8(volume.path.filename());
                }
                if (capacity && capacity.unsignedLongLongValue > 0) {
                    volume.capacity = capacity.unsignedLongLongValue;
                    if (available) volume.available = std::min<std::uintmax_t>(
                        available.unsignedLongLongValue, *volume.capacity);
                }
                result.push_back(std::move(volume));
            }
        } @catch (NSException *) {
        }
    }
    if (std::none_of(result.begin(), result.end(), [](const StorageVolume &volume) {
            return volume.path == std::filesystem::path("/");
        })) {
        StorageVolume startup;
        startup.label = "/";
        startup.path = "/";
        std::error_code error;
        const auto space = std::filesystem::space(startup.path, error);
        if (!error) {
            startup.capacity = space.capacity;
            startup.available = space.available;
        }
        result.insert(result.begin(), std::move(startup));
    }
    return result;
}

std::vector<std::filesystem::path> filesystem_roots()
{
    std::vector<std::filesystem::path> result{std::filesystem::path("/")};
    @autoreleasepool {
        @try {
            NSArray<NSURL *> *volumes = [NSFileManager.defaultManager
                mountedVolumeURLsIncludingResourceValuesForKeys:nil
                options:NSVolumeEnumerationSkipHiddenVolumes];
            for (NSURL *url in volumes) {
                auto path = path_from_url(url);
                if (!path.empty()) result.push_back(std::move(path));
            }
        } @catch (NSException *) {
        }
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

std::vector<RemovableDrive> removable_drives()
{
    return {};
}

bool show_system_folder_options(void *, std::string &error)
{
    error = "System folder options are only available on Windows.";
    return false;
}

bool read_system_folder_view_options(bool &, bool &, std::string &error)
{
    error = "System folder options are only available on Windows.";
    return false;
}

bool show_network_drive_dialog(void *, bool, std::string &error)
{
    error = "Network drive dialogs are only available on Windows.";
    return false;
}

bool safely_remove_drive(const std::filesystem::path &, void *, std::string &error)
{
    error = "Safe hardware removal is only available on Windows.";
    return false;
}

std::vector<NetworkShare> network_shares(
    const std::filesystem::path &, std::error_code &error)
{
    error = std::make_error_code(std::errc::operation_not_supported);
    return {};
}

bool is_network_authentication_error(const std::error_code &) { return false; }

namespace {

bool network_scheme(std::string_view address, std::string_view scheme)
{
    if (address.size() < scheme.size() + 3) return false;
    for (std::size_t index = 0; index < scheme.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(address[index]))
            != std::tolower(static_cast<unsigned char>(scheme[index]))) {
            return false;
        }
    }
    return address.substr(scheme.size(), 3) == "://";
}

std::string display_network_address(std::string_view address)
{
    std::string result(address);
    const auto scheme = result.find("://");
    if (scheme == std::string::npos) return result;
    const auto authority = scheme + 3;
    const auto end = result.find('/', authority);
    const auto at = result.find('@', authority);
    if (at != std::string::npos && (end == std::string::npos || at < end)) {
        result.erase(authority, at - authority + 1);
    }
    return result;
}

NSURL *network_url(std::string_view address)
{
    NSString *value = [[NSString alloc]
        initWithBytes:address.data() length:address.size()
        encoding:NSUTF8StringEncoding];
    if (!value) return nil;
    if ([value hasPrefix:@"\\\\"] || [value hasPrefix:@"//"]) {
        NSString *tail = [value substringFromIndex:2];
        tail = [tail stringByReplacingOccurrencesOfString:@"\\" withString:@"/"];
        NSArray<NSString *> *parts = [tail componentsSeparatedByString:@"/"];
        if (!parts.count || !parts.firstObject.length) return nil;
        NSURLComponents *components = [NSURLComponents new];
        components.scheme = @"smb";
        components.host = parts.firstObject;
        if (parts.count > 1) {
            components.path = [@"/" stringByAppendingString:
                [[parts subarrayWithRange:NSMakeRange(1, parts.count - 1)]
                    componentsJoinedByString:@"/"]];
        }
        return components.URL;
    }
    NSURLComponents *components = [NSURLComponents componentsWithString:value];
    if (!components.URL) {
        NSString *escaped = [value stringByAddingPercentEncodingWithAllowedCharacters:
            NSCharacterSet.URLFragmentAllowedCharacterSet];
        components = [NSURLComponents componentsWithString:escaped];
    }
    if (components.password.length) return nil;
    return components.URL;
}

std::filesystem::path mounted_location_for_url(NSURL *requested)
{
    if (!requested) return {};
    NSArray<NSURL *> *volumes = [NSFileManager.defaultManager
        mountedVolumeURLsIncludingResourceValuesForKeys:
            @[NSURLVolumeURLForRemountingKey]
        options:NSVolumeEnumerationSkipHiddenVolumes];
    for (NSURL *volume in volumes) {
        NSURL *remount = nil;
        if (![volume getResourceValue:&remount
                               forKey:NSURLVolumeURLForRemountingKey
                                error:nil] || !remount) {
            continue;
        }
        const bool same_scheme = [remount.scheme
            caseInsensitiveCompare:requested.scheme] == NSOrderedSame;
        const bool same_host = [remount.host
            caseInsensitiveCompare:requested.host] == NSOrderedSame;
        NSString *left = remount.path.stringByStandardizingPath;
        NSString *right = requested.path.stringByStandardizingPath;
        if (same_scheme && same_host && [left isEqualToString:right]) {
            return path_from_url(volume);
        }
    }
    return {};
}

NSError *network_error_object(int status, std::string_view address)
{
    NSString *location = [[NSString alloc]
        initWithBytes:address.data() length:address.size()
        encoding:NSUTF8StringEncoding] ?: @"";
    const auto domain = status > 0 ? NSPOSIXErrorDomain : NSOSStatusErrorDomain;
    NSError *underlying = [NSError errorWithDomain:domain code:status userInfo:nil];
    NSString *description = underlying.localizedDescription;
    if (location.length) {
        description = [NSString stringWithFormat:@"%@\n%@", location, description];
    }
    return [NSError errorWithDomain:domain code:status userInfo:@{
        NSLocalizedDescriptionKey: description
    }];
}

void show_network_error(void *owner, int status, std::string address)
{
    const auto present = ^{
        NSAlert *alert = [NSAlert alertWithError:network_error_object(status, address)];
        NSView *view = (__bridge NSView *)owner;
        if (view.window) {
            [alert beginSheetModalForWindow:view.window completionHandler:nil];
        } else {
            [alert runModal];
        }
    };
    if (NSThread.isMainThread) present();
    else dispatch_async(dispatch_get_main_queue(), present);
}

} // namespace

bool is_network_mount_address(std::string_view address)
{
    return network_scheme(address, "smb") || network_scheme(address, "afp")
        || network_scheme(address, "nfs") || address.starts_with("\\\\")
        || address.starts_with("//");
}

NetworkConnectionResult mount_network_address(std::string_view address,
                                               void *owner)
{
    NetworkConnectionResult result;
    const auto display_address = display_network_address(address);
    @autoreleasepool {
        NSURL *url = network_url(address);
        if (!url || !url.scheme.length || !url.host.length) {
            result.error = "The network address is invalid. Passwords must be entered in the macOS login dialog.";
            show_network_error(owner, EINVAL, display_address);
            return result;
        }
        if (auto mounted = mounted_location_for_url(url); !mounted.empty()) {
            result.state = NetworkConnectionState::Connected;
            result.locations.push_back(std::move(mounted));
            return result;
        }
        NSMutableDictionary *open_options = [NSMutableDictionary dictionary];
        open_options[(__bridge NSString *)kNAUIOptionKey] =
            (__bridge NSString *)kNAUIOptionAllowUI;
        CFArrayRef mountpoints = nullptr;
        const int status = NetFSMountURLSync((__bridge CFURLRef)url, nullptr,
            nullptr, nullptr, (__bridge CFMutableDictionaryRef)open_options,
            nullptr, &mountpoints);
        if (status == 0) {
            if (mountpoints) {
                for (id item in (__bridge NSArray *)mountpoints) {
                    if ([item isKindOfClass:NSString.class]) {
                        const auto value = utf8((NSString *)item);
                        if (!value.empty()) result.locations.emplace_back(value);
                    } else if ([item isKindOfClass:NSURL.class]) {
                        auto value = path_from_url((NSURL *)item);
                        if (!value.empty()) result.locations.push_back(std::move(value));
                    }
                }
                CFRelease(mountpoints);
            }
            if (!result.locations.empty()) {
                result.state = NetworkConnectionState::Connected;
                return result;
            }
            result.error = "macOS did not return a mount point.";
            show_network_error(owner, EIO, display_address);
            return result;
        }
        if (mountpoints) CFRelease(mountpoints);
        if (status == userCanceledErr) {
            result.state = NetworkConnectionState::Cancelled;
            return result;
        }
        NSError *error = network_error_object(status, display_address);
        result.error = error_text(error, "Network mount failed");
        show_network_error(owner, status, display_address);
    }
    return result;
}

bool can_authenticate_network_path(const std::filesystem::path &)
{
    return false;
}

NetworkConnectionResult authenticate_network_path(
    const std::filesystem::path &, void *)
{
    NetworkConnectionResult result;
    result.error = "The location is not a mountable network address.";
    return result;
}

std::size_t physical_core_count()
{
    std::uint32_t count = 0;
    std::size_t size = sizeof(count);
    if (sysctlbyname("hw.physicalcpu", &count, &size, nullptr, 0) == 0
        && count > 0) {
        return count;
    }
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

bool atomic_replace(const std::filesystem::path &temporary,
                    const std::filesystem::path &target,
                    std::string &error)
{
    error.clear();
    if (::rename(temporary.c_str(), target.c_str()) == 0) return true;
    error = std::error_code(errno, std::generic_category()).message();
    return false;
}

bool is_file_package(const std::filesystem::path &target)
{
    @autoreleasepool {
        return [NSWorkspace.sharedWorkspace isFilePackageAtPath:file_url(target).path];
    }
}

bool open_item(const std::filesystem::path &target, std::string &error)
{
    error.clear();
    @autoreleasepool {
        @try {
            if ([NSWorkspace.sharedWorkspace openURL:file_url(target)]) return true;
            error = "macOS could not open the selected item";
        } @catch (NSException *exception) {
            error = exception_text(exception);
        }
    }
    return false;
}

bool open_new_window(const std::filesystem::path &directory, std::string &error)
{
    @try {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = file_url(executable_path());
        task.arguments = @[@"--new-window", [[NSString alloc] initWithUTF8String:directory.c_str()]];
        NSError *native_error = nil;
        if (![task launchAndReturnError:&native_error]) {
            error = error_text(native_error, "Cannot open a new window"); return false;
        }
        error.clear(); return true;
    } @catch (NSException *exception) { error = exception_text(exception); return false; }
}

bool open_in_browser(const std::filesystem::path &document, std::string &error)
{
    @autoreleasepool {
        @try {
            NSURL *browser = [NSWorkspace.sharedWorkspace URLForApplicationToOpenURL:
                [NSURL URLWithString:@"https://example.org/"]];
            if (!browser) { error = "Cannot determine the default web browser"; return false; }
            NSTask *task = [NSTask new];
            task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/open"];
            task.arguments = @[@"-a", browser.path, file_url(document).path];
            NSError *failure = nil;
            if (![task launchAndReturnError:&failure]) {
                error = error_text(failure, "Could not launch the browser");
                return false;
            }
            [task waitUntilExit];
            if (task.terminationStatus == 0) return true;
            error = "Could not open the document in the default browser";
        } @catch (NSException *exception) { error = exception_text(exception); }
        return false;
    }
}

bool launch_item(const std::filesystem::path &target, std::string_view arguments,
                 bool run_as_administrator, std::string &error)
{
    error.clear();
    if (arguments.empty() && !run_as_administrator) return open_item(target, error);
    const auto parsed = split_launch_arguments(arguments);
    if (!parsed) { error = "Unclosed quote or trailing escape in launch arguments"; return false; }
    @autoreleasepool {
        @try {
            NSURL *url = file_url(target);
            const bool application = [url.pathExtension.lowercaseString isEqualToString:@"app"];
            const bool executable = !application && [NSFileManager.defaultManager isExecutableFileAtPath:url.path];
            NSMutableArray<NSString *> *args = [NSMutableArray array];
            NSURL *program = url;
            if (application && run_as_administrator) {
                program = [NSBundle bundleWithURL:url].executableURL;
                if (!program) { error = "Cannot locate the application's executable"; return false; }
            } else if (!executable) {
                if (run_as_administrator) {
                    error = "Administrator launch requires an application or executable";
                    return false;
                }
                NSURL *app = application ? url : [NSWorkspace.sharedWorkspace URLForApplicationToOpenURL:url];
                if (!app) { error = "No application is available for this file"; return false; }
                program = [NSURL fileURLWithPath:@"/usr/bin/open"];
                [args addObjectsFromArray:@[@"-a", app.path]];
                if (!application) [args addObject:url.path];
                [args addObject:@"--args"];
            }
            for (const auto &argument : *parsed)
                [args addObject:[NSString stringWithUTF8String:argument.c_str()]];
            if (run_as_administrator) {
                std::string command = shell_quote(utf8(program.path));
                for (NSString *argument in args) command += " " + shell_quote(utf8(argument));
                command += " >/dev/null 2>&1 &";
                const auto source = "do shell script \"" + applescript_quote(command)
                    + "\" with administrator privileges";
                NSAppleScript *script = [[NSAppleScript alloc]
                    initWithSource:[NSString stringWithUTF8String:source.c_str()]];
                NSDictionary *details = nil;
                [script executeAndReturnError:&details];
                if (details) { error = utf8(details[NSAppleScriptErrorMessage]); return false; }
                return true;
            }
            NSTask *task = [NSTask new];
            task.executableURL = program;
            task.arguments = args;
            task.currentDirectoryURL = file_url(target.parent_path(), true);
            NSError *launch_error = nil;
            if ([task launchAndReturnError:&launch_error]) return true;
            error = error_text(launch_error, "Could not launch the selected item");
        } @catch (NSException *exception) { error = exception_text(exception); }
    }
    return false;
}

bool open_in_editor(const std::filesystem::path &target,
                    std::uint64_t line, std::uint64_t column,
                    std::string_view command_template, std::string &error)
{
    if (command_template.empty()) return open_item(target, error);
    try {
        std::string command(command_template);
        const bool included_file = replace_all(command, "{file}",
            shell_quote(path::to_utf8(target)));
        replace_all(command, "{line}",
                    std::to_string(std::max<std::uint64_t>(line, 1)));
        replace_all(command, "{column}",
                    std::to_string(std::max<std::uint64_t>(column, 1)));
        if (!included_file) command += " " + shell_quote(path::to_utf8(target));

        @autoreleasepool {
            @try {
                NSTask *task = [[NSTask alloc] init];
                task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
                task.arguments = @[@"-c",
                    [NSString stringWithUTF8String:command.c_str()]];
                task.currentDirectoryURL = file_url(target.parent_path(), true);
                NSError *launch_error = nil;
                if ([task launchAndReturnError:&launch_error]) {
                    error.clear();
                    return true;
                }
                error = error_text(launch_error,
                                   "Could not start the configured editor");
            } @catch (NSException *exception) {
                error = exception_text(exception);
            }
        }
    } catch (const std::exception &exception) {
        error = exception.what();
    }
    return false;
}

bool reveal_item(const std::filesystem::path &target, std::string &error)
{
    error.clear();
    @autoreleasepool {
        @try {
            NSURL *url = file_url(target);
            if (!url) {
                error = "Invalid file path";
                return false;
            }
            [NSWorkspace.sharedWorkspace
                activateFileViewerSelectingURLs:@[url]];
            return true;
        } @catch (NSException *exception) {
            error = exception_text(exception);
        }
    }
    return false;
}

bool show_properties(const std::vector<std::filesystem::path> &targets,
                     std::string &error)
{
    if (targets.empty()) {
        error = "No file was selected";
        return false;
    }
    try {
        std::string source = "tell application \"Finder\"\n";
        for (const auto &target : targets) {
            source += "open information window of ((POSIX file \"";
            source += applescript_quote(path::to_utf8(target));
            source += "\") as alias)\n";
        }
        source += "activate\nend tell\n";
        @autoreleasepool {
            @try {
                NSString *script_source =
                    [NSString stringWithUTF8String:source.c_str()];
                NSAppleScript *script = [[NSAppleScript alloc]
                    initWithSource:script_source];
                NSDictionary *details = nil;
                [script executeAndReturnError:&details];
                if (!details || details.count == 0) {
                    error.clear();
                    return true;
                }
                NSString *message = details[NSAppleScriptErrorMessage];
                error = utf8(message);
                if (error.empty()) {
                    error = "Finder could not show item information";
                }
            } @catch (NSException *exception) {
                error = exception_text(exception);
            }
        }
    } catch (const std::exception &exception) {
        error = exception.what();
    }
    return false;
}

bool show_shell_context_menu(const std::vector<std::filesystem::path> &,
                             bool, std::string &error, FileContextAction *action, FileContextCommands *)
{
    error = "Finder context menus are not exposed by a public AppKit API";
    return false;
}

} // namespace pbfiler::platform

// NSMenu の選択結果を受け取るためのターゲット
@interface PBFilerPopupMenuTarget : NSObject
@property(nonatomic) NSInteger chosen;
- (void)choose:(NSMenuItem *)sender;
@end

@implementation PBFilerPopupMenuTarget
- (void)choose:(NSMenuItem *)sender
{
    self.chosen = sender.tag;
}
@end

namespace pbfiler::platform {

int show_popup_menu(void *native_window,
                    const std::vector<PopupMenuItem> &items) noexcept
{
    if (items.empty() || ![NSThread isMainThread]) return -1;
    @autoreleasepool {
        @try {
            PBFilerPopupMenuTarget *target = [[PBFilerPopupMenuTarget alloc] init];
            target.chosen = -1;
            NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
            menu.autoenablesItems = NO;
            for (const auto &item : items) {
                if (item.separator) {
                    [menu addItem:[NSMenuItem separatorItem]];
                    continue;
                }
                NSString *title = [NSString stringWithUTF8String:item.label.c_str()];
                NSMenuItem *menu_item = [[NSMenuItem alloc]
                    initWithTitle:title ?: @""
                           action:@selector(choose:)
                    keyEquivalent:@""];
                menu_item.target = target;
                menu_item.tag = item.id;
                menu_item.enabled = item.enabled;
                [menu addItem:menu_item];
            }
            // popUpMenuPositioningItem はメニューが閉じるまで戻らない（同期）
            NSView *view = (__bridge NSView *)native_window;
            if (view && [view isKindOfClass:NSView.class] && view.window) {
                const NSPoint screen = NSEvent.mouseLocation;
                const NSPoint in_window =
                    [view.window convertPointFromScreen:screen];
                const NSPoint in_view = [view convertPoint:in_window fromView:nil];
                [menu popUpMenuPositioningItem:nil atLocation:in_view inView:view];
            } else {
                [menu popUpMenuPositioningItem:nil
                                    atLocation:NSEvent.mouseLocation
                                        inView:nil];
            }
            return static_cast<int>(target.chosen);
        } @catch (NSException *) {
            return -1;
        }
    }
}

bool show_folder_background_context_menu(const std::filesystem::path &,
                                         bool, FolderBackgroundAction &action,
                                         std::string &error, FileHistory *)
{
    action = FolderBackgroundAction::None;
    error = "Finder context menus are not exposed by a public AppKit API";
    return false;
}

bool invoke_file_manager_history(const std::filesystem::path &,
                                 bool, std::string &error)
{
    // Finder does not expose its file-operation undo stack through a public
    // AppKit API. Do not replace it with an application-private filesystem
    // history: text fields retain their normal AppKit/Slint undo behavior.
    error.clear();
    return false;
}

bool set_file_clipboard(const std::vector<std::filesystem::path> &paths,
                        ClipboardAction action, std::string &error)
{
    if (paths.empty()) {
        error = "clipboard.empty";
        return false;
    }
    @autoreleasepool {
        @try {
            NSMutableArray<NSURL *> *urls =
                [NSMutableArray arrayWithCapacity:paths.size()];
            for (const auto &path : paths) {
                NSURL *url = file_url(path);
                if (!url) {
                    error = "Clipboard contains an invalid file path";
                    return false;
                }
                [urls addObject:url];
            }
            NSPasteboard *pasteboard = NSPasteboard.generalPasteboard;
            [pasteboard clearContents];
            if (![pasteboard writeObjects:urls]) {
                error = "macOS rejected the file clipboard data";
                return false;
            }
            [pasteboard setString:action == ClipboardAction::Move
                    ? @"move" : @"copy"
                           forType:kPbFilerClipboardOperation];
            error.clear();
            return true;
        } @catch (NSException *exception) {
            error = exception_text(exception);
        }
    }
    return false;
}

std::vector<std::filesystem::path> get_file_clipboard(
    ClipboardAction &action, std::string &error)
{
    std::vector<std::filesystem::path> result;
    action = ClipboardAction::Copy;
    @autoreleasepool {
        @try {
            NSPasteboard *pasteboard = NSPasteboard.generalPasteboard;
            NSDictionary *options =
                @{NSPasteboardURLReadingFileURLsOnlyKey: @YES};
            NSArray<NSURL *> *urls = [pasteboard
                readObjectsForClasses:@[NSURL.class] options:options];
            for (NSURL *url in urls) {
                auto path = path_from_url(url);
                if (!path.empty() && path.is_absolute()) {
                    result.push_back(std::move(path));
                }
            }
            NSString *operation =
                [pasteboard stringForType:kPbFilerClipboardOperation];
            if ([operation isEqualToString:@"move"]) {
                action = ClipboardAction::Move;
            }
            if (result.empty()) error = "clipboard.empty";
            else error.clear();
        } @catch (NSException *exception) {
            error = exception_text(exception);
            result.clear();
        }
    }
    return result;
}

OperationResult shell_copy_or_move(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    ClipboardAction action, CollisionPolicy collisions)
{
    return shell_copy_or_move(sources, destination, action, collisions, {});
}

OperationResult shell_copy_or_move(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    ClipboardAction action, CollisionPolicy collisions,
    const OperationControl &control)
{
    try {
        @autoreleasepool {
            @try {
                return perform_workspace_copy_or_move(
                    sources, destination, action, collisions, control);
            } @catch (NSException *exception) {
                OperationResult result;
                result.total = sources.size();
                result.failed = sources.size();
                result.cancelled = control.stop.stop_requested();
                result.message = exception_text(exception);
                publish_progress(control, result, {});
                return result;
            }
        }
    } catch (const std::exception &exception) {
        OperationResult result;
        result.total = sources.size();
        result.failed = sources.size();
        result.cancelled = control.stop.stop_requested();
        result.message = exception.what();
        publish_progress(control, result, {});
        return result;
    }
}

OperationResult create_file_links(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    const OperationControl &control)
{
    auto history=control.history?control.history->begin("history.link"):nullptr;
    OperationResult result;
    result.total = sources.size();
    publish_progress(control, result, {});
    for (const auto &source : sources) {
        if (control.stop.stop_requested()) {
            result.cancelled = true;
            break;
        }
        auto target = destination / source.filename();
        target += ".alias";
        for (int copy = 2; std::filesystem::exists(target) && copy < 10000;
             ++copy) {
            target = destination / source.filename();
            target += " (" + std::to_string(copy) + ").alias";
        }
        std::error_code error;
        if(history)history->capture(target);
        if (std::filesystem::is_directory(source, error) && !error) {
            std::filesystem::create_directory_symlink(source, target, error);
        } else {
            error.clear();
            std::filesystem::create_symlink(source, target, error);
        }
        if (error) {
            ++result.failed;
            if (result.message.empty()) result.message = error.message();
        } else {
            if(history)history->output({},target,false);
            ++result.succeeded;
        }
        publish_progress(control, result, source);
    }
    publish_progress(control, result, {});
    return result;
}

OperationResult move_to_trash(
    const std::vector<std::filesystem::path> &targets)
{
    return move_to_trash(targets, {});
}

OperationResult move_to_trash(
    const std::vector<std::filesystem::path> &targets,
    const OperationControl &control)
{
    return perform_workspace_trash(targets, control);
}

namespace default_filer {
namespace {
NSString *const previous_handler_key = @"PBFilerPreviousFolderHandlerURL";
NSString *const previous_viewer_key = @"PBFilerPreviousFileViewer";

void update_file_viewer(bool enable, NSBundle *bundle, NSUserDefaults *defaults, NSString *domain)
{
    NSMutableDictionary *global = [[defaults persistentDomainForName:domain] mutableCopy];
    if (!global) global = [NSMutableDictionary dictionary];
    NSString *viewer = global[@"NSFileViewer"];
    if (enable) {
        if ([viewer isEqualToString:bundle.bundleIdentifier]) return;
        [defaults setObject:@{@"present": @(viewer != nil), @"value": viewer ?: @""}
                     forKey:previous_viewer_key];
        global[@"NSFileViewer"] = bundle.bundleIdentifier;
    } else {
        if ([viewer isEqualToString:bundle.bundleIdentifier]) {
            NSDictionary *previous = [defaults dictionaryForKey:previous_viewer_key];
            if ([previous[@"present"] boolValue]) global[@"NSFileViewer"] = previous[@"value"];
            else [global removeObjectForKey:@"NSFileViewer"];
        }
        [defaults removeObjectForKey:previous_viewer_key];
    }
    [defaults setPersistentDomain:global forName:domain];
}

bool same_app(NSURL *left, NSURL *right)
{
    return left && right && [left.URLByResolvingSymlinksInPath.URLByStandardizingPath
        isEqual:right.URLByResolvingSymlinksInPath.URLByStandardizingPath];
}
}

bool is_default(NSBundle *bundle, NSWorkspace *workspace, NSUserDefaults *defaults, NSString *viewer_domain)
{
    return [bundle.bundleURL.pathExtension isEqualToString:@"app"]
        && same_app(bundle.bundleURL, [workspace URLForApplicationToOpenContentType:UTTypeFolder])
        && (!defaults || [[defaults persistentDomainForName:viewer_domain][@"NSFileViewer"]
                            isEqualToString:bundle.bundleIdentifier]);
}

void set_default(bool enable, NSBundle *bundle, NSWorkspace *workspace,
                 NSUserDefaults *defaults, DefaultFilerCallback completion, NSString *viewer_domain)
{
    NSURL *app = bundle.bundleURL;
    if (![app.pathExtension isEqualToString:@"app"] || !bundle.bundleIdentifier.length) {
        completion(false, "Launch pbFiler.app to change the default folder application");
        return;
    }
    NSURL *current = [workspace URLForApplicationToOpenContentType:UTTypeFolder];
    const bool already_default = same_app(current, app);
    if (enable == already_default) {
        update_file_viewer(enable, bundle, defaults, viewer_domain);
        completion(true, {});
        return;
    }
    NSURL *target = app;
    if (!enable) {
        NSString *saved = [defaults stringForKey:previous_handler_key];
        target = saved ? [NSURL URLWithString:saved] : nil;
        if (!target.fileURL || same_app(target, app)
            || ![NSFileManager.defaultManager fileExistsAtPath:target.path])
            target = [workspace URLForApplicationWithBundleIdentifier:@"com.apple.finder"];
        if (!target) { completion(false, "Cannot find the previous folder application or Finder"); return; }
    }
    __weak NSWorkspace *weak_workspace = workspace;
    [workspace setDefaultApplicationAtURL:target toOpenContentType:UTTypeFolder
        completionHandler:^(NSError *error) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (error) { completion(false, error_text(error, "Folder association change failed")); return; }
                NSURL *actual = [weak_workspace URLForApplicationToOpenContentType:UTTypeFolder];
                if (!same_app(actual, target)) {
                    completion(false, "macOS did not apply the requested folder association");
                    return;
                }
                if (enable && current) [defaults setObject:current.absoluteString forKey:previous_handler_key];
                else if (!enable) [defaults removeObjectForKey:previous_handler_key];
                update_file_viewer(enable, bundle, defaults, viewer_domain);
                completion(true, {});
            });
        }];
}
} // namespace default_filer

bool is_default_filer()
{
    return default_filer::is_default(NSBundle.mainBundle, NSWorkspace.sharedWorkspace,
                                      NSUserDefaults.standardUserDefaults);
}

void set_default_filer(bool enable, DefaultFilerCallback completion)
{
    @autoreleasepool {
        NSBundle *bundle = NSBundle.mainBundle;
        if ([bundle.bundleURL.pathExtension isEqualToString:@"app"]) {
            const auto status = LSRegisterURL((__bridge CFURLRef)bundle.bundleURL, true);
            if (status != noErr) {
                completion(false, "Cannot register pbFiler.app: " + std::to_string(status));
                return;
            }
        }
        default_filer::set_default(enable, bundle, NSWorkspace.sharedWorkspace,
                                   NSUserDefaults.standardUserDefaults, std::move(completion));
    }
}


bool system_uses_dark_theme()
{
    @autoreleasepool {
        @try {
            if (@available(macOS 10.14, *)) {
                NSAppearance *appearance = NSApp.effectiveAppearance;
                NSString *match = [appearance bestMatchFromAppearancesWithNames:
                    @[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
                if ([match isEqualToString:NSAppearanceNameDarkAqua]) return true;
            }
            NSString *style = [NSUserDefaults.standardUserDefaults
                stringForKey:@"AppleInterfaceStyle"];
            return [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame;
        } @catch (NSException *) {
            return false;
        }
    }
}

void apply_native_window_theme(void *native_window, bool dark) noexcept
{
    if (!native_window) return;
    @autoreleasepool {
        @try {
            NSView *view = (__bridge NSView *)native_window;
            NSWindow *window = view.window;
            if (@available(macOS 10.14, *)) {
                window.appearance = [NSAppearance appearanceNamed:
                    dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
            }
        } @catch (NSException *) {
        }
    }
}

void center_window_on_primary_display(void *native_window) noexcept
{
    if (!native_window) return;
    @autoreleasepool {
        @try {
            NSView *view = (__bridge NSView *)native_window;
            NSWindow *window = view.window;
            NSScreen *screen = NSScreen.mainScreen;
            if (!window || !screen) return;
            const NSRect work = screen.visibleFrame;
            const NSRect frame = window.frame;
            const NSPoint origin = NSMakePoint(
                NSMidX(work) - NSWidth(frame) / 2.0,
                NSMidY(work) - NSHeight(frame) / 2.0);
            [window setFrameOrigin:origin];
        } @catch (NSException *) {
        }
    }
}

} // namespace pbfiler::platform
