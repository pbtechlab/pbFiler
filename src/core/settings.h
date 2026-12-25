#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pbfiler {

struct TabSettings {
    std::string path;
    std::string filter;
    bool pinned = false;
    std::string color;
};

struct PaneSettings {
    std::vector<TabSettings> tabs;
    int active_tab = 0;
    bool sidebar_visible = true;
    std::string sidebar_mode = "tree";
    int sidebar_width = 220;
};

struct BookmarkSettings {
    std::string title;
    std::string path;
    std::string id;
    std::string parent_id;
    std::string kind = "item";
    std::string icon;
    std::string arguments;
    bool run_as_administrator = false;
    bool show_name = true;
};

struct ColumnSettings {
    std::string id;
    bool visible = true;
    int width = 120;
};

struct MacroMenuOverride {
    std::string path;                 // マクロファイルの絶対パス（識別キー）
    bool visible = true;              // ドロップダウンメニューに表示するか
    int order = 0;                    // 表示順（昇順）
    std::string category;             // サブメニュー名。"" なら直下
    std::string icon_path;            // アイコン画像の絶対パス。空なら既定
    std::string description_override; // 空でなければ説明文を上書き
    std::optional<std::string> shortcut; // Absent uses the macro's @key; empty disables it.
    std::string gesture;
};

struct FolderSizeOptions {
    int delay_ms = 300;
    std::string speed = "standard";
    bool operator==(const FolderSizeOptions &) const = default;
};

struct Settings {
    int schema = 2;
    std::string language = "ja";
    std::string theme = "light";
    bool follow_system_theme = false;
    float font_size = 13.0f;
    int ghost_opacity = 85;
    int scroll_speed = 100;
    std::string density = "standard";
    std::string renderer = "auto";
    std::string tab_overflow_mode = "wrap";
    std::string tab_width_mode = "fixed";
    bool reverse_tab_buttons = false;
    bool hide_tab_pin = false;
    bool prevent_duplicate_tabs = false;
    std::string editor_command;
    std::string python_runtime;
    int pane_count = 1;
    bool bookmark_bar_visible = true;
    bool drive_bar_visible = true;
    bool reset_address_on_blur = true;
    bool show_hidden_files = true;
    bool show_file_extensions = true;
    FolderSizeOptions local_folder_sizes;
    FolderSizeOptions network_folder_sizes{1200, "low"};
    bool folders_first = true;
    std::string name_sort_mode = "text";
    std::string new_item_position = "sorted";
    int window_width = 1280;
    int window_height = 780;
    bool remember_window_size = true;
    bool remember_window_position = false;
    int window_x = -1;
    int window_y = -1;
    bool single_instance = true;
    bool show_splash_screen = true;
    bool check_updates_on_startup = false;
    std::string startup_folder_mode = "last_closed";
    std::string startup_folder_path;
    std::string startup_tab_mode = "locked";
    std::string startup_sidebar_mode = "remember";
    std::vector<PaneSettings> panes;
    std::vector<BookmarkSettings> bookmarks;
    std::vector<ColumnSettings> columns = {
        {"name", true, 300},
        {"type", true, 130},
        {"size", true, 90},
        {"size_all", false, 110},
        {"modified", true, 150},
        {"created", false, 150},
        {"artist", false, 130},
        {"author", false, 130},
        {"comment", false, 180},
    };
    std::vector<MacroMenuOverride> macro_menu_overrides;
    std::unordered_map<std::string, std::string> key_bindings;
    std::unordered_map<std::string, std::string> mouse_gestures = {
        {"down", "tab.new"},
        {"left", "navigation.back"},
        {"right", "navigation.forward"},
        {"up", "navigation.up"},
    };
};

class SettingsStore {
public:
    SettingsStore(std::filesystem::path executable_directory,
                  std::filesystem::path fallback_directory);

    Settings load(std::string &warning);
    bool save(const Settings &settings, std::string &error);
    // Merge fields changed by this window into the latest file. Detached
    // windows do not save session/geometry; unchanged shared fields remain
    // available for edits made by another window.
    bool save_changes(const Settings &baseline, const Settings &settings,
                      bool save_session, std::string &error);
    const std::filesystem::path &active_path() const { return active_path_; }
    const std::filesystem::path &executable_directory() const { return executable_directory_; }

private:
    std::filesystem::path preferred_path() const;
    std::filesystem::path fallback_path() const;
    bool save_to(const std::filesystem::path &target, const Settings &settings,
                 std::string &error);

    std::filesystem::path executable_directory_;
    std::filesystem::path fallback_directory_;
    std::filesystem::path active_path_;
};

} // namespace pbfiler
