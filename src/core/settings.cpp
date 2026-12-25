#include "core/settings.h"

#include "platform/platform_actions.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_set>

namespace pbfiler {
namespace {

using json = nlohmann::json;

Settings parse_settings(const json &root)
{
    Settings result;
    result.schema = std::max(result.schema, root.value("schema", 1));
    result.language = root.value("language", "ja");
    result.theme = root.value("theme", "light");
    result.follow_system_theme = root.value("followSystemTheme", false);
    result.font_size = std::max(13.0f, root.value("fontSize", 13.0f));
    result.ghost_opacity = std::clamp(root.value("ghostOpacity", 85), 0, 100);
    result.scroll_speed = std::clamp(root.value("scrollSpeed", 100), 25, 400);
    result.density = root.value("density", "standard");
    result.renderer = root.value("renderer", "auto");
    if (result.renderer != "auto" && result.renderer != "gpu"
        && result.renderer != "software") {
        result.renderer = "auto";
    }
    result.tab_overflow_mode = root.value("tabOverflowMode", "wrap");
    if (result.tab_overflow_mode != "wrap" && result.tab_overflow_mode != "slide") {
        result.tab_overflow_mode = "wrap";
    }
    result.tab_width_mode = root.value("tabWidthMode", "fixed");
    result.reverse_tab_buttons = root.value("reverseTabButtons", false);
    result.hide_tab_pin = root.value("hideTabPin", false);
    result.prevent_duplicate_tabs = root.value("preventDuplicateTabs", false);
    if (result.tab_width_mode != "fixed" && result.tab_width_mode != "content") {
        result.tab_width_mode = "fixed";
    }
    result.editor_command = root.value("editorCommand", "");
    result.python_runtime = root.value("pythonRuntime", "");
    result.pane_count = std::clamp(root.value("paneCount", 1), 1, 4);
    result.bookmark_bar_visible = root.value("bookmarkBarVisible", true);
    result.drive_bar_visible = root.value("driveBarVisible", true);
    result.reset_address_on_blur = root.value("resetAddressOnBlur", true);
    result.show_hidden_files = root.value("showHiddenFiles", true);
    result.show_file_extensions = root.value("showFileExtensions", true);
    const auto read_size_options = [&](const char *key, FolderSizeOptions &options) {
        const auto item = root.find(key);
        if (item == root.end() || !item->is_object()) return;
        const int delay = item->value("delayMs", options.delay_ms);
        if (delay == 0 || delay == 300 || delay == 1200) options.delay_ms = delay;
        const auto speed = item->value("speed", options.speed);
        if (speed == "low" || speed == "standard" || speed == "fast") options.speed = speed;
    };
    read_size_options("localFolderSizes", result.local_folder_sizes);
    read_size_options("networkFolderSizes", result.network_folder_sizes);
    result.folders_first = root.value("foldersFirst", true);
    result.name_sort_mode = root.value("nameSortMode", "text");
    if (result.name_sort_mode != "natural") result.name_sort_mode = "text";
    result.new_item_position = root.value("newItemPosition", "sorted");
    if (result.new_item_position != "bottom") result.new_item_position = "sorted";
    result.single_instance = root.value("singleInstance", true);
    result.show_splash_screen = root.value("showSplashScreen", true);
    result.check_updates_on_startup = root.value("checkUpdatesOnStartup", result.check_updates_on_startup);
    result.startup_folder_mode = root.value("startupFolderMode", "last_closed");
    if (result.startup_folder_mode != "last_closed" && result.startup_folder_mode != "fixed_folder") {
        result.startup_folder_mode = "last_closed";
    }
    result.startup_folder_path = root.value("startupFolderPath", "");
    result.startup_tab_mode = root.value("startupTabMode", "locked");
    if (result.startup_tab_mode != "none" && result.startup_tab_mode != "locked"
        && result.startup_tab_mode != "last_split" && result.startup_tab_mode != "fixed_split") {
        result.startup_tab_mode = "locked";
    }
    result.startup_sidebar_mode = root.value("startupSidebarMode", "remember");
    if (result.startup_sidebar_mode != "remember" && result.startup_sidebar_mode != "show"
        && result.startup_sidebar_mode != "hide") {
        result.startup_sidebar_mode = "remember";
    }
    if (const auto window = root.find("window"); window != root.end() && window->is_object()) {
        result.window_width = std::max(720, window->value("width", 1280));
        result.window_height = std::max(480, window->value("height", 780));
        result.remember_window_size = window->value("rememberSize", true);
        result.remember_window_position = window->value("rememberPosition", false);
        result.window_x = window->value("x", -1);
        result.window_y = window->value("y", -1);
    }
    if (const auto panes = root.find("panes"); panes != root.end() && panes->is_array()) {
        for (const auto &pane_json : *panes) {
            PaneSettings pane;
            pane.active_tab = std::max(0, pane_json.value("activeTab", 0));
            pane.sidebar_visible = pane_json.value("sidebarVisible", true);
            pane.sidebar_mode = pane_json.value("sidebarMode", "tree");
            pane.sidebar_width = std::clamp(pane_json.value("sidebarWidth", 220),
                                            120, 480);
            if (pane.sidebar_mode != "tree" && pane.sidebar_mode != "bookmarks"
                && pane.sidebar_mode != "search") {
                pane.sidebar_mode = "tree";
            }
            if (const auto tabs = pane_json.find("tabs"); tabs != pane_json.end() && tabs->is_array()) {
                for (const auto &tab_json : *tabs) {
                    if (!tab_json.is_object()) {
                        continue;
                    }
                    const auto path = tab_json.value("path", "");
                    if (!path.empty()) {
                        pane.tabs.push_back({path, tab_json.value("filter", ""),
                            tab_json.value("pinned", false), tab_json.value("color", "")});
                    }
                }
            }
            result.panes.push_back(std::move(pane));
            if (result.panes.size() == 4) {
                break;
            }
        }
    }
    if (const auto bookmarks = root.find("bookmarks");
        bookmarks != root.end() && bookmarks->is_array()) {
        std::size_t legacy_index = 0;
        for (const auto &item : *bookmarks) {
            if (!item.is_object()) {
                continue;
            }
            const auto path = item.value("path", "");
            const auto kind = item.value("kind", path.empty() ? "group" : "item");
            if (!path.empty() || kind == "group" || kind == "separator") {
                BookmarkSettings bookmark;
                bookmark.title = item.value("title", "");
                bookmark.path = path;
                bookmark.id = item.value("id", "bookmark-" + std::to_string(legacy_index));
                bookmark.parent_id = item.value("parentId", "");
                bookmark.kind = kind == "group" ? "group"
                    : kind == "separator" ? "separator"
                    : kind == "folder" ? "folder"
                    : kind == "file" ? "file" : "item";
                bookmark.icon = item.value("icon", "");
                bookmark.arguments = item.value("arguments", "");
                bookmark.run_as_administrator = item.value("runAsAdministrator", false);
                bookmark.show_name = item.value("showName", true);
                result.bookmarks.push_back(std::move(bookmark));
            }
            ++legacy_index;
        }
    }
    if (const auto columns = root.find("columns");
        columns != root.end() && columns->is_array()) {
        static const std::unordered_set<std::string> supported = {
            "name", "type", "size", "size_all", "modified", "created", "artist",
            "author", "comment"};
        std::vector<ColumnSettings> parsed;
        std::unordered_set<std::string> seen;
        for (const auto &item : *columns) {
            if (!item.is_object()) continue;
            const auto id = item.value("id", "");
            if (!supported.contains(id) || !seen.insert(id).second) continue;
            parsed.push_back({id, id == "name" ? true : item.value("visible", true),
                              std::clamp(item.value("width", 120), 48, 600)});
        }
        for (const auto &fallback : result.columns) {
            if (seen.insert(fallback.id).second) parsed.push_back(fallback);
        }
        if (!parsed.empty()) result.columns = std::move(parsed);
    }
    if (root.value("schema", 1) < 2 && root.value("showFolderSizesInSizeColumn", true)) {
        // Keep the visible combined column in its original position and width.
        auto size = std::find_if(result.columns.begin(), result.columns.end(),
            [](const auto &column) { return column.id == "size"; });
        auto combined = std::find_if(result.columns.begin(), result.columns.end(),
            [](const auto &column) { return column.id == "size_all"; });
        if (size->visible && !combined->visible) std::swap(size->id, combined->id);
    }
    if (const auto overrides = root.find("macroMenuOverrides");
        overrides != root.end() && overrides->is_array()) {
        std::unordered_set<std::string> seen;
        for (const auto &item : *overrides) {
            if (!item.is_object()) continue;
            MacroMenuOverride entry;
            entry.path = item.value("path", "");
            if (entry.path.empty() || !seen.insert(entry.path).second) continue;
            entry.visible = item.value("visible", true);
            entry.order = item.value("order", 0);
            entry.category = item.value("category", "");
            entry.icon_path = item.value("iconPath", "");
            entry.description_override = item.value("descriptionOverride", "");
            if (item.contains("shortcut") && item["shortcut"].is_string())
                entry.shortcut = item["shortcut"].get<std::string>();
            entry.gesture = item.value("gesture", "");
            result.macro_menu_overrides.push_back(std::move(entry));
        }
    }
    if (const auto bindings = root.find("keyBindings");
        bindings != root.end() && bindings->is_object()) {
        for (const auto &[command, shortcut] : bindings->items()) {
            if (shortcut.is_string()) {
                result.key_bindings.emplace(command, shortcut.get<std::string>());
            }
        }
    }
    if (const auto gestures = root.find("mouseGestures");
        gestures != root.end() && gestures->is_object()) {
        result.mouse_gestures.clear();
        for (const auto &[gesture, command] : gestures->items()) {
            if (command.is_string()) {
                result.mouse_gestures.emplace(gesture, command.get<std::string>());
            }
        }
    }
    return result;
}

json serialize_settings(const Settings &settings)
{
    json root = {
        {"schema", settings.schema},
        {"language", settings.language},
        {"theme", settings.theme},
        {"followSystemTheme", settings.follow_system_theme},
        {"fontSize", std::max(13.0f, settings.font_size)},
        {"ghostOpacity", std::clamp(settings.ghost_opacity, 0, 100)},
        {"scrollSpeed", std::clamp(settings.scroll_speed, 25, 400)},
        {"density", settings.density},
        {"renderer", settings.renderer},
        {"tabOverflowMode", settings.tab_overflow_mode},
        {"tabWidthMode", settings.tab_width_mode},
        {"reverseTabButtons", settings.reverse_tab_buttons},
        {"hideTabPin", settings.hide_tab_pin},
        {"editorCommand", settings.editor_command},
        {"pythonRuntime", settings.python_runtime},
        {"paneCount", std::clamp(settings.pane_count, 1, 4)},
        {"bookmarkBarVisible", settings.bookmark_bar_visible},
        {"driveBarVisible", settings.drive_bar_visible},
        {"resetAddressOnBlur", settings.reset_address_on_blur},
        {"showHiddenFiles", settings.show_hidden_files},
        {"showFileExtensions", settings.show_file_extensions},
        {"localFolderSizes", {{"delayMs", settings.local_folder_sizes.delay_ms},
                              {"speed", settings.local_folder_sizes.speed}}},
        {"networkFolderSizes", {{"delayMs", settings.network_folder_sizes.delay_ms},
                                {"speed", settings.network_folder_sizes.speed}}},
        {"foldersFirst", settings.folders_first},
        {"nameSortMode", settings.name_sort_mode},
        {"newItemPosition", settings.new_item_position},
        {"singleInstance", settings.single_instance},
        {"showSplashScreen", settings.show_splash_screen},
        {"checkUpdatesOnStartup", settings.check_updates_on_startup},
        {"preventDuplicateTabs", settings.prevent_duplicate_tabs},
        {"startupFolderMode", settings.startup_folder_mode},
        {"startupFolderPath", settings.startup_folder_path},
        {"startupTabMode", settings.startup_tab_mode},
        {"startupSidebarMode", settings.startup_sidebar_mode},
        {"window", {{"width", settings.window_width}, {"height", settings.window_height},
                    {"rememberSize", settings.remember_window_size},
                    {"rememberPosition", settings.remember_window_position},
                    {"x", settings.window_x}, {"y", settings.window_y}}},
        {"panes", json::array()},
        {"bookmarks", json::array()},
        {"columns", json::array()},
        {"macroMenuOverrides", json::array()},
        {"keyBindings", settings.key_bindings},
        {"mouseGestures", settings.mouse_gestures},
    };
    for (const auto &pane : settings.panes) {
        json pane_json = {{"activeTab", pane.active_tab},
                          {"sidebarVisible", pane.sidebar_visible},
                          {"sidebarMode", pane.sidebar_mode},
                          {"sidebarWidth", std::clamp(pane.sidebar_width, 120, 480)},
                          {"tabs", json::array()}};
        for (const auto &tab : pane.tabs) {
            pane_json["tabs"].push_back({{"path", tab.path}, {"filter", tab.filter},
                {"pinned", tab.pinned}, {"color", tab.color}});
        }
        root["panes"].push_back(std::move(pane_json));
    }
    for (const auto &bookmark : settings.bookmarks) {
        root["bookmarks"].push_back({{"id", bookmark.id}, {"title", bookmark.title},
            {"path", bookmark.path}, {"parentId", bookmark.parent_id},
            {"kind", bookmark.kind}, {"icon", bookmark.icon},
            {"arguments", bookmark.arguments},
            {"runAsAdministrator", bookmark.run_as_administrator},
            {"showName", bookmark.show_name}});
    }
    for (const auto &column : settings.columns) {
        root["columns"].push_back({{"id", column.id},
            {"visible", column.id == "name" ? true : column.visible},
            {"width", std::clamp(column.width, 48, 600)}});
    }
    for (const auto &entry : settings.macro_menu_overrides) {
        if (entry.path.empty()) continue;
        json saved = {{"path", entry.path},
            {"visible", entry.visible}, {"order", entry.order},
            {"category", entry.category}, {"iconPath", entry.icon_path},
            {"descriptionOverride", entry.description_override}, {"gesture", entry.gesture}};
        if (entry.shortcut) saved["shortcut"] = *entry.shortcut;
        root["macroMenuOverrides"].push_back(std::move(saved));
    }
    return root;
}

bool can_update_settings_file(const std::filesystem::path &target)
{
    std::error_code ec;
    const auto parent = target.parent_path();
    if (parent.empty() || !std::filesystem::is_directory(parent, ec) || ec) {
        return false;
    }

    if (std::filesystem::exists(target, ec)) {
        if (ec || !std::filesystem::is_regular_file(target, ec) || ec) {
            return false;
        }
        const auto permissions = std::filesystem::status(target, ec).permissions();
        constexpr auto write_permissions = std::filesystem::perms::owner_write
            | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
        if (!ec && permissions != std::filesystem::perms::unknown
            && (permissions & write_permissions) == std::filesystem::perms::none) {
            return false;
        }
        std::ofstream target_probe(target, std::ios::binary | std::ios::app);
        if (!target_probe) {
            return false;
        }
    }

    static std::atomic_uint64_t probe_counter = 0;
    const auto nonce = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count())
        ^ probe_counter.fetch_add(1, std::memory_order_relaxed);
    const auto probe = parent / (".pbfiler-settings-write-probe-" + std::to_string(nonce));
    {
        std::ofstream output(probe, std::ios::binary | std::ios::trunc);
        if (!output) {
            return false;
        }
    }
    std::filesystem::remove(probe, ec);
    return !ec;
}

} // namespace

SettingsStore::SettingsStore(std::filesystem::path executable_directory,
                             std::filesystem::path fallback_directory)
    : executable_directory_(std::move(executable_directory)),
      fallback_directory_(std::move(fallback_directory))
{
}

std::filesystem::path SettingsStore::preferred_path() const
{
    return executable_directory_ / "settings.json";
}

std::filesystem::path SettingsStore::fallback_path() const
{
    return fallback_directory_ / "settings.json";
}

Settings SettingsStore::load(std::string &warning)
{
    warning.clear();
    const auto preferred = preferred_path();
    const auto fallback = fallback_path();
    if (active_path_.empty()) {
        const bool has_preferred = std::filesystem::exists(preferred);
        const bool has_fallback = std::filesystem::exists(fallback);
        active_path_ = has_preferred
            ? (has_fallback && !can_update_settings_file(preferred) ? fallback : preferred)
            : (has_fallback ? fallback : preferred);
    }
    if (!std::filesystem::exists(active_path_)) {
        return {};
    }
    try {
        std::ifstream input(active_path_, std::ios::binary);
        if (!input) {
            warning = "settings.open_failed";
            return {};
        }
        return parse_settings(nlohmann::json::parse(input));
    } catch (const std::exception &) {
        const auto backup = active_path_.string() + ".bak";
        std::error_code ec;
        std::filesystem::rename(active_path_, backup, ec);
        if (ec) {
            std::filesystem::copy_file(active_path_, backup,
                std::filesystem::copy_options::overwrite_existing, ec);
        }
        warning = "settings.corrupt";
        return {};
    }
}

bool SettingsStore::save(const Settings &settings, std::string &error)
{
    error.clear();
    const auto preferred = preferred_path();
    const auto fallback = fallback_path();
    const auto first = active_path_.empty() ? preferred : active_path_;
    if (save_to(first, settings, error)) {
        active_path_ = first;
        return true;
    }
    const auto second = first == preferred ? fallback : preferred;
    error.clear();
    if (save_to(second, settings, error)) {
        active_path_ = second;
        return true;
    }
    return false;
}

bool SettingsStore::save_changes(const Settings &baseline, const Settings &settings,
                                 bool save_session, std::string &error)
{
    auto before = serialize_settings(baseline);
    auto after = serialize_settings(settings);
    if (!save_session) {
        for (const char *key : {"panes", "paneCount", "window"}) {
            before.erase(key); after.erase(key);
        }
    }
    if (before == after) { error.clear(); return true; }
    try {
        const auto file = active_path_.empty() ? preferred_path() : active_path_;
        auto latest = serialize_settings(baseline);
        if (std::filesystem::exists(file)) {
            std::ifstream input(file, std::ios::binary);
            if (!input) { error = "settings.open_failed"; return false; }
            latest = json::parse(input);
            if (!latest.is_object()) { error = "settings.corrupt"; return false; }
            if (latest.value("schema", 1) < 2) latest = serialize_settings(parse_settings(latest));
        }
        for (auto it = after.begin(); it != after.end(); ++it) {
            if (!before.contains(it.key()) || before[it.key()] != it.value()) latest[it.key()] = it.value();
        }
        return save(parse_settings(latest), error);
    } catch (const std::exception &) { error = "settings.corrupt"; return false; }
}

bool SettingsStore::save_to(const std::filesystem::path &target,
                            const Settings &settings, std::string &error)
{
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    static std::atomic<unsigned> sequence{0};
    auto temporary = target;
    temporary += ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + "-" + std::to_string(++sequence);
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            error = "settings.write_failed";
            return false;
        }
        output << serialize_settings(settings).dump(2) << '\n';
        output.flush();
        if (!output) {
            error = "settings.write_failed";
            return false;
        }
    }
    if (!platform::atomic_replace(temporary, target, error)) {
        std::filesystem::remove(temporary, ec);
        return false;
    }
    return true;
}

} // namespace pbfiler
