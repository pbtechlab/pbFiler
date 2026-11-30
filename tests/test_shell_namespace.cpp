#include "core/path.h"
#include "core/scan_worker.h"
#include "core/settings.h"
#include "core/thumbnail_worker.h"
#include "model/pane_model.h"
#include "platform/platform_actions.h"
#include "platform/win/shell_namespace.h"
#include "platform/win/background_menu.h"
#include <wrl/client.h>
#include "platform/thumbnail_provider.h"
#include <condition_variable>
#include <algorithm>
#include <array>
#include <iostream>
#include <mutex>
#include <stdexcept>

using namespace pbfiler;
namespace {
void check(bool value, const char *message)
{
    if (!value) throw std::runtime_error(message);
}
std::vector<FileEntry> scan(const std::filesystem::path &target)
{
    ScanWorker worker;
    std::mutex mutex;
    std::condition_variable done;
    bool finished = false;
    std::vector<FileEntry> entries;
    std::string error;
    ScanOptions options;
    options.batch_size = 3;
    worker.scan(target, options,
        [&](std::uint64_t, std::vector<FileEntry> batch) {
            std::lock_guard lock(mutex);
            for (auto &entry : batch) entries.push_back(std::move(entry));
        },
        [&](std::uint64_t, std::string message) {
            std::lock_guard lock(mutex);
            error = std::move(message); finished = true; done.notify_one();
        });
    std::unique_lock lock(mutex);
    check(done.wait_for(lock, std::chrono::seconds(10), [&] { return finished; }), "asynchronous Shell scan completed");
    check(error.empty(), "Shell scan reports no error");
    return entries;
}
void test_shell_locations()
{
    const auto computer = path::normalize(L"shell:MyComputerFolder");
    const auto panel = path::normalize(L"shell:ControlPanelFolder");
    check(path::is_shell_namespace(computer) && path::is_shell_namespace(panel), "recognized namespace paths");
    check(!path::is_shell_namespace(L"C:\\shell-folder"), "ordinary filesystem path stays ordinary");
    check(path::equivalent_lexical(computer, L"SHELL:MYCOMPUTERFOLDER"), "Shell aliases are normalized case-insensitively");
    check(computer.native().starts_with(L"::{") && !computer.is_absolute(), "Shell identifier is not made into a filesystem path");
    check(platform::shell_namespace_is_folder(computer) && platform::shell_namespace_is_folder(panel), "virtual roots are browsable");
    const auto recycle = path::normalize(L"shell:RecycleBinFolder");
    check(recycle == std::filesystem::path(L"::{645FF040-5081-101B-9F08-00AA002F954E}"),
          "Recycle Bin alias was not canonicalized");
    check(platform::shell_namespace_is_folder(recycle) && !platform::shell_namespace_name(recycle).empty(),
          "Recycle Bin is not browsable");
    (void)scan(recycle);
    check(!platform::shell_namespace_name(computer).empty() && !platform::shell_namespace_name(panel).empty(), "localized Shell folder names");
    const auto locations = platform::known_locations();
    for (const auto &target : {computer, panel}) {
        check(std::any_of(locations.begin(), locations.end(), [&](const auto &entry) {
            return path::equivalent_lexical(entry.path, target);
        }), "virtual root is a sidebar location");
    }
    auto drives = scan(computer);
    check(!drives.empty(), "This PC lists drives");
    check(std::any_of(drives.begin(), drives.end(), [](const auto &entry) {
        return entry.directory && entry.path.is_absolute();
    }), "drive entries retain real paths for folder navigation and drops");
    check(std::any_of(drives.begin(), drives.end(), [](const auto &entry) {
        return entry.volume && entry.volume_capacity && entry.volume_available
            && *entry.volume_available <= *entry.volume_capacity;
    }), "This PC drive rows include valid capacity metadata");
    auto applets = scan(panel);
    check(!applets.empty(), "Control Panel lists native applets");
    bool found_applet = false;
    for (const auto &entry : applets) {
        check(entry.shell_item && !entry.name.empty(), "Shell entry has a display name and metadata flag");
        check(!entry.name.starts_with("::{"), "orphaned Shell registrations do not expose internal IDs");
        if (path::is_shell_namespace(entry.path) && !entry.directory) {
            found_applet = true;
            check(!platform::shell_namespace_is_folder(entry.path), "applet activation invokes its native command instead of scanning");
            check(path::is_shell_namespace(platform::shell_namespace_parent(entry.path)), "applet parent remains in the Shell namespace");
        }
    }
    check(found_applet, "Control Panel contains actionable native items");
    const auto icon_item = std::find_if(applets.begin(), applets.end(), [](const auto &entry) {
        return path::is_shell_namespace(entry.path) && !entry.name.starts_with("::{");
    });
    check(icon_item != applets.end(), "Control Panel has an icon source");
    {
        ThumbnailWorker icons(platform::load_thumbnail);
        std::mutex icon_mutex;
        std::condition_variable icon_ready;
        bool complete = false, valid = false;
        icons.request(icons.begin_generation(), {icon_item->path, {32, 32}},
            [&](ThumbnailResult result) {
                std::lock_guard lock(icon_mutex);
                valid = result.pixels && result.pixels->valid();
                complete = true;
                icon_ready.notify_one();
            });
        std::unique_lock lock(icon_mutex);
        check(icon_ready.wait_for(lock, std::chrono::seconds(10), [&] { return complete; }), "Shell icon request completes");
        check(valid, "virtual item icon bypasses filesystem metadata checks");
    }
    TabState tab;
    tab.navigate(computer); tab.navigate(panel);
    check(tab.back() && path::equivalent_lexical(tab.directory, computer), "virtual tab back history");
    check(tab.forward() && path::equivalent_lexical(tab.directory, panel), "virtual tab forward history");
    std::array<PaneModel, 2> panes{PaneModel{0}, PaneModel{1}};
    panes[1].new_tab(computer);
    check(find_folder_tab(panes, 0, L"shell:MyComputerFolder").has_value(), "duplicate tab reuse recognizes namespace aliases");
    std::string error;
    std::size_t callbacks = 0;
    platform::enumerate_shell_folder(panel, true, [&](FileEntry) { ++callbacks; return false; }, error);
    check(callbacks == 1 && error.empty(), "Shell enumeration honors cancellation");
    platform::enumerate_shell_folder(L"::{00000000-0000-0000-0000-000000000000}", true,
        [](FileEntry) { return true; }, error);
    check(!error.empty(), "invalid Shell identifiers report an error");
}

void test_background_new_commands()
{
    check(SUCCEEDED(OleInitialize(nullptr)), "Shell New COM apartment");
    struct Apartment { ~Apartment() { OleUninitialize(); } } apartment;
    const auto folder = path::normalize(std::filesystem::temp_directory_path()
        / ("pbfiler-new-menu-" + std::to_string(GetCurrentProcessId())));
    std::filesystem::create_directory(folder);
    struct Fixture {
        std::filesystem::path path;
        HWND owner = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP,
            0, 0, 100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        HMENU menu = CreatePopupMenu();
        ~Fixture() { if (menu) DestroyMenu(menu); if (owner) DestroyWindow(owner);
            std::error_code error; std::filesystem::remove(path, error); }
    } fixture{folder};
    PIDLIST_ABSOLUTE id = nullptr;
    check(SUCCEEDED(SHParseDisplayName(folder.c_str(), nullptr, &id, 0, nullptr)), "Shell New folder PIDL");
    Microsoft::WRL::ComPtr<IShellFolder> shell;
    const auto bound = SHBindToObject(nullptr, id, nullptr, IID_PPV_ARGS(&shell));
    CoTaskMemFree(id);
    check(SUCCEEDED(bound), "Shell New folder object");
    Microsoft::WRL::ComPtr<IContextMenu> context;
    check(SUCCEEDED(shell->CreateViewObject(fixture.owner, IID_PPV_ARGS(&context))), "Shell background context");
    constexpr UINT first = 73;
    check(SUCCEEDED(context->QueryContextMenu(fixture.menu, 0, first, 0x7fff,
        CMF_NORMAL | CMF_EXPLORE | CMF_CANRENAME)), "Shell New menu population");
    Microsoft::WRL::ComPtr<IContextMenu3> extended;
    Microsoft::WRL::ComPtr<IContextMenu2> legacy;
    context.As(&extended); context.As(&legacy);
    bool found_folder = false;
    for (int i = 0; i < GetMenuItemCount(fixture.menu); ++i) {
        const auto submenu = GetSubMenu(fixture.menu, i);
        if (!submenu) continue;
        LRESULT result = 0;
        if (extended) extended->HandleMenuMsg2(WM_INITMENUPOPUP,
            reinterpret_cast<WPARAM>(submenu), MAKELPARAM(i, FALSE), &result);
        else if (legacy) legacy->HandleMenuMsg(WM_INITMENUPOPUP,
            reinterpret_cast<WPARAM>(submenu), MAKELPARAM(i, FALSE));
        for (int j = 0; j < GetMenuItemCount(submenu); ++j) {
            const auto command = GetMenuItemID(submenu, j);
            if (command < first || command > 0x7fff) continue;
            wchar_t verb[256]{};
            if (FAILED(context->GetCommandString(command - first, GCS_VERBW,
                nullptr, reinterpret_cast<char *>(verb), std::size(verb)))) continue;
            const auto action = platform::background_creation_action(context.Get(), command - first);
            if (_wcsicmp(verb, L"NewFolder") == 0) {
                found_folder = true;
                check(action == platform::FolderBackgroundAction::NewFolder,
                      "native New Folder bypasses the application's creation and rename action");
            } else if (_wcsicmp(verb, L".txt") == 0) {
                check(action == platform::FolderBackgroundAction::NewTextFile,
                      "native New Text Document bypasses inline creation");
            } else check(action == platform::FolderBackgroundAction::None,
                         "unrelated Shell New extension was intercepted");
        }
    }
    check(found_folder, "native Shell New Folder command missing");
    check(std::filesystem::is_empty(folder), "menu classification unexpectedly created an item");
}

void test_background_paste_command()
{
    for (const bool japanese : {false, true}) {
        for (const bool enabled : {false, true}) {
            const auto menu = CreatePopupMenu();
            check(menu != nullptr, "background paste menu allocation");
            const bool added = platform::append_background_paste_command(menu, enabled, japanese);
            const auto state = GetMenuState(menu, platform::background_paste_command, MF_BYCOMMAND);
            wchar_t label[128]{};
            GetMenuStringW(menu, platform::background_paste_command, label, std::size(label), MF_BYCOMMAND);
            const bool one_command = GetMenuItemCount(menu) == 1;
            DestroyMenu(menu);
            check(added && one_command && state != UINT(-1),
                  "Paste must exist even when the Shell supplies no background commands");
            check(((state & (MF_DISABLED | MF_GRAYED)) == 0) == enabled,
                  "Paste availability must match a supported file clipboard and destination");
            check(std::wstring(label).find(L"Ctrl+V") != std::wstring::npos,
                  "background Paste shortcut label missing");
        }
    }
}
}
int main()
{
    try {
        test_shell_locations();
        test_background_new_commands();
        test_background_paste_command();
        std::cout << "Shell namespace scans and navigation passed without native UI or input\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n'; return 1;
    }
}
