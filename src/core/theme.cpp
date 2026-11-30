#include "core/theme.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

namespace pbfiler {
namespace {

int hex_byte(std::string_view value, std::size_t offset)
{
    return std::stoi(std::string(value.substr(offset, 2)), nullptr, 16);
}

double linear(double value)
{
    value /= 255.0;
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

double luminance(std::string_view color)
{
    if (color.size() != 7 || color.front() != '#') {
        throw std::runtime_error("invalid color");
    }
    return 0.2126 * linear(hex_byte(color, 1))
         + 0.7152 * linear(hex_byte(color, 3))
         + 0.0722 * linear(hex_byte(color, 5));
}

} // namespace

ThemeLoader::ThemeLoader(std::vector<std::filesystem::path> search_directories)
    : search_directories_(std::move(search_directories))
{
}

ThemeData ThemeLoader::load(std::string id) const
{
    std::vector<std::string> stack;
    auto theme = load_recursive(id, stack);
    auto check = [&](const char *foreground, const char *background) {
        const auto fg = theme.colors.find(foreground);
        const auto bg = theme.colors.find(background);
        if (fg != theme.colors.end() && bg != theme.colors.end()) {
            try {
                if (contrast_ratio(fg->second, bg->second) < 4.5) {
                    theme.warnings.push_back(std::string("contrast:") + foreground + ":" + background);
                }
            } catch (...) {
                theme.warnings.push_back(std::string("color:") + foreground);
            }
        }
    };
    check("text.primary", "window.bg");
    const auto *file_background = theme.colors.contains("file-list.bg")
        ? "file-list.bg" : "list.bg";
    check("list.text", file_background);
    check("list.text.secondary", file_background);
    check("list.text.muted", file_background);
    check("list.selected.text", "list.selected");
    theme.metrics["font.size"] = std::max(13.0, theme.metrics.contains("font.size")
        ? theme.metrics["font.size"] : 13.0);
    return theme;
}

ThemeData ThemeLoader::load_recursive(const std::string &id, std::vector<std::string> &stack) const
{
    if (std::find(stack.begin(), stack.end(), id) != stack.end()) {
        throw std::runtime_error("theme inheritance cycle");
    }
    const auto source = find(id);
    if (source.empty()) {
        if (id != "light") {
            return load_recursive("light", stack);
        }
        throw std::runtime_error("light theme not found");
    }
    std::ifstream input(source, std::ios::binary);
    const auto root = nlohmann::json::parse(input);
    stack.push_back(id);
    ThemeData result;
    if (root.contains("base") && root["base"].is_string()) {
        result = load_recursive(root["base"].get<std::string>(), stack);
    }
    result.id = root.value("id", id);
    result.name = root.value("name", result.name);
    result.author = root.value("author", result.author);
    result.appearance = root.value("appearance", result.appearance);
    result.source = source;
    if (const auto colors = root.find("colors"); colors != root.end() && colors->is_object()) {
        for (auto it = colors->begin(); it != colors->end(); ++it) {
            if (it.value().is_string()) {
                result.colors[it.key()] = it.value().get<std::string>();
            }
        }
    }
    if (const auto metrics = root.find("metrics"); metrics != root.end() && metrics->is_object()) {
        for (auto it = metrics->begin(); it != metrics->end(); ++it) {
            if (it.value().is_number()) {
                result.metrics[it.key()] = it.value().get<double>();
            }
        }
    }
    if (const auto fonts = root.find("fonts"); fonts != root.end() && fonts->is_object()) {
        for (auto it = fonts->begin(); it != fonts->end(); ++it) {
            if (it.value().is_string()) {
                result.fonts[it.key()] = it.value().get<std::string>();
            }
        }
    }
    stack.pop_back();
    return result;
}

std::filesystem::path ThemeLoader::find(const std::string &id) const
{
    for (const auto &directory : search_directories_) {
        const auto candidate = directory / (id + ".json");
        if (std::filesystem::is_regular_file(candidate)) {
            return candidate;
        }
    }
    return {};
}

std::vector<ThemeData> ThemeLoader::enumerate() const
{
    std::vector<ThemeData> result;
    std::set<std::string> seen;
    for (const auto &directory : search_directories_) {
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(
                 directory, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (entry.path().extension() != ".json" || !seen.insert(entry.path().stem().string()).second) {
                continue;
            }
            try {
                result.push_back(load(entry.path().stem().string()));
            } catch (...) {
            }
        }
    }
    return result;
}

double ThemeLoader::contrast_ratio(std::string_view first, std::string_view second)
{
    const auto a = luminance(first);
    const auto b = luminance(second);
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

} // namespace pbfiler
