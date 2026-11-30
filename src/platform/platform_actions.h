#pragma once

#include <cstdint>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace pbfiler { class FileHistory; }
namespace pbfiler::platform {

enum class ClipboardAction { Copy, Move };
enum class CollisionPolicy { Ask, Replace, KeepBoth, Skip };

enum class AccessIssue { Other, Denied, Sharing, ReadOnly };
AccessIssue access_issue(const std::error_code &error);

struct FileFailure {
    std::string operation;
    std::filesystem::path source;
    std::filesystem::path destination;
    std::string reason;
    AccessIssue issue = AccessIssue::Other;
};

enum class QuitOutcome { Exited, AlreadyExited, HolderStillRunning, OwnerStillRunning, TimedOut, Failed };

struct FileUser {
    std::filesystem::path resource;
    unsigned long pid;
    std::string name;
    std::filesystem::path executable;
    // Binds the force-quit action to the application instance observed during discovery.
    // Runs on a worker. Success means the observed process has exited.
    std::function<std::error_code()> force_quit;
    unsigned long owner_pid = 0;
    std::function<bool()> holder_exited;
    std::function<bool()> owner_exited;
    QuitOutcome quit_outcome(std::error_code error) const;
};

using FileUsersUpdate = std::function<void(const std::vector<FileUser> &)>;
std::vector<FileUser> find_file_users(const FileFailure &failure, std::stop_token stop, const FileUsersUpdate &update = {});

struct OperationResult {
    std::size_t succeeded = 0;
    std::size_t failed = 0;
    bool cancelled = false;
    std::string message;
    std::size_t skipped = 0;
    std::size_t total = 0;
    std::optional<std::uintmax_t> completed_bytes;
    std::optional<std::uintmax_t> total_bytes;
    std::optional<FileFailure> first_failure;
};

struct OperationProgress {
    // Item counts refer to the top-level paths supplied by the caller. During
    // recursive Shell work current_path may identify a descendant.
    std::size_t total_items = 0;
    std::size_t completed_items = 0;
    std::filesystem::path current_path;
    // Byte counts are present only when every top-level item has a reliable
    // regular-file size. Completed bytes count successful items only.
    std::optional<std::uintmax_t> completed_bytes;
    std::optional<std::uintmax_t> total_bytes;
};

using OperationProgressCallback = std::function<void(const OperationProgress &)>;

struct OperationControl {
    std::stop_token stop;
    // Invoked synchronously on the operation thread. Exceptions are ignored.
    OperationProgressCallback progress;
    // Desktop transfers may use the Shell's detailed, modeless progress UI.
    bool native_progress = false;
    // Ask can be resolved by the host. nullopt cancels the operation.
    std::function<std::optional<CollisionPolicy>(const std::filesystem::path &,
        const std::filesystem::path &)> resolve_collision;
    std::shared_ptr<pbfiler::FileHistory> history;
    std::function<void(const std::filesystem::path &, const std::filesystem::path &)> trashed;
};

struct KnownLocation {
    std::string id;
    std::string label_key;
    std::string kind;
    std::filesystem::path path;
};

struct NetworkShare {
    std::string name;
    std::filesystem::path path;
};

struct RemovableDrive {
    std::string label;
    std::filesystem::path path;
    friend bool operator==(const RemovableDrive &, const RemovableDrive &) = default;
};

struct StorageVolume {
    std::string label;
    std::filesystem::path path;
    std::optional<std::uintmax_t> capacity;
    std::optional<std::uintmax_t> available;
};

enum class NetworkConnectionState { Connected, Cancelled, Failed };

struct NetworkConnectionResult {
    NetworkConnectionState state = NetworkConnectionState::Failed;
    std::vector<std::filesystem::path> locations;
    std::string error;
};

std::filesystem::path executable_path();
std::filesystem::path resource_directory();
std::chrono::milliseconds double_click_interval();
bool shift_key_pressed();
std::filesystem::path home_directory();
std::filesystem::path user_data_directory();
enum class FilePickerKind { BookmarkImport, BookmarkExport, BookmarkIcon };
// nullopt and an empty error mean the user cancelled.
std::optional<std::filesystem::path> pick_file(FilePickerKind kind,
    void *owner, std::string_view title, const std::filesystem::path &initial,
    std::string &error);
std::vector<KnownLocation> known_locations();
std::vector<std::filesystem::path> filesystem_roots();
// Enumerates mounted storage with capacity metadata. Implementations may
// perform filesystem or network I/O, so callers must keep this off the UI
// thread.
std::vector<StorageVolume> storage_volumes();
std::vector<RemovableDrive> removable_drives();
std::vector<NetworkShare> network_shares(
    const std::filesystem::path &server_root, std::error_code &error);
bool is_network_authentication_error(const std::error_code &error);
// True for addresses (for example smb://server/share) that must be handed to
// the OS network-mount UI before they become ordinary filesystem paths.
bool is_network_mount_address(std::string_view address);
// Uses the platform credential/mount UI. Passwords are handled by the OS and
// are never returned to or stored by pbFiler.
NetworkConnectionResult mount_network_address(std::string_view address,
                                               void *owner);
// Windows UNC paths can be authenticated in place. Other platforms return
// false and use mount_network_address() for unmounted network locations.
bool can_authenticate_network_path(const std::filesystem::path &path);
NetworkConnectionResult authenticate_network_path(
    const std::filesystem::path &path, void *owner);
// Windows uses the same Shell/network dialogs as Explorer. Other platforms
// report unsupported without opening a substitute dialog.
bool show_system_folder_options(void *owner, std::string &error);
bool read_system_folder_view_options(bool &show_hidden_files,
                                     bool &show_file_extensions,
                                     std::string &error);
bool show_network_drive_dialog(void *owner, bool connect,
                               std::string &error);
bool safely_remove_drive(const std::filesystem::path &root, void *owner,
                         std::string &error);
std::size_t physical_core_count();
bool atomic_replace(const std::filesystem::path &temporary,
                    const std::filesystem::path &target,
                    std::string &error);
// macOS application/document packages open as items rather than folders.
bool is_file_package(const std::filesystem::path &target);
bool open_item(const std::filesystem::path &target, std::string &error);
bool open_in_browser(const std::filesystem::path &document, std::string &error);
bool launch_item(const std::filesystem::path &target, std::string_view arguments,
                 bool run_as_administrator, std::string &error);
bool open_new_window(const std::filesystem::path &directory, std::string &error);
bool open_in_editor(const std::filesystem::path &target,
                    std::uint64_t line, std::uint64_t column,
                    std::string_view command_template, std::string &error);
bool reveal_item(const std::filesystem::path &target, std::string &error);
bool show_properties(const std::vector<std::filesystem::path> &targets,
                     std::string &error);
enum class FileContextAction { None, Delete, Rename, Paste };
struct FileContextCommands {
    std::vector<std::string> labels;
    std::optional<std::size_t> selected;
};
bool show_shell_context_menu(const std::vector<std::filesystem::path> &targets,
                             bool extended, std::string &error,
                             FileContextAction *action = nullptr, FileContextCommands *commands = nullptr);
enum class FolderBackgroundAction {
    None,
    NewFolder,
    NewTextFile,
    Refresh,
    SortName,
    SortType,
    SortSize,
    SortModified,
    Paste,
    Undo,
    Redo,
};
bool show_folder_background_context_menu(const std::filesystem::path &folder,
                                         bool extended,
                                         FolderBackgroundAction &action,
                                         std::string &error,
                                         pbfiler::FileHistory *history = nullptr);
// Invokes the file manager's session-wide Undo/Redo command when the platform
// exposes one. Windows Shell owns this history; unsupported platforms return
// false without substituting an application-private filesystem history.
bool invoke_file_manager_history(const std::filesystem::path &folder,
                                 bool redo, std::string &error);
bool set_file_clipboard(const std::vector<std::filesystem::path> &paths,
                        ClipboardAction action, std::string &error);
std::vector<std::filesystem::path> get_file_clipboard(ClipboardAction &action,
                                                       std::string &error);
OperationResult shell_copy_or_move(const std::vector<std::filesystem::path> &sources,
                                   const std::filesystem::path &destination,
                                   ClipboardAction action,
                                   CollisionPolicy collisions);
OperationResult shell_copy_or_move(const std::vector<std::filesystem::path> &sources,
                                   const std::filesystem::path &destination,
                                   ClipboardAction action,
                                   CollisionPolicy collisions,
                                   const OperationControl &control);
OperationResult create_file_links(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    const OperationControl &control = {});
OperationResult move_to_trash(const std::vector<std::filesystem::path> &targets);
OperationResult move_to_trash(const std::vector<std::filesystem::path> &targets,
                              const OperationControl &control);
bool restore_trash_item(const std::filesystem::path &trashed,
                        const std::filesystem::path &original, std::string &error);
bool system_uses_dark_theme();
// Folder/drive association on Windows; LaunchServices folder handler on macOS.
bool is_default_filer();
using DefaultFilerCallback = std::function<void(bool, std::string)>;
// Completion may be asynchronous (macOS can request the user's consent).
void set_default_filer(bool enable, DefaultFilerCallback completion);
// Applies the application's selected appearance to native window chrome.
// native_window is HWND on Windows and NSView on macOS.
void apply_native_window_theme(void *native_window, bool dark) noexcept;
// Centers a temporary utility window in the primary display's usable area.
// native_window is HWND on Windows and NSView on macOS.
void center_window_on_primary_display(void *native_window) noexcept;

#if defined(__APPLE__)
// macOS専用: Finderのコンテキストメニューは公開APIで表示できないため、
// pbFiler独自の項目を NSMenu でマウス位置にポップアップ表示する。
struct PopupMenuItem {
    int id = 0;
    std::string label;
    bool enabled = true;
    bool separator = false;
};
// 選択された項目の id を返す。キャンセル時は -1。
int show_popup_menu(void *native_window,
                    const std::vector<PopupMenuItem> &items) noexcept;
#endif

} // namespace pbfiler::platform
