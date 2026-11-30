#include "ops/file_ops.h"

#include "core/path.h"

#include <algorithm>
#include <cerrno>
#include <utility>
#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace pbfiler {
namespace {

platform::OperationResult rejected_operation(
    std::size_t total, std::string message,
    const platform::OperationControl &control,
    const std::filesystem::path &current = {})
{
    platform::OperationResult result;
    result.failed = total;
    result.total = total;
    result.cancelled = control.stop.stop_requested();
    result.message = std::move(message);
    if (control.progress) {
        try {
            control.progress({total, total, current, std::nullopt, std::nullopt});
        } catch (...) {
            // Progress observers must not change filesystem operation results.
        }
    }
    return result;
}

platform::OperationResult cancelled_operation(
    std::size_t total, const platform::OperationControl &control)
{
    platform::OperationResult result;
    result.total = total;
    result.cancelled = true;
    if (control.progress) {
        try {
            control.progress({total, 0, {}, std::nullopt, std::nullopt});
        } catch (...) {
        }
    }
    return result;
}

std::error_code create_empty_file(const std::filesystem::path &file)
{
#if defined(_WIN32)
    const auto handle = CreateFileW(path::for_io(file).c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {static_cast<int>(GetLastError()), std::system_category()};
    if (!CloseHandle(handle))
        return {static_cast<int>(GetLastError()), std::system_category()};
#else
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0 || ::close(fd) < 0) return {errno, std::generic_category()};
#endif
    return {};
}

template<class Create>
bool create_unique(const std::filesystem::path &parent, std::string_view name,
                   std::filesystem::path &created, std::string &error, Create create)
{
    if (!FileOps::valid_filename(name)) {
        error = "file.invalid_name";
        return false;
    }
    const auto preferred = path::from_utf8(name);
    const auto stem = preferred.stem();
    const auto extension = preferred.extension();
    for (int copy = 1; copy < 10000; ++copy) {
        auto candidate = parent / preferred;
        if (copy > 1) {
            candidate = parent / stem;
            candidate += std::filesystem::path(" (" + std::to_string(copy) + ")");
            candidate += extension;
        }
        const auto ec = create(candidate);
        if (!ec) {
            created = std::move(candidate);
            error.clear();
            return true;
        }
        if (ec != std::errc::file_exists) {
            error = ec.message();
            return false;
        }
    }
    error = "file.exists";
    return false;
}

} // namespace

bool FileOps::valid_filename(std::string_view name)
{
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    static constexpr std::string_view forbidden = "<>:\"/\\|?*";
#if defined(_WIN32)
    if (path::is_reserved_device_name(name)) return false;
#endif
    return std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; })
        && name.find_first_of(forbidden) == std::string_view::npos
        && name.back() != ' ' && name.back() != '.';
}

bool FileOps::create_folder(const std::filesystem::path &parent,
                            std::string_view preferred_name,
                            std::filesystem::path &created,
                            std::string &error)
{
    return create_unique(parent, preferred_name, created, error, [](const auto &candidate) {
        std::error_code ec;
        if (!std::filesystem::create_directory(path::for_io(candidate), ec) && !ec)
            ec = std::make_error_code(std::errc::file_exists);
        return ec;
    });
}

bool FileOps::create_text_file(const std::filesystem::path &parent,
                               std::string_view preferred_name,
                               std::filesystem::path &created,
                               std::string &error)
{
    return create_unique(parent, preferred_name, created, error, create_empty_file);
}

bool FileOps::rename(const std::filesystem::path &source,
                     std::string_view new_name,
                     std::filesystem::path &result,
                     std::string &error, std::error_code *cause)
{
    if (!valid_filename(new_name)) {
        error = "file.invalid_name";
        return false;
    }
    result = source.parent_path() / path::from_utf8(new_name);
    const auto ec = path::rename_no_replace(source, result);
    if (cause) *cause = ec;
    if (ec) {
        error = ec == std::errc::file_exists ? "file.exists" : ec.message();
        return false;
    }
    return true;
}

platform::OperationResult FileOps::paste(const std::filesystem::path &destination,
                                          platform::CollisionPolicy collisions)
{
    return paste(destination, collisions, {});
}

platform::OperationResult FileOps::paste(
    const std::filesystem::path &destination,
    platform::CollisionPolicy collisions,
    const platform::OperationControl &control)
{
    std::string error;
    platform::ClipboardAction action = platform::ClipboardAction::Copy;
    auto sources = platform::get_file_clipboard(action, error);
    if (sources.empty()) {
        return rejected_operation(0,
            error.empty() ? "clipboard.empty" : std::move(error), control);
    }
    return paste(sources, action, destination, collisions, control);
}

platform::OperationResult FileOps::paste(
    const std::vector<std::filesystem::path> &sources,
    platform::ClipboardAction action, const std::filesystem::path &destination,
    platform::CollisionPolicy collisions, const platform::OperationControl &control)
{
    if (sources.empty()) return rejected_operation(0, "clipboard.empty", control);
    if (control.stop.stop_requested()) {
        return cancelled_operation(sources.size(), control);
    }
    for (const auto &source : sources) {
        if (path::equivalent_lexical(source.parent_path(), destination)
            && action == platform::ClipboardAction::Move) {
            return rejected_operation(sources.size(), "file.same_destination",
                                      control, source);
        }
        std::error_code type_error;
        if (std::filesystem::is_directory(path::for_io(source), type_error) && !type_error
            && path::is_same_or_descendant(destination, source)) {
            return rejected_operation(sources.size(),
                "file.destination_inside_source", control, source);
        }
    }
    // Explorer treats Ctrl+C followed by Ctrl+V in the source folder as
    // "make a copy", not as a replace conflict. Delegate KeepBoth naming to
    // the native Shell so Windows supplies its localized ` - Copy`,
    // ` - Copy (2)` convention while preserving the file extension.
    const bool copy_in_place = action == platform::ClipboardAction::Copy
        && std::all_of(sources.begin(), sources.end(),
            [&destination](const auto &source) {
                return path::equivalent_lexical(
                    source.parent_path(), destination);
            });
    const auto effective_collisions = copy_in_place
        && collisions == platform::CollisionPolicy::Ask
        ? platform::CollisionPolicy::KeepBoth : collisions;
    return platform::shell_copy_or_move(
        sources, destination, action, effective_collisions, control);
}

platform::OperationResult FileOps::trash(const std::vector<std::filesystem::path> &targets)
{
    return trash(targets, {});
}

platform::OperationResult FileOps::trash(
    const std::vector<std::filesystem::path> &targets,
    const platform::OperationControl &control)
{
    return platform::move_to_trash(targets, control);
}

} // namespace pbfiler
