#pragma once

#include "model/file_list_model.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <utility>
#include <string>
#include <vector>

namespace pbfiler {

struct DirectoryViewState {
    std::filesystem::path directory;
    FileListSelection selection;
    float scroll_x = 0;
    float scroll_y = 0;
};

struct TabState {
    std::uint64_t id = 0;
    std::filesystem::path directory;
    std::string title;
    std::string filter;
    FileListModel files;
    std::vector<std::filesystem::path> history;
    std::size_t history_index = 0;
    std::vector<DirectoryViewState> directory_views;
    std::optional<DirectoryViewState> pending_directory_view;
    std::filesystem::path pending_parent_item;
    bool pinned = false;
    std::string color;
    bool loading = false;
    bool network_volume = false;
    float scroll_x = 0;
    float scroll_y = 0;
    bool keep_created_order = false;
    std::filesystem::path pending_created_item;
    bool search_mode = false;
    std::filesystem::path search_origin;
    std::string search_origin_filter;
    std::string search_query;
    std::string search_content;
    bool search_name_regex = false;
    bool search_content_regex = false;
    std::uint64_t search_total = 0;
    std::uint64_t search_scanned = 0;
    std::uint64_t search_hits = 0;
    bool search_total_known = false;
    bool search_cancelled = false;
    bool search_recursive = true;
    bool search_hidden = false;
    bool search_files = true;
    bool search_directories = true;
    bool grep_mode = false;
    std::string grep_pattern;
    std::string grep_name_filter = "*";
    bool grep_regular_expression = false;
    std::string error;

    bool can_back() const { return !history.empty() && history_index > 0; }
    bool can_forward() const { return history_index + 1 < history.size(); }
    void remember_directory_view();
    void navigate(std::filesystem::path target, bool add_history = true);
    bool back();
    bool forward();
};

class PaneModel {
public:
    explicit PaneModel(int index = 0) : index_(index) {}

    int index() const { return index_; }
    const std::vector<TabState> &tabs() const { return tabs_; }
    std::vector<TabState> &tabs() { return tabs_; }
    std::size_t active_index() const { return active_index_; }
    TabState *active_tab();
    const TabState *active_tab() const;

    TabState &new_tab(const std::filesystem::path &directory);
    bool close_tab(std::size_t index);
    // A transfer can remove pinned tabs and leave the pane empty. The caller
    // must close the window or provide a replacement for an empty pane.
    bool detach_tab(std::size_t index);
    bool activate(std::size_t index);
    bool activate_id(std::uint64_t id);
    bool move_tab(std::size_t from, std::size_t to);
    bool toggle_pin(std::size_t index);
    bool full() const { return tabs_.size() >= 255; }

private:
    int index_ = 0;
    std::vector<TabState> tabs_;
    std::size_t active_index_ = 0;
    std::uint64_t next_id_ = 1;
};

// Search only the supplied (visible) panes, preferring the requesting pane
// and its active tab. Search/grep results are not ordinary folder tabs.
std::optional<std::pair<int, std::size_t>> find_folder_tab(
    std::span<const PaneModel> panes, int preferred_pane,
    const std::filesystem::path &directory);

} // namespace pbfiler
