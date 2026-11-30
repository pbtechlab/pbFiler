#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pbfiler::platform {
// Split a bookmark's argument string without executing shell substitutions.
inline std::optional<std::vector<std::string>> split_launch_arguments(std::string_view text)
{
    std::vector<std::string> result;
    std::string argument;
    char quote = 0;
    bool started = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '\\' && quote != '\'') {
            if (++i == text.size()) return {};
            argument += text[i];
            started = true;
        } else if (quote) {
            if (ch == quote) quote = 0;
            else argument += ch;
        } else if (ch == '\'' || ch == '"') {
            quote = ch;
            started = true;
        } else if (ch == ' ' || ch == '\t' || ch == '\n') {
            if (started) { result.push_back(std::move(argument)); argument.clear(); started = false; }
        } else {
            argument += ch;
            started = true;
        }
    }
    if (quote) return {};
    if (started) result.push_back(std::move(argument));
    return result;
}
}
