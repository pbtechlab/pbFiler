#include "platform/platform_actions.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <thread>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace pbfiler::platform {
bool restore_trash_item(const std::filesystem::path &from, const std::filesystem::path &to, std::string &error)
{
    std::error_code ec;
    if(std::filesystem::exists(to,ec)){error="history.conflict";return false;}
    std::filesystem::rename(from,to,ec);error=ec?ec.message():"";return !ec;
}
std::chrono::milliseconds double_click_interval() { return std::chrono::milliseconds(500); }
bool shift_key_pressed() { return false; }
namespace {

void publish_progress(const OperationControl &control,
                      std::size_t total, std::size_t completed,
                      const std::filesystem::path &current = {})
{
    if (!control.progress) {
        return;
    }
    try {
        control.progress({total, completed, current, std::nullopt, std::nullopt});
    } catch (...) {
        // Platform callbacks never let observers escape into an operation.
    }
}

OperationResult unsupported_operation(
    const std::vector<std::filesystem::path> &items,
    const OperationControl &control)
{
    OperationResult result;
    result.total = items.size();
    publish_progress(control, result.total, 0);
    if (control.stop.stop_requested()) {
        result.cancelled = true;
        return result;
    }
    result.failed = items.size();
    result.message = "Not implemented";
    publish_progress(control, result.total, result.failed,
                     items.empty() ? std::filesystem::path{} : items.back());
    return result;
}

} // namespace

std::optional<std::filesystem::path> pick_file(FilePickerKind,
    void *, std::string_view, const std::filesystem::path &, std::string &error)
{
    error = "bookmark.file_dialog_failed";
    return std::nullopt;
}

std::filesystem::path executable_path() { return std::filesystem::current_path() / "pbFiler"; }
bool open_new_window(const std::filesystem::path &, std::string &error)
{
    error = "Not implemented"; return false;
}
std::filesystem::path home_directory()
{
    if (const char *home = std::getenv("HOME")) return home;
    return std::filesystem::current_path();
}
std::filesystem::path user_data_directory()
{
    if (const char *home = std::getenv("HOME")) {
        return std::filesystem::path(home) / "Library/Application Support/pbFiler";
    }
    return std::filesystem::temp_directory_path() / "pbFiler";
}
std::vector<KnownLocation> known_locations()
{
    const auto home = home_directory();
    return {
        {"volumes", "sidebar.volumes", "desktop", std::filesystem::path("/Volumes")},
        {"home", "sidebar.home", "home", home},
        {"desktop", "sidebar.desktop", "desktop", home / "Desktop"},
        {"documents", "sidebar.documents", "document", home / "Documents"},
        {"downloads", "sidebar.downloads", "download", home / "Downloads"},
    };
}
std::vector<std::filesystem::path> filesystem_roots() { return {std::filesystem::path("/")}; }
std::vector<StorageVolume> storage_volumes()
{
    StorageVolume root{"/", std::filesystem::path("/"), {}, {}};
    std::error_code error;
    const auto space = std::filesystem::space(root.path, error);
    if (!error) {
        root.capacity = space.capacity;
        root.available = space.available;
    }
    return {std::move(root)};
}
std::vector<RemovableDrive> removable_drives() { return {}; }
bool show_system_folder_options(void *, std::string &error)
{ error = "System folder options are only available on Windows."; return false; }
bool read_system_folder_view_options(bool &, bool &, std::string &error)
{ error = "System folder options are only available on Windows."; return false; }
bool show_network_drive_dialog(void *, bool, std::string &error)
{ error = "Network drive dialogs are only available on Windows."; return false; }
bool safely_remove_drive(const std::filesystem::path &, void *, std::string &error)
{ error = "Safe hardware removal is only available on Windows."; return false; }
std::vector<NetworkShare> network_shares(
    const std::filesystem::path &, std::error_code &error)
{
    error = std::make_error_code(std::errc::operation_not_supported);
    return {};
}
bool is_network_authentication_error(const std::error_code &) { return false; }
bool is_network_mount_address(std::string_view) { return false; }
NetworkConnectionResult mount_network_address(std::string_view, void *)
{
    NetworkConnectionResult result;
    result.error = "Network mounting is not supported on this platform";
    return result;
}
bool can_authenticate_network_path(const std::filesystem::path &) { return false; }
NetworkConnectionResult authenticate_network_path(
    const std::filesystem::path &, void *)
{
    NetworkConnectionResult result;
    result.error = "Network authentication is not supported on this platform";
    return result;
}
std::size_t physical_core_count()
{
#ifdef __APPLE__
    std::uint32_t count = 0;
    std::size_t size = sizeof(count);
    if (sysctlbyname("hw.physicalcpu", &count, &size, nullptr, 0) == 0 && count > 0) {
        return count;
    }
#endif
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}
bool atomic_replace(const std::filesystem::path &temporary,
                    const std::filesystem::path &target, std::string &error)
{
    std::error_code ec;
    std::filesystem::rename(temporary, target, ec);
    error = ec.message();
    return !ec;
}
bool open_item(const std::filesystem::path &, std::string &error) { error = "Not implemented"; return false; }
bool open_in_browser(const std::filesystem::path &document, std::string &error)
{
    return open_item(document, error);
}

bool launch_item(const std::filesystem::path &target, std::string_view, bool,
                 std::string &error) { return open_item(target, error); }
bool open_in_editor(const std::filesystem::path &target,
                    std::uint64_t, std::uint64_t,
                    std::string_view command_template, std::string &error)
{
    if (command_template.empty()) return open_item(target, error);
    error = "Custom editor commands are not implemented on this platform";
    return false;
}
bool reveal_item(const std::filesystem::path &, std::string &error) { error = "Not implemented"; return false; }
bool show_properties(const std::vector<std::filesystem::path> &, std::string &error) { error = "Not implemented"; return false; }
bool show_shell_context_menu(const std::vector<std::filesystem::path> &, bool, std::string &error, FileContextAction *action, FileContextCommands *) { error = "Not implemented"; return false; }
bool show_folder_background_context_menu(const std::filesystem::path &, bool, FolderBackgroundAction &action, std::string &error, FileHistory *) { action = FolderBackgroundAction::None; error = "Not implemented"; return false; }
bool invoke_file_manager_history(const std::filesystem::path &, bool,
                                 std::string &error) { error.clear(); return false; }
int show_popup_menu(void *, const std::vector<PopupMenuItem> &) noexcept { return -1; }
bool set_file_clipboard(const std::vector<std::filesystem::path> &, ClipboardAction, std::string &error) { error = "Not implemented"; return false; }
std::vector<std::filesystem::path> get_file_clipboard(ClipboardAction &, std::string &error) { error = "Not implemented"; return {}; }
OperationResult shell_copy_or_move(const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination, ClipboardAction action,
    CollisionPolicy collisions)
{
    return shell_copy_or_move(sources, destination, action, collisions, {});
}
OperationResult shell_copy_or_move(const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &, ClipboardAction, CollisionPolicy,
    const OperationControl &control)
{
    return unsupported_operation(sources, control);
}
OperationResult create_file_links(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &,
    const OperationControl &control)
{
    return unsupported_operation(sources, control);
}
OperationResult move_to_trash(const std::vector<std::filesystem::path> &targets)
{
    return move_to_trash(targets, {});
}
OperationResult move_to_trash(const std::vector<std::filesystem::path> &targets,
                              const OperationControl &control)
{
    return unsupported_operation(targets, control);
}
bool system_uses_dark_theme() { return false; }
bool is_default_filer() { return false; }
void set_default_filer(bool, DefaultFilerCallback completion)
{
    completion(false, "unsupported on this platform");
}
void apply_native_window_theme(void *, bool) noexcept {}

} // namespace pbfiler::platform
