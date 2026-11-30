#pragma once

#include "core/file_entry.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pbfiler {

enum class SortColumn { Name, Type, Size, Modified, SizeAll };

struct FileListSelection {
    std::vector<std::string> selected;
    std::string focus;
    std::string anchor;
};

class FileListModel {
public:
    void set_entries(std::vector<FileEntry> entries);
    void clear_entries();
    void append_entries(std::vector<FileEntry> entries);
    void finalize_entries();
    void set_filter(std::string filter);
    void set_sort(SortColumn column, bool ascending);
    void set_natural_sort(bool enabled);
    void apply_changes(std::vector<FileEntry> updates,
                       const std::vector<std::filesystem::path> &removed,
                       bool append_new_items);
    void replace_snapshot(std::vector<FileEntry> entries, bool append_new_items);
    void rename_entry(const std::filesystem::path &old_path, FileEntry entry, bool append_new_items);
    void set_display_options(bool show_hidden, bool folders_first);

    const std::vector<FileEntry> &all_entries() const { return entries_; }
    const std::vector<std::size_t> &visible_indices() const { return visible_; }
    const FileEntry *visible_entry(std::size_t row) const;
    std::size_t visible_count() const { return visible_.size(); }
    std::uintmax_t visible_bytes() const;
    bool set_directory_size(std::size_t index, std::uintmax_t bytes, bool complete);
    void clear_directory_sizes();
    void clear_directory_size(std::size_t index);
    int visible_row_for_entry(std::size_t index) const;

    void select_only(std::size_t row);
    void toggle_selection(std::size_t row);
    void select_range(std::size_t row);
    void select_interval(std::size_t first, std::size_t last, bool additive);
    void begin_marquee_selection(bool additive);
    bool update_marquee_selection(std::size_t row, bool intersects_name);
    void end_marquee_selection();
    void select_all();
    void clear_selection();
    bool is_selected(std::size_t row) const;
    std::vector<std::filesystem::path> selected_paths() const;
    std::size_t selected_count() const { return selected_.size(); }
    std::uintmax_t selected_bytes() const { return selected_bytes_; }
    std::uint64_t layout_revision() const { return layout_revision_; }
    SortColumn sort_column() const { return sort_column_; }
    bool ascending() const { return ascending_; }
    int focus_row() const { return focus_row_; }
    void set_focus_row(int row);
    FileListSelection selection_state() const;
    void restore_selection_state(const FileListSelection &state);
    int find_prefix(std::string_view prefix, std::size_t start_row = 0) const;

    static bool matches_filter(std::string_view name, std::string_view expression);
    static std::function<bool(std::string_view)> compile_name_filter(std::string_view expression);

private:
    void rebuild();
    void restore_selection(const std::unordered_set<std::string> &paths);

    std::vector<FileEntry> entries_;
    std::vector<std::size_t> visible_;
    std::vector<int> entry_rows_;
    std::unordered_set<std::string> selected_;
    std::uintmax_t selected_bytes_ = 0;
    std::uint64_t layout_revision_ = 0;
    std::unordered_set<std::string> marquee_base_;
    bool marquee_active_ = false;
    std::string filter_;
    SortColumn sort_column_ = SortColumn::Name;
    bool ascending_ = true;
    bool show_hidden_ = true;
    bool folders_first_ = true;
    bool natural_sort_ = false;
    bool preserve_order_ = false;
    int focus_row_ = -1;
    int anchor_row_ = -1;
};

std::string format_file_size(std::uintmax_t bytes);
std::string format_total_size(const FileEntry &entry);
std::string format_file_time(std::filesystem::file_time_type value);

} // namespace pbfiler
