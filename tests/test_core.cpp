#include "core/i18n.h"
#include "core/key_bindings.h"
#include "core/bundled_icon_catalog.h"
#include "core/path.h"
#include "core/settings.h"
#include "core/theme.h"
#include "model/file_list_model.h"
#include "model/pane_model.h"
#include "ops/file_ops.h"
#include "platform/platform_actions.h"

#include <chrono>
#include <array>
#include <cstdlib>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

namespace {

void check(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void test_paths()
{
    const auto trailing = pbfiler::path::from_utf8("C:/Example/Child/");
    check(pbfiler::path::parent_or_self(trailing) == pbfiler::path::normalize("C:/Example"),
        "up from a trailing separator stayed in the same directory");
    const auto directory = pbfiler::path::normalize(trailing);
    const auto watched = pbfiler::path::directory_key(directory);
    check(pbfiler::path::equivalent_lexical((directory / "extracted.txt").parent_path(), watched),
          "direct folder notifications with a trailing separator became subtree changes");
    check((directory / "folder" / "nested.txt").lexically_relative(watched) == std::filesystem::path("folder/nested.txt"),
          "nested notifications lost their parent");
    check(pbfiler::path::display_name(trailing) == "Child", "trailing separator hid the tab name");
#if defined(_WIN32)
    check(pbfiler::path::directory_key("C:/") == pbfiler::path::normalize("C:/"), "watch lost drive root");
    check(pbfiler::path::directory_key(LR"(\\server\share\)") == pbfiler::path::normalize(LR"(\\server\share)"),
          "watch did not normalize a UNC share");
    check(pbfiler::path::parent_or_self("C:/") == pbfiler::path::normalize("C:/"),
        "drive root changed when trimming a separator");
    check(pbfiler::path::parent_or_self(LR"(\\server\share\Child\)")
        == pbfiler::path::normalize(LR"(\\server\share)"), "UNC folder parent was not resolved");
#endif
    const auto base = pbfiler::path::normalize(std::filesystem::path("C:/Temp/Folder"));
    check(pbfiler::path::is_same_or_descendant(base / "child" / "file.txt", base),
          "descendant path was not recognized");
    check(!pbfiler::path::is_same_or_descendant(base.parent_path() / "Folder2", base),
          "prefix-only sibling was treated as a descendant");
#if defined(_WIN32)
    check(pbfiler::path::is_unc_server_root(std::filesystem::path(LR"(\\server)")),
          "UNC server root was not recognized");
    check(pbfiler::path::is_unc_server_root(std::filesystem::path(LR"(\\server\)")),
          "UNC server root with trailing separator was not recognized");
    check(!pbfiler::path::is_unc_server_root(std::filesystem::path(LR"(\\server\share)")),
          "UNC share was mistaken for a server root");
    check(pbfiler::platform::is_network_mount_address("smb://server/share"),
          "SMB URL was not recognized as a network mount address");
    check(pbfiler::platform::can_authenticate_network_path(
              std::filesystem::path(LR"(\\server\share\folder)")),
          "UNC share path was not recognized as natively authenticatable");
    check(!pbfiler::platform::can_authenticate_network_path("C:/local"),
          "local path was mistaken for a network authentication target");
    check(pbfiler::platform::is_network_authentication_error(std::make_error_code(std::errc::permission_denied))
          && !pbfiler::platform::is_network_authentication_error(std::make_error_code(std::errc::no_such_file_or_directory))
          && !pbfiler::platform::is_network_authentication_error(std::make_error_code(std::errc::network_unreachable)),
          "non-authentication network failure would prompt for credentials");
#endif
#if defined(__APPLE__)
    check(pbfiler::path::equivalent_lexical("/tmp/フォルダー/é.txt", "/tmp/フォルダー/é.txt"),
          "macOS composed/decomposed paths were treated as different files");
    check(pbfiler::path::is_same_or_descendant("/tmp/フォルダー/child", "/tmp/フォルダー"),
          "macOS decomposed parent path was not recognized");
    check(pbfiler::platform::is_network_mount_address("smb://server/share")
          && pbfiler::platform::is_network_mount_address(R"(\\server\share)")
          && !pbfiler::platform::is_network_mount_address("https://example.invalid"),
          "macOS network mount address recognition failed");
#endif
    const std::u8string encoded = u8"日本語-😀.txt";
    const std::string utf8(reinterpret_cast<const char *>(encoded.data()), encoded.size());
    check(pbfiler::path::to_utf8(pbfiler::path::from_utf8(utf8)) == utf8,
          "UTF-8 path round-trip failed");
}

void test_network_platform()
{
#if defined(_WIN32)
    bool show_hidden_files = false;
    bool show_file_extensions = false;
    std::string system_error;
    check(pbfiler::platform::read_system_folder_view_options(
              show_hidden_files, show_file_extensions, system_error)
          && system_error.empty(),
          "Explorer folder-view settings could not be read");
    for (const auto &drive : pbfiler::platform::removable_drives()) {
        check(!drive.label.empty() && drive.path.has_root_name()
              && drive.path.has_root_directory(),
              "removable-drive menu entry is malformed");
    }
    check(!pbfiler::platform::safely_remove_drive({}, nullptr, system_error)
          && !system_error.empty(),
          "safe removal accepted an empty drive path");
#endif
    const char *address = std::getenv("PBFILER_TEST_NETWORK_ADDRESS");
    if (!address || !*address) return;
    const auto result = pbfiler::platform::mount_network_address(address, nullptr);
    check(result.state == pbfiler::platform::NetworkConnectionState::Connected
          && !result.locations.empty(),
          "native network mount did not return a mounted location");
    for (const auto &location : result.locations) {
        std::error_code error;
        check(std::filesystem::is_directory(location, error) && !error,
              "native network mount returned an inaccessible location");
    }
}

void test_filter_and_sort()
{
    check(pbfiler::FileListModel::matches_filter("report-final.txt", "report !draft *.txt"),
          "AND/exclusion/wildcard filter failed");
    check(!pbfiler::FileListModel::matches_filter("report-draft.txt", "report !draft"),
          "excluded term was accepted");
    pbfiler::FileListModel model;
    pbfiler::FileEntry folder;
    folder.name = "z-folder";
    folder.path = "z-folder";
    folder.directory = true;
    pbfiler::FileEntry file;
    file.name = "a-file.txt";
    file.path = "a-file.txt";
    model.set_entries({file, folder});
    model.set_sort(pbfiler::SortColumn::Name, false);
    check(model.visible_entry(0)->directory, "descending sort moved folders below files");
    model.select_only(1);
    model.set_sort(pbfiler::SortColumn::Name, true);
    check(model.selected_count() == 1, "selection was not restored by path");
    pbfiler::FileEntry second_file;
    second_file.name = "b-file.txt";
    second_file.path = "b-file.txt";
    model.set_entries({file, second_file, folder});
    model.select_interval(0, 1, false);
    check(model.selected_count() == 2,
          "rubber-band interval did not select both items");
    model.select_interval(2, 2, true);
    check(model.selected_count() == 3,
          "additive rubber-band selection discarded existing items");
    model.begin_marquee_selection(false);
    model.update_marquee_selection(0, true);
    model.update_marquee_selection(2, true);
    check(model.selected_count() == 2 && !model.is_selected(1),
          "name hits incorrectly selected the row between them");
    model.update_marquee_selection(0, false);
    check(model.selected_count() == 1 && model.is_selected(2),
          "shrinking a marquee retained a name outside the rectangle");
    model.end_marquee_selection();
    model.update_marquee_selection(2, false);
    check(model.is_selected(2), "ending a marquee cleared the final selection");
    model.begin_marquee_selection(true);
    model.update_marquee_selection(0, true);
    model.update_marquee_selection(0, false);
    model.update_marquee_selection(2, false);
    check(model.selected_count() == 1 && model.is_selected(2),
          "Ctrl marquee did not preserve only the original selection after shrinking");
    model.end_marquee_selection();
    pbfiler::FileEntry hidden = file;
    hidden.name = ".hidden.txt";
    hidden.path = ".hidden.txt";
    hidden.hidden = true;
    model.set_entries({file, hidden, folder});
    model.select_all();
    model.set_display_options(false, false);
    check(model.visible_count() == 2 && model.selected_count() == 2,
          "hidden selected entries remained available to file operations");
    check(model.visible_entry(0)->name == file.name,
          "folders-first option could not be disabled");
    model.append_entries({hidden});
    check(model.visible_count() == 2, "streamed hidden entries bypassed display options");
    model.set_display_options(true, true);
    check(model.visible_count() == 4 && model.visible_entry(0)->directory,
          "display options did not restore hidden entries and folders-first order");

    pbfiler::FileEntry cloud_drive;
#if defined(_WIN32)
    cloud_drive.name = "pCloud Drive (P:)";
    cloud_drive.path = "P:/";
    cloud_drive.directory = cloud_drive.volume = true;
    pbfiler::FileEntry system_drive;
    system_drive.name = "Windows (C:)";
    system_drive.path = "C:/";
#else
    cloud_drive.name = "Remote share";
    cloud_drive.path = "/Volumes/share";
    cloud_drive.directory = cloud_drive.volume = true;
    pbfiler::FileEntry system_drive;
    system_drive.name = "Macintosh HD";
    system_drive.path = "/";
#endif
    system_drive.directory = system_drive.volume = true;
    model.set_entries({cloud_drive, system_drive});
    check(model.visible_entry(0)->path == system_drive.path
          && model.visible_entry(1)->path == cloud_drive.path,
          "volume overview did not use platform volume ordering");
}

void test_name_sort_and_live_order()
{
    const auto entry = [](std::string name, bool folder = false) {
        pbfiler::FileEntry item; item.path = name; item.name = name;
        item.directory = folder; item.size = folder ? 0 : 17; return item;
    };
    pbfiler::FileListModel model;
    model.set_entries({entry("AAA_11"), entry("AAA_2"), entry("AAA_1")});
    check(model.visible_entry(1)->name == "AAA_11", "default text order changed");
    model.set_natural_sort(true);
    check(model.visible_entry(1)->name == "AAA_2", "natural order failed");
    model.set_sort(pbfiler::SortColumn::Name, false);
    check(model.visible_entry(0)->name == "AAA_11", "descending natural order failed");
    model.set_entries({entry("x999999999999999999999999"), entry("x1000000000000000000000000"), entry("x2"), entry("x02"), entry("x0"), entry("x00")});
    model.set_sort(pbfiler::SortColumn::Name, true);
    check(model.visible_entry(0)->name == "x0" && model.visible_entry(1)->name == "x00"
        && model.visible_entry(2)->name == "x02" && model.visible_entry(3)->name == "x2"
        && model.visible_entry(5)->name == "x1000000000000000000000000", "long/zero-padded digit comparison failed");
    model.set_entries({entry("B"), entry("D")});
    model.select_only(1);
    model.apply_changes({entry("A"), entry("C", true)}, {}, true);
    check(model.visible_entry(0)->name == "B" && model.visible_entry(2)->name == "A"
        && model.visible_entry(3)->directory, "new items were sorted ahead of existing rows");
    check(model.selected_count() == 1 && model.selected_bytes() == 17
        && model.visible_entry(model.focus_row())->name == "D", "live update lost focus/selection/size");
    model.set_filter("!B !A");
    model.apply_changes({entry("C", true)}, {}, true);
    model.set_filter("");
    check(model.visible_entry(0)->name == "B" && model.visible_entry(2)->name == "A"
        && model.visible_entry(3)->name == "C", "metadata update under a filter changed the full arrival order");
    auto modified = entry("B"); modified.size = 32;
    model.apply_changes({modified, entry("A")}, {std::filesystem::path("D")}, true);
    check(model.visible_count() == 3 && model.visible_entry(1)->name == "A"
        && model.selected_count() == 0 && model.selected_bytes() == 0, "remove/modify duplicated rows or retained selection");
    model.set_filter("!B");
    check(model.visible_entry(0)->name == "A" && model.visible_entry(1)->name == "C", "filter reordered appended items");
    model.set_filter("");
    model.replace_snapshot({entry("C", true), entry("A"), modified, entry("AA")}, true);
    check(model.visible_entry(0)->name == "B" && model.visible_entry(3)->name == "AA", "overflow rescan reordered appended items");
    model.rename_entry("B", entry("Z"), true);
    check(model.visible_entry(0)->name == "Z", "rename moved an existing row to the bottom");
    model.set_sort(pbfiler::SortColumn::Name, true);
    check(model.visible_entry(0)->directory && model.visible_entry(1)->name == "A", "column sort did not reset append ordering");
    model.apply_changes({entry("0")}, {}, false);
    check(model.visible_entry(1)->name == "0", "automatic placement failed");
    model.select_all(); model.set_entries({entry("only")});
    check(model.visible_count() == 1, "smaller replacement reused invalid focus indices");
}

void test_total_size_sort()
{
    pbfiler::FileEntry small, large, pending, file;
    small.name = "small"; small.path = "small"; small.directory = true;
    large.name = "large"; large.path = "large"; large.directory = true;
    pending.name = "pending"; pending.path = "pending"; pending.directory = true;
    file.name = "file"; file.path = "file"; file.size = 42;
    pbfiler::FileListModel model;
    model.set_entries({large, pending, file, small});
    model.select_only(0);
    const auto selected = model.selected_paths();
    const auto focused = model.visible_entry(model.focus_row())->path;
    check(model.set_directory_size(0, 8192, true)
          && model.set_directory_size(3, 1024, false), "total sizes were not applied");
    check(!model.set_directory_size(2, 1, true)
          && !model.set_directory_size(99, 1, true), "invalid total size update accepted");
    model.set_sort(pbfiler::SortColumn::SizeAll, true);
    check(model.visible_entry(0)->name == "small"
          && model.visible_entry(1)->name == "large"
          && model.visible_entry(2)->name == "pending"
          && !model.visible_entry(3)->directory, "ascending total size sort failed");
    check(model.selected_paths() == selected
          && model.visible_entry(model.focus_row())->path == focused,
          "total size update changed selection or focus");
    check(model.visible_row_for_entry(0) == 1
          && model.visible_row_for_entry(3) == 0, "entry-to-row lookup is stale after sort");
    check(pbfiler::format_total_size(*model.visible_entry(0)) == "≥ 1.0 KB"
          && pbfiler::format_total_size(*model.visible_entry(2)) == "…"
          && pbfiler::format_total_size(*model.visible_entry(3)) == "42 B",
          "partial, pending, or regular-file size display failed");
    model.set_sort(pbfiler::SortColumn::SizeAll, false);
    check(model.visible_entry(0)->name == "large"
          && model.visible_entry(2)->name == "pending", "descending total size sort failed");
    model.set_sort(pbfiler::SortColumn::Size, true);
    check(model.visible_entry(0)->name == "large",
          "file-only size sort used the cached folder totals");
    model.set_filter("small");
    check(model.visible_row_for_entry(0) == -1
          && model.visible_row_for_entry(3) == 0, "entry-to-row lookup is stale after filter");
    model.clear_directory_sizes();
    check(!model.visible_entry(0)->directory_size, "cached totals were not invalidated");
}

void test_history()
{
    pbfiler::TabState tab;
    tab.navigate("C:/one");
    tab.navigate("C:/two");
    tab.navigate("C:/three");
    check(tab.back() && tab.back(), "back history failed");
    tab.navigate("C:/branch");
    check(!tab.can_forward(), "forward history was not truncated after branching");

    pbfiler::PaneModel pane;
    const auto first_id = pane.new_tab("C:/one").id;
    pane.new_tab("C:/two");
    pane.new_tab("C:/three");
    check(pane.move_tab(2, 0), "tab reorder failed");
    check(pane.toggle_pin(0), "tab pin failed");
    check(pane.tabs().front().pinned, "pinned tab was not kept at the front");
    check(!pane.close_tab(0), "pinned tab was closed without unpinning");
    check(pane.activate_id(first_id), "tab identity was lost during reorder");
}

void test_directory_view_history()
{
    using namespace pbfiler;
    const auto root = path::normalize(std::filesystem::temp_directory_path() / "folder-history");
    const auto entries = [&](const char *folder) {
        std::vector<FileEntry> result;
        for (const char *name : {"a", "b", "c", "d"}) {
            FileEntry entry;
            entry.name = name;
            entry.path = root / folder / name;
            result.push_back(std::move(entry));
        }
        return result;
    };
    TabState tab;
    const auto load = [&](const char *folder) {
        tab.files.clear_entries();
        tab.files.append_entries(entries(folder));
        tab.files.finalize_entries();
        if (tab.pending_directory_view) {
            const auto view = *tab.pending_directory_view;
            tab.files.restore_selection_state(view.selection);
            tab.scroll_x = view.scroll_x; tab.scroll_y = view.scroll_y;
            tab.pending_directory_view.reset();
        }
        tab.loading = false;
    };
    tab.navigate(root / "one"); load("one");
    tab.files.select_only(1); tab.files.toggle_selection(3);
    tab.scroll_x = -70; tab.scroll_y = -140;
    const auto selected = tab.files.selected_paths();
    tab.navigate(root / "two"); load("two");
    tab.files.select_only(2); tab.scroll_y = -90;
    check(tab.back(), "folder view back failed"); load("one");
    check(tab.files.selected_paths() == selected && tab.files.focus_row() == 3,
          "back lost selection or focus identity");
    check(tab.scroll_x == -70 && tab.scroll_y == -140, "back lost viewport");
    tab.files.select_range(2);
    check(tab.files.selected_count() == 2, "restored shift anchor was lost");
    check(tab.forward(), "folder view forward failed"); load("two");
    check(tab.files.focus_row() == 2 && tab.files.selected_count() == 1 && tab.scroll_y == -90,
          "forward lost its independent folder view");
    tab.navigate(root / "one"); load("one");
    check(tab.files.focus_row() == 2 && tab.scroll_y == -140,
          "direct revisit did not restore the latest folder view");
    const auto state = tab.files.selection_state();
    tab.files.set_entries({});
    tab.files.restore_selection_state(state);
    check(tab.files.focus_row() == -1 && tab.files.selected_count() == 0,
          "removed history entries restored invalid selection");
}

void test_folder_tab_lookup()
{
    std::array<pbfiler::PaneModel, 2> panes{pbfiler::PaneModel(0), pbfiler::PaneModel(1)};
    auto &original = panes[0].new_tab("C:/Folders/One");
    const auto original_id = original.id;
    original.filter = "*.txt";
    original.pinned = true;
    const auto history = original.history;
    panes[0].new_tab("C:/Folders/Two");
    panes[1].new_tab("C:/Folders/Three");
    auto found = pbfiler::find_folder_tab(panes, 1, "C:/Folders/One/child/..");
    check(found && found->first == 0 && found->second == 0,
          "folder open did not find an existing tab in another pane");
    check(panes[0].tabs()[0].id == original_id && panes[0].tabs()[0].filter == "*.txt"
          && panes[0].tabs()[0].pinned && panes[0].tabs()[0].history == history
          && panes[0].active_index() == 1,
          "folder lookup modified the existing tab or active selection");
    check(!pbfiler::find_folder_tab(panes, 0, "C:/Folders/Missing"), "unknown folder matched");
    check(!pbfiler::find_folder_tab(panes, 0, {}), "empty folder matched");
    check(!pbfiler::find_folder_tab(std::span<const pbfiler::PaneModel>(panes).first(1), 0,
                                   "C:/Folders/Three"), "hidden pane matched");
    panes[1].new_tab("C:/Folders/One");
    found = pbfiler::find_folder_tab(panes, 1, "C:/Folders/One");
    check(found && found->first == 1 && found->second == 1, "requesting pane was not preferred");
    panes[1].new_tab("C:/Folders/One");
    found = pbfiler::find_folder_tab(panes, 1, "C:/Folders/One");
    check(found && found->second == 2, "active matching tab was not preferred");
    panes[1].tabs()[2].search_mode = true;
    panes[1].tabs()[1].grep_mode = true;
    found = pbfiler::find_folder_tab(panes, 1, "C:/Folders/One");
    check(found && found->first == 0, "search or grep result reused as a folder tab");
#if defined(_WIN32)
    found = pbfiler::find_folder_tab(panes, 1, "c:/folders/ONE/");
    check(found && found->first == 0, "folder case or trailing separator prevented reuse");
#endif
    panes[0].new_tab("C:/");
    check(pbfiler::find_folder_tab(panes, 0, "C:/.").has_value(), "drive root did not match");
    const auto japanese = pbfiler::path::from_utf8("C:/Folders/日本語の資料");
    panes[0].new_tab(japanese);
    check(pbfiler::find_folder_tab(panes, 1, japanese / "sub" / "..").has_value(),
          "Japanese folder path did not match");
    while (!panes[0].full()) panes[0].new_tab("C:/Folders/Other");
    found = pbfiler::find_folder_tab(panes, 0, "C:/Folders/One");
    check(found && found->first == 0 && found->second == 0, "tab limit prevented reuse");
}

void test_tab_detach()
{
    pbfiler::PaneModel pane;
    const auto first = pane.new_tab("C:/one").id;
    const auto second = pane.new_tab("C:/two").id;
    const auto third = pane.new_tab("C:/three").id;
    check(pane.activate_id(second), "activate detach fixture");
    pane.tabs()[0].pinned = true;
    check(pane.detach_tab(0), "pinned tab transfer rejected");
    check(pane.tabs().size() == 2 && pane.active_tab()->id == second,
        "non-active tab transfer changed the active tab");
    check(!pane.activate_id(first), "transferred tab remains in source pane");
    check(pane.detach_tab(0) && pane.active_tab()->id == third,
        "active tab transfer failed to select the remaining tab");
    check(!pane.close_tab(0), "ordinary close removed the last tab");
    check(pane.detach_tab(0) && pane.tabs().empty() && !pane.active_tab(),
        "last tab transfer must leave no source tab");
    check(!pane.detach_tab(0), "invalid transfer accepted");
    pane.new_tab("C:/replacement");
    check(pane.active_tab() && pane.active_index() == 0,
        "empty split pane cannot receive its replacement tab");
}

void test_settings()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = std::filesystem::temp_directory_path()
        / ("pbfiler-test-" + std::to_string(stamp));
    const auto preferred = root / "portable";
    const auto fallback = root / "fallback";
    std::filesystem::create_directories(preferred);
    pbfiler::SettingsStore store(preferred, fallback);
    pbfiler::Settings settings;
    check(settings.show_splash_screen, "splash screen must default to on");
    check(!settings.check_updates_on_startup, "update checks must default to off");
    check(!settings.columns[3].visible && settings.columns[3].id == "size_all",
          "new profiles must opt in to recursive sizes");
    settings.show_splash_screen = false;
    settings.check_updates_on_startup = true;
    settings.local_folder_sizes = {0, "fast"};
    settings.network_folder_sizes = {300, "standard"};
    settings.font_size = 4;
    settings.ghost_opacity = 43;
    settings.scroll_speed = 175;
    settings.pane_count = 4;
    settings.bookmark_bar_visible = false;
    settings.drive_bar_visible = false;
    settings.show_hidden_files = false;
    settings.show_file_extensions = false;
    settings.folders_first = false;
    settings.theme = "dark";
    settings.renderer = "software";
    settings.tab_overflow_mode = "slide";
    settings.tab_width_mode = "content";
    settings.reverse_tab_buttons = true;
    settings.hide_tab_pin = true;
    settings.prevent_duplicate_tabs = true;
    settings.name_sort_mode = "natural";
    check(settings.reset_address_on_blur, "address reset should default on");
    settings.reset_address_on_blur = false;
    settings.new_item_position = "bottom";
    settings.editor_command = "editor --goto {file}:{line}:{column}";
    settings.panes = {{{{"C:/", "*.txt"}}, 0}};
    settings.panes.front().sidebar_width = 312;
    settings.key_bindings["file.rename"] = "Ctrl+M";
    settings.mouse_gestures["down"] = "file.search";
    settings.bookmarks.push_back({"Work", "", "group-work", "", "group"});
    settings.bookmarks.push_back({"Readme", "C:/README.md", "readme",
                                  "group-work", "item"});
    settings.bookmarks.back().icon = "C:/icons/readme.png";
    settings.bookmarks.back().arguments = "--preview";
    settings.bookmarks.back().run_as_administrator = true;
    settings.bookmarks.back().show_name = false;
    settings.bookmarks.push_back({"", "", "separator-1", "", "separator"});
    settings.columns = {{"name", true, 280}, {"modified", false, 164},
                        {"size", true, 96}, {"type", true, 120}};
    pbfiler::MacroMenuOverride configured;
    configured.path = "macro.js";
    configured.icon_path = "material:python";
    configured.shortcut = "Ctrl+Shift+F8";
    configured.gesture = "up,right";
    settings.macro_menu_overrides.push_back(configured);
    configured.path = "disabled.lua"; configured.shortcut = "";
    settings.macro_menu_overrides.push_back(configured);
    configured.path = "metadata.py"; configured.shortcut.reset();
    settings.macro_menu_overrides.push_back(configured);
    std::string error;
    check(store.save(settings, error), "settings save failed");
    auto loaded = store.load(error);
    check(!loaded.show_splash_screen, "disabled splash screen did not round-trip");
    check(loaded.check_updates_on_startup, "enabled update checks did not round-trip");
    check(loaded.local_folder_sizes == settings.local_folder_sizes
          && loaded.network_folder_sizes == settings.network_folder_sizes,
          "folder size scan options did not round-trip");
    check(loaded.macro_menu_overrides.size() == 3
        && loaded.macro_menu_overrides[0].shortcut == "Ctrl+Shift+F8"
        && loaded.macro_menu_overrides[0].gesture == "up,right"
        && loaded.macro_menu_overrides[0].icon_path == "material:python"
        && loaded.macro_menu_overrides[1].shortcut == ""
        && !loaded.macro_menu_overrides[2].shortcut,
        "macro bindings/icons or disabled-vs-metadata shortcut state did not round-trip");
    check(!loaded.reset_address_on_blur, "address blur setting did not round-trip");
    check(loaded.name_sort_mode == "natural" && loaded.new_item_position == "bottom", "sorting settings did not round-trip");
    check(loaded.font_size == 13.0f, "font size was not clamped to 13px");
    check(loaded.ghost_opacity == 43 && loaded.scroll_speed == 175,
          "ghost opacity or scroll speed did not round-trip");
    check(loaded.pane_count == 4 && loaded.theme == "dark"
          && loaded.renderer == "software"
          && loaded.tab_overflow_mode == "slide"
          && loaded.tab_width_mode == "content"
          && loaded.reverse_tab_buttons && loaded.hide_tab_pin
          && loaded.prevent_duplicate_tabs
          && loaded.editor_command == "editor --goto {file}:{line}:{column}",
          "settings round-trip failed");
    check(loaded.key_bindings.at("file.rename") == "Ctrl+M"
          && loaded.mouse_gestures.at("down") == "file.search",
          "input customizations did not round-trip");
    check(loaded.panes.front().sidebar_width == 312,
          "sidebar width did not round-trip");
    check(!loaded.bookmark_bar_visible && !loaded.drive_bar_visible
          && !loaded.show_hidden_files && !loaded.show_file_extensions && !loaded.folders_first,
          "bar visibility or folder options did not round-trip");
    check(loaded.bookmarks.size() == 3
          && loaded.bookmarks[0].kind == "group"
          && loaded.bookmarks[1].parent_id == "group-work"
          && loaded.bookmarks[1].icon == "C:/icons/readme.png"
          && loaded.bookmarks[1].arguments == "--preview"
          && loaded.bookmarks[1].run_as_administrator
          && !loaded.bookmarks[1].show_name && loaded.bookmarks[0].show_name
          && loaded.bookmarks[2].kind == "separator",
          "grouped bookmarks did not round-trip");
    check(loaded.columns.size() == 9
          && loaded.columns[0].id == "name" && loaded.columns[0].width == 280
          && loaded.columns[1].id == "modified" && !loaded.columns[1].visible
          && loaded.columns[2].id == "size",
          "column order, visibility, or width did not round-trip");
    const auto total_column = std::find_if(loaded.columns.begin(), loaded.columns.end(),
        [](const pbfiler::ColumnSettings &column) { return column.id == "size_all"; });
    check(total_column != loaded.columns.end() && !total_column->visible,
          "existing settings did not acquire the optional total size column");
    loaded.columns[static_cast<std::size_t>(total_column - loaded.columns.begin())].visible = true;
    check(store.save(loaded, error), "total size column save failed");
    const auto with_totals = store.load(error);
    check(std::any_of(with_totals.columns.begin(), with_totals.columns.end(),
        [](const pbfiler::ColumnSettings &column) {
            return column.id == "size_all" && column.visible;
        }), "total size column visibility was not persisted");

    for (const bool old_totals : {false, true}) {
        std::ofstream legacy(preferred / "settings.json");
        legacy << R"({"columns":[{"id":"size","width":177}],"showFolderSizesInSizeColumn":)"
               << (old_totals ? "true}" : "false}");
        legacy.close();
        const auto migrated = store.load(error);
        check(migrated.columns.front().id == (old_totals ? "size_all" : "size")
              && migrated.columns.front().width == 177 && migrated.columns.front().visible,
              "legacy size column migration lost its position, width or semantics");
        check(store.save(migrated, error) && store.load(error).columns.front().id == migrated.columns.front().id,
              "legacy size column was migrated twice");
    }

    settings.theme = "ocean";
    check(store.save(settings, error) && store.load(error).theme == "ocean",
          "Ocean theme selection did not persist");
    settings.prevent_duplicate_tabs = false;
    check(store.save(settings, error) && !store.load(error).prevent_duplicate_tabs,
          "disabling duplicate-tab prevention did not persist");

    {
        std::ofstream legacy(preferred / "settings.json", std::ios::trunc);
        legacy << "{\"bookmarks\":[{\"title\":\"Legacy\",\"path\":\"C:/\"}]}";
    }
    loaded = store.load(error);
    check(loaded.ghost_opacity == 85 && loaded.scroll_speed == 100,
          "legacy settings did not retain default interaction behavior");
    check(!loaded.check_updates_on_startup, "missing update setting should default to off");
    check(!loaded.prevent_duplicate_tabs, "legacy settings unexpectedly prevented duplicate tabs");
    check(!loaded.reverse_tab_buttons && !loaded.hide_tab_pin,
          "legacy settings changed tab button placement or visibility");
    check(loaded.bookmarks.size() == 1 && loaded.bookmarks.front().show_name,
          "legacy bookmark names should remain visible");
    for (const auto &[ghost, speed, expected_ghost, expected_speed] :
         {std::array{-10, 0, 0, 25}, std::array{150, 900, 100, 400}}) {
        {
            std::ofstream out(preferred / "settings.json", std::ios::trunc);
            out << "{\"ghostOpacity\":" << ghost << ",\"scrollSpeed\":" << speed << "}";
        }
        loaded = store.load(error);
        check(loaded.ghost_opacity == expected_ghost && loaded.scroll_speed == expected_speed,
              "interaction settings were not clamped when loading");
        loaded.ghost_opacity = ghost;
        loaded.scroll_speed = speed;
        check(store.save(loaded, error), "interaction boundary settings save failed");
        loaded = store.load(error);
        check(loaded.ghost_opacity == expected_ghost && loaded.scroll_speed == expected_speed,
              "interaction settings were not clamped when saving");
    }
    check(store.save(settings, error), "settings restore before fallback test failed");

    // A portable settings file can be readable while its location cannot be
    // updated (for example, beside an executable under Program Files). Once a
    // save falls back to the user settings directory, later loads must not
    // resurrect the stale portable copy.
    // Block replacement independently of the temporary file's unique name.
    std::filesystem::rename(preferred / "settings.json", preferred / "original.json");
    std::filesystem::create_directory(preferred / "settings.json");
    settings.theme = "light";
    check(store.save(settings, error), "settings fallback save failed");
    check(store.active_path() == fallback / "settings.json",
          "settings save did not activate the fallback path");
    loaded = store.load(error);
    check(loaded.theme == "light", "settings load ignored the active fallback path");
    std::filesystem::remove(preferred / "settings.json");
    std::filesystem::rename(preferred / "original.json", preferred / "settings.json");

    // A newly-created store must also select an existing fallback when the
    // portable file itself is not writable.
    std::filesystem::permissions(preferred / "settings.json",
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write
            | std::filesystem::perms::others_write,
        std::filesystem::perm_options::remove);
    pbfiler::SettingsStore restarted_store(preferred, fallback);
    loaded = restarted_store.load(error);
    check(loaded.theme == "light", "settings restart ignored the fallback path");
    check(restarted_store.active_path() == fallback / "settings.json",
          "settings restart did not activate the fallback path");
    std::filesystem::permissions(preferred / "settings.json",
        std::filesystem::perms::owner_write,
        std::filesystem::perm_options::add);

    {
        std::ofstream broken(restarted_store.active_path(), std::ios::trunc);
        broken << "{broken";
    }
    loaded = restarted_store.load(error);
    check(error == "settings.corrupt", "corrupt settings were not reported");
    check(std::filesystem::exists(restarted_store.active_path().string() + ".bak"),
          "corrupt settings backup was not created");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void test_key_bindings()
{
    for (const auto shortcut : {"Cmd+F", "Command+F", "⌘+F"}) {
        const auto parsed = pbfiler::parse_key_stroke(shortcut);
        check(parsed && parsed->control && parsed->key == "F", "macOS Command shortcut alias rejected");
    }
    for (int number=1;number<=24;++number) {
        const auto key="F" + std::to_string(number);
        for (const auto prefix : {"", "Ctrl+", "Shift+", "Alt+", "Ctrl+Shift+Alt+"}) {
            const auto input=std::string(prefix)+key;
            const auto parsed=pbfiler::parse_key_stroke(input);
            check(parsed && pbfiler::format_key_stroke(*parsed)==input,"function key shortcut roundtrip failed");
        }
    }
    check(!pbfiler::parse_key_stroke("F25"),"unsupported F25 accepted");
    check(!pbfiler::parse_key_stroke("F999999999999999999999999"), "invalid function key accepted");
    check(!pbfiler::parse_key_stroke(std::string("Ctrl+") + char(17)),
        "a modifier-only event was accepted as a shortcut key");
    check(pbfiler::normalize_mouse_gesture("↑→") == "up,right", "arrow gesture not normalized");
    check(pbfiler::normalize_mouse_gesture("U, R, R, D") == "up,right,down", "gesture sequence not normalized");
    check(pbfiler::normalize_mouse_gesture("") == "", "empty gesture rejected");
    check(!pbfiler::normalize_mouse_gesture("invalid")
        && !pbfiler::normalize_mouse_gesture("U,D,U,D,U,D,U,D,U"), "invalid or overlong gesture accepted");
    using pbfiler::KeyBindings;
    using pbfiler::KeyStroke;
    const auto parsed = pbfiler::parse_key_stroke("Ctrl+Shift+G");
    check(parsed && parsed->key == "G" && parsed->control && parsed->shift,
          "shortcut parsing failed");
    check(pbfiler::format_key_stroke(*parsed) == "Ctrl+Shift+G",
          "shortcut formatting failed");
    check(!pbfiler::parse_key_stroke("Ctrl+Ctrl+G"),
          "invalid duplicate modifier was accepted");

    KeyBindings bindings;
    check(bindings.command_for(KeyStroke{"F2"}) == "file.rename",
          "default command binding is missing");
    check(bindings.command_for(KeyStroke{"1", true}) == "sidebar.files"
          && bindings.command_for(KeyStroke{"2", true}) == "sidebar.bookmarks",
          "sidebar shortcut bindings are missing");
    bindings.apply_overrides({{"file.rename", "Ctrl+M"}, {"file.delete", ""}});
    check(bindings.command_for(KeyStroke{"M", true}) == "file.rename",
          "command override was not applied");
    check(!bindings.binding_for("file.delete"), "empty shortcut did not disable a command");
}

void test_material_icons()
{
    pbfiler::BundledIconCatalog catalog;
    catalog.load(std::filesystem::path(PBFILER_TEST_SOURCE_DIR) / "resources/material-icon-theme", {}, false);
    check(catalog.entries().size() == 1251, "icon metadata missing");
    check(catalog.find("material:python") && catalog.find("material:folder-src"), "known icons missing");
    check(!catalog.find("material:../python") && !catalog.find("python"), "invalid reference accepted");
    check(catalog.filter("", "files", "", false).size() == 673
        && catalog.filter("", "folders", "", false).size() == 578, "catalog category counts differ");
    check(catalog.filter("", "", "light", false).size() == 52
        && catalog.filter("", "", "open", false).size() == 270
        && catalog.filter("", "", "clone", false).size() == 72, "catalog variant counts differ");
    const auto ascending = catalog.filter("PYTHON", "", "", false);
    const auto descending = catalog.filter("python", "", "", true);
    check(!ascending.empty() && ascending.size() == descending.size()
        && ascending.front() == descending.back(), "catalog search/sort failed");
    check(catalog.filter("no-such-material-icon", "", "", false).empty(), "empty search has matches");

    pbfiler::BundledIconCatalog openmoji(pbfiler::IconCollection::OpenMoji);
    openmoji.load(std::filesystem::path(PBFILER_TEST_SOURCE_DIR) / "resources/openmoji", {}, false);
    check(openmoji.entries().size() == 8990, "OpenMoji catalog is incomplete");
    check(openmoji.filter("", "", "color", false).size() == 4495
        && openmoji.filter("", "", "black", false).size() == 4495, "OpenMoji variants missing");
    const auto *smile = openmoji.find("openmoji:color-1F600");
    check(smile && smile->name == "grinning face" && smile->category == "smileys-emotion"
        && openmoji.find("openmoji:black-1F600"), "OpenMoji references not resolved");
    check(!catalog.find("openmoji:color-1F600") && !openmoji.find("material:python")
        && !openmoji.find("openmoji:../color-1F600"), "icon collections accept invalid references");
    check(openmoji.reference("color-1F600") == "openmoji:color-1F600"
        && pbfiler::BundledIconCatalog::is_reference("material:python")
        && pbfiler::BundledIconCatalog::is_reference("openmoji:color-1F600"), "reference namespace changed");
    for (const auto category : {"smileys-emotion", "people-body", "animals-nature", "food-drink",
            "travel-places", "activities", "objects", "symbols", "flags", "component",
            "extras-openmoji", "extras-unicode"})
        check(!openmoji.filter("", category, "", false).empty(), "OpenMoji category missing");
    check(!openmoji.filter("CHEERFUL", "smileys-emotion", "color", false).empty()
        && !openmoji.filter("1F600", "", "", false).empty(), "OpenMoji keyword/code search failed");
    const auto faces = openmoji.filter("grinning", "", "color", false);
    const auto reversed = openmoji.filter("grinning", "", "color", true);
    check(!faces.empty() && faces.front() == reversed.back(), "OpenMoji name sorting failed");
}

void test_theme_and_i18n()
{
    const auto source = std::filesystem::path(PBFILER_TEST_SOURCE_DIR);
    pbfiler::ThemeLoader themes({source / "themes"});
    const auto light = themes.load("light");
    const auto dark = themes.load("dark");
    const auto ocean = themes.load("ocean");
    check(ocean.id == "ocean" && ocean.appearance == "dark"
          && ocean.metrics.at("font.size") == dark.metrics.at("font.size")
          && ocean.colors.at("file-list.bg") != ocean.colors.at("sidebar.bg")
          && ocean.warnings.empty(), "Ocean palette or inheritance is invalid");
    for (const auto *key : {"list.text", "list.text.secondary", "list.text.muted"}) {
        check(pbfiler::ThemeLoader::contrast_ratio(ocean.colors.at(key),
                  ocean.colors.at("file-list.bg")) >= 4.5,
              "Ocean file-list text does not meet minimum contrast");
    }
    check(light.metrics.at("font.size") >= 13, "theme font is below the minimum");
    check(dark.colors.at("window.bg") != light.colors.at("window.bg"),
          "theme inheritance did not apply overrides");
    check(pbfiler::ThemeLoader::contrast_ratio("#000000", "#FFFFFF") > 20,
          "contrast calculation failed");
    pbfiler::I18n i18n({source / "lang"});
    std::string error;
    check(i18n.load("ja", error), "Japanese language file failed to load");
    check(i18n.format("status.items", {"3"}).find("3") != std::string::npos,
          "positional translation formatting failed");

    const auto language_keys = [](const std::filesystem::path &file) {
        std::ifstream input(file, std::ios::binary);
        const auto parsed = nlohmann::json::parse(input);
        std::set<std::string> keys;
        for (const auto &[key, value] : parsed.at("strings").items()) {
            check(value.is_string(), "translation value is not a string");
            keys.insert(key);
        }
        return keys;
    };
    check(language_keys(source / "lang/ja.json")
              == language_keys(source / "lang/en.json"),
          "Japanese and English translation keys differ");

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto custom_directory = std::filesystem::temp_directory_path()
        / ("pbfiler-theme-test-" + std::to_string(stamp));
    std::filesystem::create_directories(custom_directory);
    {
        std::ofstream custom(custom_directory / "custom.json", std::ios::binary);
        custom << R"({"id":"custom","base":"light","colors":{"accent":"#123456"},"metrics":{"font.size":9}})";
        std::ofstream broken(custom_directory / "broken.json", std::ios::binary);
        broken << "{broken";
    }
    pbfiler::ThemeLoader custom_themes({custom_directory, source / "themes"});
    const auto custom = custom_themes.load("custom");
    check(custom.colors.at("accent") == "#123456"
          && custom.colors.contains("window.bg"),
          "custom theme inheritance failed");
    check(custom.metrics.at("font.size") == 13,
          "custom theme bypassed the 13px font minimum");
    bool corrupt_rejected = false;
    try {
        (void)custom_themes.load("broken");
    } catch (...) {
        corrupt_rejected = true;
    }
    check(corrupt_rejected, "corrupt theme JSON was accepted");
    std::error_code cleanup_error;
    std::filesystem::remove_all(custom_directory, cleanup_error);
}

void test_filenames()
{
    check(pbfiler::FileOps::valid_filename("valid name.txt"), "valid filename rejected");
    check(!pbfiler::FileOps::valid_filename("bad?.txt"), "invalid filename accepted");
    check(!pbfiler::FileOps::valid_filename("trailing."), "trailing dot accepted");
#if defined(_WIN32)
    check(!pbfiler::FileOps::valid_filename("CoN.txt") && !pbfiler::FileOps::valid_filename("LPT².txt")
          && pbfiler::FileOps::valid_filename("console.txt"), "invalid device name handling");
#endif
    check(!pbfiler::FileOps::valid_filename(std::string_view("file\0.txt", 9)),
          "embedded NUL was accepted");
}

void test_prefix_navigation()
{
    pbfiler::FileListModel files;
    std::vector<pbfiler::FileEntry> entries;
    for (const auto *name : {"Alpha", "Alpine", "Beta", "日本語 folder", "!notes", "-archive", "a space name"}) {
        pbfiler::FileEntry entry;
        entry.name = name;
        entry.path = pbfiler::path::from_utf8(name);
        entries.push_back(std::move(entry));
    }
    files.set_entries(entries);
    const auto first = files.find_prefix("AL");
    check(first >= 0 && files.visible_entry(first)->name == "Alpha", "prefix must ignore case");
    const auto second = files.find_prefix("al", first + 1);
    check(second >= 0 && files.visible_entry(second)->name == "Alpine", "repeated prefix must find next item");
    check(files.find_prefix("al", second + 1) == first, "prefix navigation must wrap");
    check(files.find_prefix("missing") == -1, "missing prefix matched an item");
    for (const auto *prefix : {"日本", "!n", "-a", "a space"})
        check(files.find_prefix(prefix) >= 0, "literal prefix was interpreted as filter syntax");
    files.set_filter("Beta");
    check(files.find_prefix("Al") == -1, "prefix navigation selected a hidden item");
}

void test_large_file_list()
{
    std::vector<pbfiler::FileEntry> entries;
    entries.reserve(100'000);
    for (int index = 99'999; index >= 0; --index) {
        pbfiler::FileEntry entry;
        entry.name = "item-" + std::to_string(index)
            + (index % 3 == 0 ? ".txt" : ".bin");
        entry.path = std::filesystem::path("large") / entry.name;
        entry.extension = index % 3 == 0 ? ".txt" : ".bin";
        entry.size = static_cast<std::uintmax_t>(index);
        entry.directory = index % 1000 == 0;
        entries.push_back(std::move(entry));
    }
    const auto started = std::chrono::steady_clock::now();
    pbfiler::FileListModel model;
    model.set_entries(std::move(entries));
    model.set_sort(pbfiler::SortColumn::Size, false);
    model.set_filter("*.txt !item-99999");
    const auto elapsed = std::chrono::steady_clock::now() - started;
    check(model.all_entries().size() == 100'000, "large list lost entries");
    check(model.visible_count() > 30'000, "large list filtering failed");
    check(model.visible_entry(0)->directory, "large list lost folder-first sorting");
    check(elapsed < std::chrono::seconds(8), "100k list operations regressed");
}

} // namespace

int main()
{
    try {
        test_paths();
        test_network_platform();
        test_filter_and_sort();
        test_name_sort_and_live_order();
        test_total_size_sort();
        test_history();
        test_folder_tab_lookup();
        test_directory_view_history();
        test_tab_detach();
        test_settings();
        test_key_bindings();
        test_material_icons();
        test_theme_and_i18n();
        test_filenames();
        test_prefix_navigation();
        test_large_file_list();
        std::cout << "All pbFiler core tests passed\n";
        return 0;
    } catch (const std::exception &exception) {
        std::cerr << "Test failure: " << exception.what() << '\n';
        return 1;
    }
}
