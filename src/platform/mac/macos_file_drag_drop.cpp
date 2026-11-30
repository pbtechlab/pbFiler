#include "platform/file_drag_drop.h"

#include "platform/file_drag_drop_internal.h"

#include <utility>

namespace pbfiler::platform {

struct FileDropTargetRegistration::Impl {
    bool registered = false;
    std::string error =
        "native macOS file drag and drop is not implemented yet";

    void reset() noexcept { registered = false; }
};

FileDragResult begin_file_drag(const FileDragRequest &) noexcept
{
    return {FileDragStatus::Unsupported, FileDragEffect::None,
            "native macOS file drag source is reserved for an "
            "NSDraggingSource/NSPasteboard adapter"};
}

FileDropDecodeResult decode_slint_file_drop(
    const SlintFileDropInput &input) noexcept
{
    // Slint's portable user-data/plain-text path remains usable on macOS even
    // before the native NSPasteboard bridge is added.
    return file_drag_drop_detail::decode_slint_input(input);
}

bool validate_file_drop_destination(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    std::string &error) noexcept
{
    return file_drag_drop_detail::validate_destination(
        sources, destination, error);
}

std::optional<FileDropLogicalPoint> file_drop_point_to_window(
    void *, FileDropPoint) noexcept
{
    return std::nullopt;
}

FileDropTargetRegistration::FileDropTargetRegistration() noexcept = default;
FileDropTargetRegistration::~FileDropTargetRegistration() = default;
FileDropTargetRegistration::FileDropTargetRegistration(
    FileDropTargetRegistration &&) noexcept = default;
FileDropTargetRegistration &FileDropTargetRegistration::operator=(
    FileDropTargetRegistration &&) noexcept = default;

FileDropTargetRegistration::FileDropTargetRegistration(
    std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

bool FileDropTargetRegistration::valid() const noexcept
{
    return impl_ && impl_->registered;
}

const std::string &FileDropTargetRegistration::error() const noexcept
{
    static const std::string empty;
    return impl_ ? impl_->error : empty;
}

void FileDropTargetRegistration::reset() noexcept
{
    if (impl_) impl_->reset();
}

FileDropTargetRegistration register_file_drop_target(
    void *, FileDropTargetOptions) noexcept
{
    try {
        return FileDropTargetRegistration(
            std::make_unique<FileDropTargetRegistration::Impl>());
    } catch (...) {
        return {};
    }
}

} // namespace pbfiler::platform
