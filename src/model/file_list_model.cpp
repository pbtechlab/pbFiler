#include "model/file_list_model.h"

#include "core/path.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <cwctype>
#include <iomanip>
#include <locale>
#include <regex>
#include <sstream>
#include <unordered_map>

namespace pbfiler {
namespace {

std::wstring lower(std::wstring value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

std::wstring lower_utf8(std::string_view value)
{
    return lower(path::from_utf8(value).wstring());
}

std::wstring volume_sort_key(const FileEntry &entry)
{
    const auto value = path::to_utf8(path::normalize(entry.path));
    if (value.size() >= 2 && value[1] == ':') {
        return lower_utf8(std::string_view(value).substr(0, 2));
    }
    const auto root = entry.path.root_name().wstring();
    return root.empty() ? lower_utf8(entry.name) : lower(root);
}

bool wildcard_match(const std::wstring &text, const std::wstring &pattern)
{
    std::size_t ti = 0, pi = 0, star = std::wstring::npos, mark = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == L'?' || pattern[pi] == text[ti])) {
            ++ti;
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == L'*') {
            star = pi++;
            mark = ti;
        } else if (star != std::wstring::npos) {
            pi = star + 1;
            ti = ++mark;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == L'*') {
        ++pi;
    }
    return pi == pattern.size();
}

std::vector<std::string> split_terms(std::string_view expression)
{
    std::istringstream stream{std::string(expression)};
    std::vector<std::string> terms;
    for (std::string term; stream >> term;) {
        terms.push_back(std::move(term));
    }
    return terms;
}

struct FilterTerm {
    std::wstring value;
    bool exclude = false;
    bool wildcard = false;
};

std::vector<FilterTerm> compile_filter(std::string_view expression)
{
    std::vector<FilterTerm> result;
    for (auto term : split_terms(expression)) {
        FilterTerm compiled;
        if (term.size() > 1 && (term.front() == '!' || term.front() == '-')) {
            compiled.exclude = true;
            term.erase(term.begin());
        }
        compiled.value = lower_utf8(term);
        compiled.wildcard = compiled.value.find_first_of(L"*?") != std::wstring::npos;
        result.push_back(std::move(compiled));
    }
    return result;
}

bool matches_terms(const std::wstring &folded_name,
                   const std::vector<FilterTerm> &terms)
{
    for (const auto &term : terms) {
        const bool matched = term.wildcard
            ? wildcard_match(folded_name, term.value)
            : folded_name.find(term.value) != std::wstring::npos;
        if ((!term.exclude && !matched) || (term.exclude && matched)) {
            return false;
        }
    }
    return true;
}

const std::string &entry_key(const FileEntry &entry)
{
    return entry.identity;
}

// Compare digit runs without parsing into an integer (file names can contain
// arbitrarily long serial numbers). Equal numeric values retain text order.
int natural_compare(std::wstring_view a, std::wstring_view b)
{
    std::size_t i = 0, j = 0;
    const auto digit = [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; };
    while (i < a.size() && j < b.size()) {
        if (digit(a[i]) && digit(b[j])) {
            const auto ai = i, bj = j;
            while (i < a.size() && digit(a[i])) ++i;
            while (j < b.size() && digit(b[j])) ++j;
            auto az = ai, bz = bj;
            while (az < i && a[az] == L'0') ++az;
            while (bz < j && b[bz] == L'0') ++bz;
            if (i - az != j - bz) return i - az < j - bz ? -1 : 1;
            const auto order = a.substr(az, i - az).compare(b.substr(bz, j - bz));
            if (order) return order;
        } else {
            if (a[i] != b[j]) return a[i] < b[j] ? -1 : 1;
            ++i; ++j;
        }
    }
    if (i != a.size() || j != b.size()) return i == a.size() ? -1 : 1;
    return a.compare(b);
}

} // namespace

void FileListModel::set_entries(std::vector<FileEntry> entries)
{
    preserve_order_ = false;
    const auto old_selection = selected_;
    // The old visible indices refer to the old vector, which may be larger.
    visible_.clear();
    focus_row_ = anchor_row_ = -1;
    entries_ = std::move(entries);
    for (auto &entry : entries_) if (entry.identity.empty()) entry.identity = path::to_utf8(path::normalize(entry.path));
    rebuild();
    restore_selection(old_selection);
}

void FileListModel::set_natural_sort(bool enabled)
{
    if (natural_sort_ == enabled) return;
    natural_sort_ = enabled;
    preserve_order_ = false;
    rebuild();
}

int FileListModel::find_prefix(std::string_view prefix, std::size_t start_row) const
{
    if (prefix.empty() || visible_.empty()) return -1;
    const auto folded = lower_utf8(prefix);
    for (std::size_t offset = 0; offset < visible_.size(); ++offset) {
        const auto row = (start_row + offset) % visible_.size();
        if (lower_utf8(entries_[visible_[row]].name).starts_with(folded))
            return static_cast<int>(row);
    }
    return -1;
}

void FileListModel::replace_snapshot(std::vector<FileEntry> entries, bool append_new_items)
{
    std::unordered_set<std::string> incoming;
    incoming.reserve(entries.size());
    for (auto &entry : entries) {
        if (entry.identity.empty()) entry.identity = path::to_utf8(path::normalize(entry.path));
        incoming.insert(entry.identity);
    }
    std::vector<std::filesystem::path> removed;
    for (const auto &entry : entries_)
        if (!incoming.contains(entry_key(entry))) removed.push_back(entry.path);
    apply_changes(std::move(entries), removed, append_new_items);
}

void FileListModel::apply_changes(std::vector<FileEntry> updates,
                                const std::vector<std::filesystem::path> &removed,
                                bool append_new_items)
{
    const auto old_selection = selected_;
    const auto focused = visible_entry(focus_row_ >= 0 ? focus_row_ : visible_.size());
    const auto focus_key = focused ? entry_key(*focused) : std::string{};
    std::unordered_set<std::string> deleted;
    for (const auto &item : removed) deleted.insert(path::to_utf8(path::normalize(item)));
    // Keep the displayed order, including earlier appended items. The rest of
    // the snapshot contains filtered/hidden rows and must be retained as well.
    std::vector<std::size_t> order;
    order.reserve(entries_.size());
    if (preserve_order_) {
        // A filtered-out row still owns its place in the frozen full order.
        for (std::size_t i = 0; i < entries_.size(); ++i) order.push_back(i);
    } else {
        order = visible_;
        std::vector<bool> seen(entries_.size());
        for (auto index : visible_) seen[index] = true;
        for (std::size_t i = 0; i < entries_.size(); ++i) if (!seen[i]) order.push_back(i);
    }
    std::vector<FileEntry> next;
    next.reserve(entries_.size() + updates.size());
    std::unordered_map<std::string, std::size_t> indices;
    indices.reserve(entries_.size() + updates.size());
    for (auto index : order) {
        auto &entry = entries_[index];
        const auto key = entry_key(entry);
        if (deleted.contains(key)) continue;
        indices.emplace(key, next.size());
        next.push_back(std::move(entry));
    }
    for (auto &entry : updates) {
        if (entry.identity.empty()) entry.identity = path::to_utf8(path::normalize(entry.path));
        if (const auto found = indices.find(entry.identity); found != indices.end())
            next[found->second] = std::move(entry);
        else {
            indices.emplace(entry.identity, next.size());
            next.push_back(std::move(entry));
        }
    }
    entries_ = std::move(next);
    preserve_order_ = append_new_items;
    visible_.clear();
    focus_row_ = anchor_row_ = -1;
    if (append_new_items) {
        ++layout_revision_;
        const auto terms = compile_filter(filter_);
        for (std::size_t i = 0; i < entries_.size(); ++i)
            if ((show_hidden_ || !entries_[i].hidden)
                && (terms.empty() || matches_terms(lower_utf8(entries_[i].name), terms)))
                visible_.push_back(i);
    } else rebuild();
    entry_rows_.assign(entries_.size(), -1);
    for (std::size_t row = 0; row < visible_.size(); ++row)
        entry_rows_[visible_[row]] = static_cast<int>(row);
    restore_selection(old_selection);
    focus_row_ = visible_.empty() ? -1 : 0;
    for (std::size_t row = 0; row < visible_.size(); ++row)
        if (entry_key(entries_[visible_[row]]) == focus_key) { focus_row_ = static_cast<int>(row); break; }
    anchor_row_ = focus_row_;
}

void FileListModel::rename_entry(const std::filesystem::path &old_path, FileEntry entry, bool append_new_items)
{
    const auto key = path::to_utf8(path::normalize(old_path));
    if (entry.identity.empty()) entry.identity = path::to_utf8(path::normalize(entry.path));
    const auto new_key = entry.identity;
    const bool selected = selected_.erase(key) != 0;
    for (auto &old : entries_) if (entry_key(old) == key) { old = std::move(entry); break; }
    if (selected) selected_.insert(new_key);
    // apply_changes builds a stable physical order from the current visible order.
    apply_changes({}, {}, append_new_items);
}

void FileListModel::clear_entries()
{
    preserve_order_ = false;
    ++layout_revision_;
    end_marquee_selection();
    entries_.clear();
    visible_.clear();
    entry_rows_.clear();
    selected_.clear();
    selected_bytes_ = 0;
    focus_row_ = -1;
    anchor_row_ = -1;
}

void FileListModel::append_entries(std::vector<FileEntry> entries)
{
    const auto begin = entries_.size();
    for (auto &entry : entries) if (entry.identity.empty()) entry.identity = path::to_utf8(path::normalize(entry.path));
    entries_.insert(entries_.end(),
                    std::make_move_iterator(entries.begin()),
                    std::make_move_iterator(entries.end()));
    entry_rows_.resize(entries_.size(), -1);
    const auto terms = compile_filter(filter_);
    for (std::size_t i = begin; i < entries_.size(); ++i) {
        if ((show_hidden_ || !entries_[i].hidden)
            && (terms.empty() || matches_terms(lower_utf8(entries_[i].name), terms))) {
            entry_rows_[i] = static_cast<int>(visible_.size());
            visible_.push_back(i);
        }
    }
    if (focus_row_ < 0 && !visible_.empty()) {
        focus_row_ = 0;
    }
}

void FileListModel::finalize_entries()
{
    preserve_order_ = false;
    rebuild();
}

void FileListModel::set_filter(std::string filter)
{
    filter_ = std::move(filter);
    rebuild();
}

void FileListModel::set_sort(SortColumn column, bool ascending)
{
    sort_column_ = column;
    ascending_ = ascending;
    preserve_order_ = false;
    rebuild();
}

void FileListModel::set_display_options(bool show_hidden, bool folders_first)
{
    if (show_hidden_ == show_hidden && folders_first_ == folders_first) return;
    if (folders_first_ != folders_first) preserve_order_ = false;
    show_hidden_ = show_hidden;
    folders_first_ = folders_first;
    rebuild();
    // Items hidden by an option must not remain selected for file operations.
    std::unordered_set<std::string> visible_keys;
    for (const auto index : visible_) visible_keys.insert(entry_key(entries_[index]));
    std::erase_if(selected_, [&](const auto &key) { return !visible_keys.contains(key); });
    selected_bytes_ = 0;
    std::unordered_set<std::string> counted;
    for (const auto &entry : entries_)
        if (!entry.directory && selected_.contains(entry_key(entry)) && counted.insert(entry_key(entry)).second)
            selected_bytes_ += entry.size;
    anchor_row_ = focus_row_;
}

const FileEntry *FileListModel::visible_entry(std::size_t row) const
{
    return row < visible_.size() ? &entries_[visible_[row]] : nullptr;
}

std::uintmax_t FileListModel::visible_bytes() const
{
    std::uintmax_t result = 0;
    for (auto index : visible_) {
        if (!entries_[index].directory) {
            result += entries_[index].size;
        }
    }
    return result;
}

bool FileListModel::set_directory_size(std::size_t index, std::uintmax_t bytes, bool complete)
{
    if (index >= entries_.size() || !entries_[index].directory) return false;
    entries_[index].directory_size = bytes;
    entries_[index].directory_size_complete = complete;
    return true;
}

void FileListModel::clear_directory_sizes()
{
    for (auto &entry : entries_) entry.directory_size.reset();
}

void FileListModel::clear_directory_size(std::size_t index)
{
    if (index < entries_.size()) entries_[index].directory_size.reset();
}

int FileListModel::visible_row_for_entry(std::size_t index) const
{
    return index < entry_rows_.size() ? entry_rows_[index] : -1;
}

void FileListModel::select_only(std::size_t row)
{
    selected_.clear();
    selected_bytes_ = 0;
    if (const auto *entry = visible_entry(row)) {
        selected_.insert(entry_key(*entry));
        selected_bytes_ = entry->directory ? 0 : entry->size;
        focus_row_ = static_cast<int>(row);
        anchor_row_ = focus_row_;
    }
}

void FileListModel::toggle_selection(std::size_t row)
{
    if (const auto *entry = visible_entry(row)) {
        const auto key = entry_key(*entry);
        if (!selected_.erase(key)) {
            selected_.insert(key);
            if (!entry->directory) selected_bytes_ += entry->size;
        } else if (!entry->directory) selected_bytes_ -= entry->size;
        focus_row_ = static_cast<int>(row);
        anchor_row_ = focus_row_;
    }
}

void FileListModel::select_range(std::size_t row)
{
    if (visible_.empty()) {
        return;
    }
    const int target = static_cast<int>(std::min(row, visible_.size() - 1));
    if (anchor_row_ < 0) {
        anchor_row_ = focus_row_ >= 0 ? focus_row_ : target;
    }
    selected_.clear();
    selected_bytes_ = 0;
    const int first = std::min(anchor_row_, target);
    const int last = std::max(anchor_row_, target);
    for (int i = first; i <= last; ++i) {
        const auto &entry = entries_[visible_[i]];
        if (selected_.insert(entry_key(entry)).second && !entry.directory) selected_bytes_ += entry.size;
    }
    focus_row_ = target;
}

void FileListModel::select_interval(std::size_t first, std::size_t last,
                                    bool additive)
{
    if (!additive) { selected_.clear(); selected_bytes_ = 0; }
    if (visible_.empty()) {
        focus_row_ = -1;
        anchor_row_ = -1;
        return;
    }
    first = std::min(first, visible_.size() - 1);
    last = std::min(last, visible_.size() - 1);
    if (first > last) std::swap(first, last);
    for (std::size_t row = first; row <= last; ++row) {
        const auto &entry = entries_[visible_[row]];
        if (selected_.insert(entry_key(entry)).second && !entry.directory) selected_bytes_ += entry.size;
    }
    focus_row_ = static_cast<int>(last);
    anchor_row_ = static_cast<int>(first);
}

void FileListModel::begin_marquee_selection(bool additive)
{
    marquee_base_ = additive ? selected_ : std::unordered_set<std::string>{};
    selected_ = marquee_base_;
    if (!additive) selected_bytes_ = 0;
    marquee_active_ = true;
    if (!additive) {
        focus_row_ = -1;
        anchor_row_ = -1;
    }
}

bool FileListModel::update_marquee_selection(std::size_t row, bool intersects_name)
{
    if (!marquee_active_) return false;
    const auto *entry = visible_entry(row);
    if (!entry) return false;
    const auto key = entry_key(*entry);
    if (intersects_name || marquee_base_.contains(key)) {
        if (!selected_.insert(key).second) return false;
        if (!entry->directory) selected_bytes_ += entry->size;
        focus_row_ = static_cast<int>(row);
        if (anchor_row_ < 0) anchor_row_ = focus_row_;
        return true;
    }
    if (!selected_.erase(key)) return false;
    if (!entry->directory) selected_bytes_ -= entry->size;
    return true;
}

void FileListModel::end_marquee_selection()
{
    marquee_active_ = false;
    marquee_base_.clear();
}

void FileListModel::select_all()
{
    selected_.clear();
    selected_bytes_ = 0;
    for (auto index : visible_) {
        const auto &entry = entries_[index];
        if (selected_.insert(entry_key(entry)).second && !entry.directory) selected_bytes_ += entry.size;
    }
    if (!visible_.empty()) {
        focus_row_ = 0;
        anchor_row_ = 0;
    }
}

void FileListModel::clear_selection()
{
    selected_.clear();
    selected_bytes_ = 0;
    focus_row_ = -1;
    anchor_row_ = -1;
}

bool FileListModel::is_selected(std::size_t row) const
{
    const auto *entry = visible_entry(row);
    return entry && selected_.contains(entry_key(*entry));
}

std::vector<std::filesystem::path> FileListModel::selected_paths() const
{
    std::vector<std::filesystem::path> result;
    if (selected_.empty()) return result;
    std::unordered_set<std::string> seen;
    for (const auto &entry : entries_) {
        if (!selected_.contains(entry_key(entry))) continue;
        const auto normalized = path::to_utf8(path::normalize(entry.path));
        if (selected_.contains(entry_key(entry)) && seen.insert(normalized).second) {
            result.push_back(entry.path);
        }
    }
    return result;
}

void FileListModel::set_focus_row(int row)
{
    if (visible_.empty()) {
        focus_row_ = -1;
        return;
    }
    focus_row_ = std::clamp(row, 0, static_cast<int>(visible_.size()) - 1);
}

bool FileListModel::matches_filter(std::string_view name, std::string_view expression)
{
    return compile_name_filter(expression)(name);
}

std::function<bool(std::string_view)> FileListModel::compile_name_filter(std::string_view expression)
{
    if (expression.empty() || expression == "*") return [](std::string_view) { return true; };
    return [terms = compile_filter(expression)](std::string_view name) {
        return matches_terms(lower_utf8(name), terms);
    };
}

FileListSelection FileListModel::selection_state() const
{
    FileListSelection state;
    state.selected.assign(selected_.begin(), selected_.end());
    if (const auto *entry = visible_entry(focus_row_)) state.focus = entry_key(*entry);
    if (const auto *entry = visible_entry(anchor_row_)) state.anchor = entry_key(*entry);
    return state;
}

void FileListModel::restore_selection_state(const FileListSelection &state)
{
    restore_selection(std::unordered_set<std::string>(state.selected.begin(), state.selected.end()));
    focus_row_ = visible_.empty() ? -1 : 0;
    anchor_row_ = -1;
    for (std::size_t row = 0; row < visible_.size(); ++row) {
        const auto &key = entry_key(entries_[visible_[row]]);
        if (key == state.focus) focus_row_ = static_cast<int>(row);
        if (key == state.anchor) anchor_row_ = static_cast<int>(row);
    }
    if (anchor_row_ < 0) anchor_row_ = focus_row_;
}

void FileListModel::rebuild()
{
    ++layout_revision_;
    const auto old_focus_path = focus_row_ >= 0 && static_cast<std::size_t>(focus_row_) < visible_.size()
        ? entry_key(entries_[visible_[focus_row_]]) : std::string{};
    visible_.clear();
    visible_.reserve(entries_.size());
    std::vector<std::wstring> folded_names(entries_.size());
    std::vector<std::wstring> volume_sort_keys(entries_.size());
    std::vector<std::wstring> folded_types;
    const auto filter_terms = compile_filter(filter_);
    if (sort_column_ == SortColumn::Type) {
        folded_types.resize(entries_.size());
    }
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        folded_names[i] = lower_utf8(entries_[i].name);
        if (entries_[i].volume) volume_sort_keys[i] = volume_sort_key(entries_[i]);
        if (!folded_types.empty()) {
            folded_types[i] = lower_utf8(entries_[i].type_name.empty()
                ? entries_[i].extension : entries_[i].type_name);
        }
        if ((show_hidden_ || !entries_[i].hidden)
            && matches_terms(folded_names[i], filter_terms)) {
            visible_.push_back(i);
        }
    }
    auto compare = [&](std::size_t ai, std::size_t bi) {
        const auto &a = entries_[ai];
        const auto &b = entries_[bi];
        if (folders_first_ && a.directory != b.directory) {
            return a.directory;
        }
        int order = 0;
        switch (sort_column_) {
        case SortColumn::Name:
            if (a.volume && b.volume) {
                order = volume_sort_keys[ai].compare(volume_sort_keys[bi]);
                if (order == 0) order = folded_names[ai].compare(folded_names[bi]);
            } else {
                order = natural_sort_ ? natural_compare(folded_names[ai], folded_names[bi])
                                      : folded_names[ai].compare(folded_names[bi]);
            }
            break;
        case SortColumn::Type:
            order = folded_types[ai].compare(folded_types[bi]);
            break;
        case SortColumn::Size:
            order = a.size < b.size ? -1 : (a.size > b.size ? 1 : 0);
            break;
        case SortColumn::SizeAll: {
            // Pending folder totals stay last in either direction.
            const bool a_ready = !a.directory || a.directory_size.has_value();
            const bool b_ready = !b.directory || b.directory_size.has_value();
            if (a_ready != b_ready) return a_ready;
            const auto a_size = a.directory ? a.directory_size.value_or(0) : a.size;
            const auto b_size = b.directory ? b.directory_size.value_or(0) : b.size;
            order = a_size < b_size ? -1 : (a_size > b_size ? 1 : 0);
            break;
        }
        case SortColumn::Modified:
            order = a.modified < b.modified ? -1 : (a.modified > b.modified ? 1 : 0);
            break;
        }
        if (order == 0) {
            order = natural_sort_ ? natural_compare(folded_names[ai], folded_names[bi])
                                  : folded_names[ai].compare(folded_names[bi]);
        }
        return ascending_ ? order < 0 : order > 0;
    };
    if (!preserve_order_) std::stable_sort(visible_.begin(), visible_.end(), compare);
    entry_rows_.assign(entries_.size(), -1);
    for (std::size_t row = 0; row < visible_.size(); ++row) {
        entry_rows_[visible_[row]] = static_cast<int>(row);
    }
    focus_row_ = visible_.empty() ? -1 : 0;
    if (!old_focus_path.empty()) {
        for (std::size_t row = 0; row < visible_.size(); ++row) {
            if (entry_key(entries_[visible_[row]]) == old_focus_path) {
                focus_row_ = static_cast<int>(row);
                break;
            }
        }
    }
}

void FileListModel::restore_selection(const std::unordered_set<std::string> &paths)
{
    selected_.clear();
    selected_bytes_ = 0;
    if (paths.empty()) return;
    for (const auto &entry : entries_) {
        const auto &key = entry_key(entry);
        if (paths.contains(key)) {
            if (selected_.insert(key).second && !entry.directory) selected_bytes_ += entry.size;
        }
    }
}

std::string format_file_size(std::uintmax_t bytes)
{
    static constexpr const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(units)) {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream out;
    if (unit == 0) {
        out << bytes;
    } else {
        out << std::fixed << std::setprecision(value < 10.0 ? 1 : 0) << value;
    }
    out << ' ' << units[unit];
    return out.str();
}

std::string format_total_size(const FileEntry &entry)
{
    if (entry.grep_result || entry.shell_item) return {};
    if (entry.directory && entry.symlink) return "—";
    if (!entry.directory) return format_file_size(entry.size);
    if (!entry.directory_size) return "…";
    return (entry.directory_size_complete ? "" : "≥ ")
        + format_file_size(*entry.directory_size);
}

std::string format_file_time(std::filesystem::file_time_type value)
{
    if (value == std::filesystem::file_time_type{}) {
        return {};
    }
    using namespace std::chrono;
    const auto system_time = time_point_cast<system_clock::duration>(
        value - std::filesystem::file_time_type::clock::now() + system_clock::now());
    const std::time_t raw = system_clock::to_time_t(system_time);
    std::tm local{};
#if defined(_MSC_VER)
    localtime_s(&local, &raw);
#else
    localtime_r(&raw, &local);
#endif
    std::ostringstream out;
    out << std::put_time(&local, "%Y/%m/%d %H:%M");
    return out.str();
}

} // namespace pbfiler
