#include "core/key_bindings.h"

#include <algorithm>
#include <cctype>

namespace pbfiler {
namespace {

std::string trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

std::string folded(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string canonical_key(std::string value)
{
    const auto lower = folded(trim(value));
    static const std::unordered_map<std::string, std::string> names = {
        {"up", "Up"}, {"down", "Down"}, {"left", "Left"}, {"right", "Right"},
        {"home", "Home"}, {"end", "End"}, {"enter", "Enter"}, {"return", "Enter"},
        {"backspace", "Backspace"}, {"delete", "Delete"}, {"del", "Delete"},
        {"menu", "Menu"}, {"space", "Space"}, {"tab", "Tab"}, {"escape", "Escape"},
        {"esc", "Escape"},
    };
    if (const auto found = names.find(lower); found != names.end()) {
        return found->second;
    }
    if (lower.size() >= 2 && lower.size() <= 3 && lower.front() == 'f'
        && std::all_of(lower.begin() + 1, lower.end(), [](unsigned char ch) {
               return std::isdigit(ch) != 0;
           })) {
        const auto number = std::stoi(lower.substr(1));
        if (number >= 1 && number <= 24) {
            return "F" + std::to_string(number);
        }
    }
    if (lower.size() == 1 && static_cast<unsigned char>(lower.front()) >= 0x21
        && static_cast<unsigned char>(lower.front()) <= 0x7E) {
        return std::string(1, static_cast<char>(std::toupper(
            static_cast<unsigned char>(lower.front()))));
    }
    return {};
}

void add(std::unordered_map<std::string, KeyStroke> &target,
         std::string command, std::string shortcut)
{
    if (auto parsed = parse_key_stroke(shortcut)) {
        target.emplace(std::move(command), std::move(*parsed));
    }
}

} // namespace

std::optional<KeyStroke> parse_key_stroke(std::string_view text)
{
    KeyStroke result;
    std::size_t start = 0;
    while (start <= text.size()) {
        const auto separator = text.find('+', start);
        const auto token = trim(text.substr(start,
            separator == std::string_view::npos ? text.size() - start : separator - start));
        const auto lower = folded(token);
        if (lower == "ctrl" || lower == "control" || lower == "cmdorctrl"
            || lower == "cmd" || lower == "command" || token == "⌘") {
            if (result.control) return std::nullopt;
            result.control = true;
        } else if (lower == "shift") {
            if (result.shift) return std::nullopt;
            result.shift = true;
        } else if (lower == "alt" || lower == "option") {
            if (result.alt) return std::nullopt;
            result.alt = true;
        } else {
            if (!result.key.empty()) return std::nullopt;
            result.key = canonical_key(token);
            if (result.key.empty()) return std::nullopt;
        }
        if (separator == std::string_view::npos) break;
        start = separator + 1;
    }
    return result.key.empty() ? std::nullopt : std::optional<KeyStroke>(std::move(result));
}

std::string format_key_stroke(const KeyStroke &stroke)
{
    std::string result;
    auto append = [&](std::string_view part) {
        if (!result.empty()) result += '+';
        result += part;
    };
    if (stroke.control) append("Ctrl");
    if (stroke.shift) append("Shift");
    if (stroke.alt) append("Alt");
    append(stroke.key);
    return result;
}

std::optional<std::string> normalize_mouse_gesture(std::string_view text)
{
    std::string input = folded(trim(text));
    for (const auto &[arrow, direction] : std::vector<std::pair<std::string, std::string>>{
            {"↑", "up,"}, {"↓", "down,"}, {"←", "left,"}, {"→", "right,"}}) {
        std::size_t at = 0;
        while ((at = input.find(arrow, at)) != std::string::npos) {
            input.replace(at, arrow.size(), direction);
            at += direction.size();
        }
    }
    if (input.empty()) return std::string();
    std::vector<std::string> directions;
    std::string token;
    auto append = [&]() {
        if (token.empty()) return true;
        if (token == "u") token = "up";
        if (token == "d") token = "down";
        if (token == "l") token = "left";
        if (token == "r") token = "right";
        if (token != "up" && token != "down" && token != "left" && token != "right") return false;
        if (directions.empty() || directions.back() != token) directions.push_back(token);
        token.clear();
        return directions.size() <= 8;
    };
    for (const auto ch : input) {
        if (ch == ',' || ch == ' ' || ch == '-' || ch == '>') {
            if (!append()) return std::nullopt;
        } else token += ch;
    }
    if (!append() || directions.empty()) return std::nullopt;
    std::string result;
    for (const auto &direction : directions) {
        if (!result.empty()) result += ',';
        result += direction;
    }
    return result;
}

KeyBindings::KeyBindings()
{
    add(bindings_, "navigation.back", "Alt+Left");
    add(bindings_, "navigation.forward", "Alt+Right");
    add(bindings_, "navigation.up", "Backspace");
    add(bindings_, "selection.up", "Up");
    add(bindings_, "selection.down", "Down");
    add(bindings_, "selection.home", "Home");
    add(bindings_, "selection.end", "End");
    add(bindings_, "selection.open", "Enter");
    add(bindings_, "selection.open-folder-tab", "Ctrl+Enter");
    add(bindings_, "selection.all", "Ctrl+A");
    add(bindings_, "file.context", "Shift+F10");
    add(bindings_, "file.copy", "Ctrl+C");
    add(bindings_, "file.cut", "Ctrl+X");
    add(bindings_, "file.paste", "Ctrl+V");
    add(bindings_, "file.undo", "Ctrl+Z");
    add(bindings_, "file.redo", "Ctrl+Y");
    add(bindings_, "file.delete", "Delete");
    add(bindings_, "file.rename", "F2");
    add(bindings_, "file.refresh", "F5");
    add(bindings_, "file.search", "Ctrl+F");
    add(bindings_, "sidebar.files", "Ctrl+1");
    add(bindings_, "sidebar.bookmarks", "Ctrl+2");
    add(bindings_, "file.grep", "Ctrl+Shift+G");
    add(bindings_, "file.bulk-rename", "Ctrl+Shift+R");
    add(bindings_, "bookmark.add", "Ctrl+D");
    add(bindings_, "tab.new", "Ctrl+T");
    add(bindings_, "tab.close", "Ctrl+W");
}

void KeyBindings::apply_overrides(
    const std::unordered_map<std::string, std::string> &overrides)
{
    for (const auto &[command, shortcut] : overrides) {
        if (shortcut.empty()) {
            bindings_.erase(command);
        } else if (auto parsed = parse_key_stroke(shortcut)) {
            bindings_[command] = std::move(*parsed);
        }
    }
}

std::optional<std::string> KeyBindings::command_for(const KeyStroke &stroke) const
{
    for (const auto &[command, binding] : bindings_) {
        if (binding == stroke) {
            return command;
        }
    }
    if (stroke.key == "Z" && stroke.control && stroke.shift && !stroke.alt
        && bindings_.contains("file.redo")) return "file.redo";
    return std::nullopt;
}

std::optional<KeyStroke> KeyBindings::binding_for(std::string_view command) const
{
    if (const auto found = bindings_.find(std::string(command)); found != bindings_.end()) {
        return found->second;
    }
    return std::nullopt;
}

} // namespace pbfiler
