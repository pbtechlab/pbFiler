#include "model/pane_model.h"

#include "core/path.h"

#include <algorithm>

namespace pbfiler {

void TabState::remember_directory_view()
{
    // Keep only identities and viewport coordinates, rather than retaining
    // every scanned directory's entries and metadata in navigation history.
    if (!directory.empty() && !loading && !search_mode) {
        DirectoryViewState view{directory, files.selection_state(), scroll_x, scroll_y};
        const auto previous = std::find_if(directory_views.begin(), directory_views.end(),
            [&](const auto &item) { return path::equivalent_lexical(item.directory, directory); });
        if (previous == directory_views.end()) directory_views.push_back(std::move(view));
        else *previous = std::move(view);
    }
}

void TabState::navigate(std::filesystem::path target, bool add_history)
{
    remember_directory_view();
    scroll_x = scroll_y = 0;
    pending_directory_view.reset();
    pending_parent_item.clear();
    keep_created_order = false;
    pending_created_item.clear();
    directory = path::normalize(target);
    for (const auto &view : directory_views) {
        if (!path::equivalent_lexical(view.directory, directory)) continue;
        pending_directory_view = view;
        break;
    }
    title = path::display_name(directory);
    if (title.empty()) {
        title = path::to_utf8(directory);
    }
    error.clear();
    loading = true;
    if (!add_history) {
        return;
    }
    if (!history.empty() && path::equivalent_lexical(history[history_index], directory)) {
        return;
    }
    if (history_index + 1 < history.size()) {
        history.erase(history.begin() + static_cast<std::ptrdiff_t>(history_index + 1), history.end());
    }
    history.push_back(directory);
    history_index = history.size() - 1;
}

bool TabState::back()
{
    if (!can_back()) {
        return false;
    }
    --history_index;
    navigate(history[history_index], false);
    return true;
}

bool TabState::forward()
{
    if (!can_forward()) {
        return false;
    }
    ++history_index;
    navigate(history[history_index], false);
    return true;
}

TabState *PaneModel::active_tab()
{
    return active_index_ < tabs_.size() ? &tabs_[active_index_] : nullptr;
}

const TabState *PaneModel::active_tab() const
{
    return active_index_ < tabs_.size() ? &tabs_[active_index_] : nullptr;
}

TabState &PaneModel::new_tab(const std::filesystem::path &directory)
{
    if (full() && active_tab()) {
        return *active_tab();
    }
    TabState tab;
    tab.id = (static_cast<std::uint64_t>(index_ + 1) << 56) | next_id_++;
    tab.navigate(directory);
    tabs_.push_back(std::move(tab));
    active_index_ = tabs_.size() - 1;
    return tabs_.back();
}

bool PaneModel::close_tab(std::size_t index)
{
    if (index >= tabs_.size()) {
        return false;
    }
    if (tabs_.size() == 1 || tabs_[index].pinned) {
        return false;
    }
    return detach_tab(index);
}

bool PaneModel::detach_tab(std::size_t index)
{
    if (index >= tabs_.size()) return false;
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(index));
    if (tabs_.empty()) {
        active_index_ = 0;
    } else if (active_index_ > index) {
        --active_index_;
    } else if (active_index_ >= tabs_.size()) {
        active_index_ = tabs_.size() - 1;
    }
    return true;
}

bool PaneModel::activate(std::size_t index)
{
    if (index >= tabs_.size()) {
        return false;
    }
    active_index_ = index;
    return true;
}

bool PaneModel::activate_id(std::uint64_t id)
{
    const auto found = std::find_if(tabs_.begin(), tabs_.end(),
                                    [id](const TabState &tab) { return tab.id == id; });
    return found != tabs_.end() && activate(static_cast<std::size_t>(found - tabs_.begin()));
}

bool PaneModel::move_tab(std::size_t from, std::size_t to)
{
    if (from >= tabs_.size() || to >= tabs_.size() || from == to) {
        return false;
    }
    const auto active_id = active_tab() ? active_tab()->id : 0;
    const bool pinned = tabs_[from].pinned;
    const auto first_unpinned = static_cast<std::size_t>(std::count_if(
        tabs_.begin(), tabs_.end(), [](const TabState &tab) { return tab.pinned; }));
    if (pinned) {
        to = std::min(to, first_unpinned > 0 ? first_unpinned - 1 : 0);
    } else {
        to = std::max(to, first_unpinned);
    }
    auto moved = std::move(tabs_[from]);
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(from));
    tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
    return activate_id(active_id);
}

bool PaneModel::toggle_pin(std::size_t index)
{
    if (index >= tabs_.size()) {
        return false;
    }
    const auto id = tabs_[index].id;
    tabs_[index].pinned = !tabs_[index].pinned;
    auto tab = std::move(tabs_[index]);
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(index));
    const auto pinned_end = std::find_if(tabs_.begin(), tabs_.end(),
        [](const TabState &candidate) { return !candidate.pinned; });
    tabs_.insert(tab.pinned ? pinned_end : tabs_.end(), std::move(tab));
    return activate_id(id);
}

std::optional<std::pair<int, std::size_t>> find_folder_tab(
    std::span<const PaneModel> panes, int preferred_pane,
    const std::filesystem::path &directory)
{
    if (directory.empty()) return std::nullopt;
    const auto folder_path = [](const std::filesystem::path &value) {
        auto normalized = path::normalize(value);
        // Ignore a trailing separator, while preserving drive and UNC roots.
        while (normalized.has_relative_path() && normalized.filename().empty())
            normalized = normalized.parent_path();
        return normalized;
    };
    const auto requested = folder_path(directory);
    const auto search = [&](int pane) -> std::optional<std::pair<int, std::size_t>> {
        if (pane < 0 || static_cast<std::size_t>(pane) >= panes.size()) return std::nullopt;
        const auto &model = panes[pane];
        const auto matches = [&](std::size_t index) {
            const auto &tab = model.tabs()[index];
            return !tab.search_mode && !tab.grep_mode
                && path::equivalent_lexical(folder_path(tab.directory), requested);
        };
        if (model.active_index() < model.tabs().size() && matches(model.active_index()))
            return std::pair{pane, model.active_index()};
        for (std::size_t index = 0; index < model.tabs().size(); ++index)
            if (matches(index)) return std::pair{pane, index};
        return std::nullopt;
    };
    if (auto found = search(preferred_pane)) return found;
    for (std::size_t pane = 0; pane < panes.size(); ++pane) {
        if (static_cast<int>(pane) == preferred_pane) continue;
        if (auto found = search(static_cast<int>(pane))) return found;
    }
    return std::nullopt;
}

} // namespace pbfiler
