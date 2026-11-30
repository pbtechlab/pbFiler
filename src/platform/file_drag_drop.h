#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pbfiler::platform {

// Values are flags so an OLE source/target can advertise more than one
// possibility. A negotiated/proposed effect is always reduced to one flag.
enum class FileDragEffect : std::uint32_t {
    None = 0,
    Copy = 1U << 0U,
    Move = 1U << 1U,
    Link = 1U << 2U,
};

constexpr FileDragEffect operator|(FileDragEffect left,
                                   FileDragEffect right) noexcept
{
    return static_cast<FileDragEffect>(static_cast<std::uint32_t>(left)
        | static_cast<std::uint32_t>(right));
}

constexpr FileDragEffect operator&(FileDragEffect left,
                                   FileDragEffect right) noexcept
{
    return static_cast<FileDragEffect>(static_cast<std::uint32_t>(left)
        & static_cast<std::uint32_t>(right));
}

constexpr FileDragEffect &operator|=(FileDragEffect &left,
                                    FileDragEffect right) noexcept
{
    left = left | right;
    return left;
}

constexpr bool has_file_drag_effect(FileDragEffect effects,
                                    FileDragEffect effect) noexcept
{
    return effect != FileDragEffect::None
        && (effects & effect) == effect;
}

enum class FileDragStatus {
    Dropped,
    Cancelled,
    Failed,
    Unsupported,
};

struct FileDragRequest {
    std::vector<std::filesystem::path> paths;
    FileDragEffect allowed_effects =
        FileDragEffect::Copy | FileDragEffect::Move;
    FileDragEffect preferred_effect = FileDragEffect::Copy;

    // Optional HWND on Windows. Required NSView on macOS. begin_file_drag
    // verifies that the call is made by the owning platform UI thread.
    void *owner_native_window = nullptr;
    // Tab references are private to this process: Explorer must never copy a
    // folder or create a shortcut when the user intends to detach a tab.
    bool tab_reference = false;
    // Called synchronously by native tab drags as the pointer moves. Outside
    // feedback describes detaching, even when an external OLE target rejects
    // the private tab payload. It must not change the negotiated file effect.
    std::function<void(bool outside_owner)> tab_feedback;
};

struct FileDragResult {
    FileDragStatus status = FileDragStatus::Failed;
    FileDragEffect effect = FileDragEffect::None;
    std::string error;

    bool released_outside_owner = false;

    bool dropped() const noexcept { return status == FileDragStatus::Dropped; }
};

// Starts the platform drag loop. Windows uses the synchronous OLE modal loop;
// macOS services AppKit's tracking run-loop mode until NSDraggingSource ends.
// Call this only from the owning UI thread during a left-button drag event.
[[nodiscard]] FileDragResult begin_file_drag(
    const FileDragRequest &request) noexcept;

// Adapter input for Slint's DropEvent without making pbfiler_core link to
// Slint. The Controller can copy a checked
// std::vector<std::filesystem::path> from DataTransfer::user_data() into
// native_paths, plain_text() into plain_text_utf8, and map DragAction to the
// effect fields. Native paths take precedence over the textual fallback.
struct SlintFileDropInput {
    std::vector<std::filesystem::path> native_paths;
    std::string plain_text_utf8;
    FileDragEffect proposed_effect = FileDragEffect::None;
    FileDragEffect allowed_effects =
        FileDragEffect::Copy | FileDragEffect::Move;
    // None is deliberately safe: a missing/unknown Slint DragAction is not
    // silently promoted to a destructive or accepting action.
    FileDragEffect fallback_effect = FileDragEffect::None;
    // Required when reject_recursive_drop is true.
    std::filesystem::path destination;
    bool reject_recursive_drop = true;
};

struct FileDropDecodeResult {
    std::vector<std::filesystem::path> paths;
    FileDragEffect effect = FileDragEffect::None;
    std::string error;

    bool accepted() const noexcept
    {
        return !paths.empty() && effect != FileDragEffect::None && error.empty();
    }
};

// Accepts newline-delimited absolute paths or text/uri-list style file: URIs.
// Malformed escapes, invalid UTF-8, remote file URIs on non-Windows systems,
// relative paths, NULs, excessive payloads, and recursive drops are rejected.
[[nodiscard]] FileDropDecodeResult decode_slint_file_drop(
    const SlintFileDropInput &input) noexcept;

// Reusable guard for Controller-side drops and native IDropTarget callbacks.
// Sources and destination must be absolute. This rejects a destination that
// is a source itself or lies beneath one, including aliases that
// weakly_canonical() can resolve.
[[nodiscard]] bool validate_file_drop_destination(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    std::string &error) noexcept;

enum class FileDropPhase { Enter, Over, Leave, Drop };

struct FileDropModifiers {
    bool shift = false;
    bool control = false;
    bool alt = false;
    bool primary_button = false;
    bool secondary_button = false;
};

struct FileDropPoint {
    std::int32_t screen_x = 0;
    std::int32_t screen_y = 0;
};

struct FileDropLogicalPoint {
    float x = 0;
    float y = 0;
};

// Converts a native screen point from FileDropEvent to the logical,
// top-left-origin coordinate space used by the Slint window content.
[[nodiscard]] std::optional<FileDropLogicalPoint>
file_drop_point_to_window(void *native_window,
                          FileDropPoint point) noexcept;

struct FileDropEvent {
    FileDropPhase phase = FileDropPhase::Enter;
    // View is valid only for the duration of FileDropHandler.
    std::span<const std::filesystem::path> paths;
    std::filesystem::path destination;
    FileDragEffect source_effects = FileDragEffect::None;
    FileDragEffect proposed_effect = FileDragEffect::None;
    FileDropModifiers modifiers;
    FileDropPoint screen_position;
    // Windows: a Shell IDropTarget negotiated this effect for a file or for
    // delayed archive extraction into a folder. The handler approves/paints
    // the target; the platform delivers the original data object.
    bool shell_file_target = false;
    // Windows archive sources may expose only relative preview names until
    // Drop. Preview events have no paths. Never register temporary bookmarks
    // or queue a path-only transfer that can outlive the source's temp files.
    bool deferred_source_paths = false;
};

// Return one effect to accept the event or None to reject it. Exceptions are
// caught by the platform boundary and become a rejected drop.
using FileDropHandler = std::function<FileDragEffect(const FileDropEvent &)>;
using FileDropDestinationProvider =
    std::function<std::filesystem::path(FileDropPoint)>;

struct FileDropTargetOptions {
    FileDragEffect allowed_effects =
        FileDragEffect::Copy | FileDragEffect::Move;
    FileDragEffect fallback_effect = FileDragEffect::Copy;
    // Required for an accepting target when reject_recursive_drop is true.
    FileDropDestinationProvider destination;
    FileDropHandler handler;
    bool reject_recursive_drop = true;
    // Windows only: replace an OLE target already installed on an HWND owned
    // by this application. Use when the UI backend registers a target but
    // does not surface native file drops. The previous target is not restored.
    bool replace_existing_target = false;
    // Windows: use the registered Shell drop handler for non-directory items
    // (programs, shortcuts, documents with a DropHandler). Never copy onto them.
    bool delegate_file_targets = false;
};

// Move-only RAII token. Registration and destruction/reset must occur on the
// owning UI thread and before the native window is destroyed. Windows uses
// RegisterDragDrop/RevokeDragDrop and retains its OLE STA for this lifetime;
// macOS registers file URLs on the supplied NSView and restores its class.
class FileDropTargetRegistration {
public:
    FileDropTargetRegistration() noexcept;
    ~FileDropTargetRegistration();

    FileDropTargetRegistration(FileDropTargetRegistration &&) noexcept;
    FileDropTargetRegistration &operator=(
        FileDropTargetRegistration &&) noexcept;

    FileDropTargetRegistration(const FileDropTargetRegistration &) = delete;
    FileDropTargetRegistration &operator=(
        const FileDropTargetRegistration &) = delete;

    bool valid() const noexcept;
    const std::string &error() const noexcept;
    void reset() noexcept;

private:
    struct Impl;
    explicit FileDropTargetRegistration(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend FileDropTargetRegistration register_file_drop_target(
        void *, FileDropTargetOptions) noexcept;
};

// native_window must be an HWND on Windows or the attached NSView returned by
// Slint Window::appkit_view() on macOS.
[[nodiscard]] FileDropTargetRegistration register_file_drop_target(
    void *native_window, FileDropTargetOptions options) noexcept;

} // namespace pbfiler::platform
