#include "platform/mac/finder_bridge_policy.h"

#include <unordered_set>

namespace pbfiler::platform::finder_bridge {

void Policy::reset(const std::vector<Window> &baseline)
{
    windows_.clear();
    for (const auto &window : baseline) {
        auto normalized = window;
        normalized.folder = normalized.folder.lexically_normal();
        windows_.emplace(window.id, State{normalized, normalized.folder, 0, normalized.folder.empty()});
    }
}

std::vector<Request> Policy::observe(const std::vector<Window> &windows, bool finder_active,
                                    std::uint64_t focused_open)
{
    std::vector<Request> requests;
    std::unordered_set<std::uint64_t> seen;
    for (auto window : windows) {
        seen.insert(window.id);
        window.folder = window.folder.lexically_normal();
        auto [iterator, inserted] = windows_.try_emplace(window.id);
        auto &state = iterator->second;
        if (!inserted && state.window.folder != window.folder) state.pending = 0;
        state.window = std::move(window);
        const auto &current = state.window;
        if (state.suppress) {
            if (focused_open == current.id) state.suppress = false;
            else { state.attempted = current.folder; state.pending = 0; continue; }
        }
        if (state.initial_document && !current.folder.empty()) {
            state.initial_document = false;
            state.attempted = current.folder;
        }
        if (!finder_active || !current.standard || current.minimized || current.has_sheet
            || !current.closeable || current.folder.empty() || !current.folder.is_absolute()
            || state.pending || (state.attempted == current.folder && focused_open != current.id)) continue;
        state.attempted = current.folder;
        state.pending = ++sequence_;
        requests.push_back({state.pending, current.id, current.folder});
    }
    std::erase_if(windows_, [&](const auto &item) { return !seen.contains(item.first); });
    return requests;
}

std::optional<Close> Policy::complete(const Request &request, bool opened)
{
    const auto iterator = windows_.find(request.window);
    if (iterator == windows_.end()) return std::nullopt;
    auto &state = iterator->second;
    if (state.pending != request.token) return std::nullopt;
    state.pending = 0;
    const auto &window = state.window;
    if (!opened || window.folder != request.folder || !window.standard
        || window.minimized || window.has_sheet || !window.closeable) return std::nullopt;
    return Close{request, window.tabs > 1};
}

void Policy::suppress_until_focus(std::uint64_t window)
{
    if (auto found = windows_.find(window); found != windows_.end()) found->second.suppress = true;
}
void Policy::resume(std::uint64_t window)
{
    if (auto found = windows_.find(window); found != windows_.end()) found->second.suppress = false;
}
}
