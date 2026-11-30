#include "script/macro_registry.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

namespace pbfiler::script {
namespace {

std::string_view trim(std::string_view value)
{
    while (!value.empty()
           && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty()
           && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    return value;
}

std::string lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
    return value;
}

bool starts_with(std::string_view value, std::string_view prefix)
{
    return value.size() >= prefix.size()
        && value.substr(0, prefix.size()) == prefix;
}

struct CommentLine {
    bool comment = false;
    std::string_view body;
};

CommentLine comment_body(std::string_view line, bool &block_comment)
{
    line = trim(line);
    if (block_comment) {
        if (starts_with(line, "*")) {
            line.remove_prefix(1);
        }
        if (const auto end = line.find("*/"); end != std::string_view::npos) {
            line = line.substr(0, end);
            block_comment = false;
        }
        return {true, trim(line)};
    }
    if (starts_with(line, "/*")) {
        line.remove_prefix(2);
        block_comment = true;
        if (const auto end = line.find("*/"); end != std::string_view::npos) {
            line = line.substr(0, end);
            block_comment = false;
        }
        return {true, trim(line)};
    }
    for (const auto prefix : {std::string_view("--"), std::string_view("//"),
                              std::string_view("#"), std::string_view(";")}) {
        if (starts_with(line, prefix)) {
            line.remove_prefix(prefix.size());
            return {true, trim(line)};
        }
    }
    return {};
}

void add_diagnostic(MacroDescriptor &descriptor, DiagnosticSeverity severity,
                    std::size_t line, std::string message)
{
    descriptor.diagnostics.push_back(
        {severity, descriptor.path, line, std::move(message)});
    if (severity == DiagnosticSeverity::Error) {
        descriptor.enabled = false;
    }
}

bool assign_metadata(MacroDescriptor &descriptor, std::string_view key,
                     std::string_view value, std::size_t line)
{
    std::string *target = nullptr;
    if (key == "name") {
        target = &descriptor.name;
    } else if (key == "menu") {
        target = &descriptor.menu;
    } else if (key == "key") {
        target = &descriptor.key;
    } else if (key == "context-parent") {
        target = &descriptor.context_parent;
    } else if (key == "desc") {
        target = &descriptor.description;
    } else {
        return false;
    }
    if (!target->empty()) {
        add_diagnostic(descriptor, DiagnosticSeverity::Warning, line,
                       "duplicate @" + std::string(key) + " metadata ignored");
        return true;
    }
    *target = std::string(trim(value));
    if (target->empty()) {
        add_diagnostic(descriptor, DiagnosticSeverity::Warning, line,
                       "empty @" + std::string(key) + " metadata ignored");
    }
    return true;
}

std::string stable_path_key(const std::filesystem::path &path)
{
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) {
        absolute = path;
    }
    return absolute.lexically_normal().generic_string();
}

} // namespace

MacroRegistry::MacroRegistry(std::vector<std::filesystem::path> roots,
                             MacroParseLimits limits)
    : roots_(std::move(roots)), limits_(limits)
{
}

std::optional<ScriptLanguage> MacroRegistry::language_for_path(
    const std::filesystem::path &path)
{
    const auto extension = lower_ascii(path.extension().string());
    if (extension == ".lua") {
        return ScriptLanguage::Lua;
    }
    if (extension == ".js" || extension == ".mjs" || extension == ".cjs") {
        return ScriptLanguage::JavaScript;
    }
    if (extension == ".py" || extension == ".pyw") {
        return ScriptLanguage::Python;
    }
    return std::nullopt;
}

MacroDescriptor MacroRegistry::parse_file(const std::filesystem::path &path,
                                          ScriptLanguage language,
                                          MacroParseLimits limits)
{
    MacroDescriptor descriptor;
    descriptor.path = path;
    descriptor.language = language;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        descriptor.name = path.stem().string();
        add_diagnostic(descriptor, DiagnosticSeverity::Error, 0,
                       "macro file could not be opened");
        return descriptor;
    }

    std::size_t bytes = 0;
    std::size_t line_number = 0;
    bool block_comment = false;
    std::string line;
    while (line_number < limits.maximum_header_lines && std::getline(input, line)) {
        ++line_number;
        bytes += line.size() + 1;
        if (bytes > limits.maximum_header_bytes) {
            add_diagnostic(descriptor, DiagnosticSeverity::Warning, line_number,
                           "macro metadata header exceeded the byte limit");
            break;
        }
        if (line_number == 1 && line.size() >= 3
            && static_cast<unsigned char>(line[0]) == 0xef
            && static_cast<unsigned char>(line[1]) == 0xbb
            && static_cast<unsigned char>(line[2]) == 0xbf) {
            line.erase(0, 3);
        }
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto stripped = trim(line);
        if (stripped.empty()) {
            continue;
        }
        const auto comment = comment_body(stripped, block_comment);
        if (!comment.comment) {
            break;
        }
        const auto at = comment.body.find('@');
        if (at == std::string_view::npos) {
            continue;
        }
        auto metadata = comment.body.substr(at + 1);
        std::size_t key_length = 0;
        while (key_length < metadata.size()
               && (std::isalnum(static_cast<unsigned char>(metadata[key_length]))
                   || metadata[key_length] == '_' || metadata[key_length] == '-')) {
            ++key_length;
        }
        if (!key_length) {
            continue;
        }
        const auto key = lower_ascii(std::string(metadata.substr(0, key_length)));
        assign_metadata(descriptor, key, metadata.substr(key_length), line_number);
    }
    if (line_number == limits.maximum_header_lines && input) {
        add_diagnostic(descriptor, DiagnosticSeverity::Warning, line_number,
                       "macro metadata header exceeded the line limit");
    }
    if (descriptor.name.empty()) {
        descriptor.name = path.stem().string();
    }
    return descriptor;
}

MacroRegistrySnapshot MacroRegistry::scan() const
{
    MacroRegistrySnapshot snapshot;
    std::set<std::string> seen;
    for (const auto &root : roots_) {
        std::error_code error;
        if (!std::filesystem::is_directory(root, error)) {
            // A user macro directory is optional and normally does not exist
            // until the user adds their first macro. Treat that state as an
            // empty search root, not as a scan failure shown in the UI.
            if (error == std::errc::no_such_file_or_directory) {
                continue;
            }
            if (error) {
                snapshot.diagnostics.push_back({DiagnosticSeverity::Warning,
                    root, 0, "macro directory could not be inspected: "
                        + error.message()});
            }
            continue;
        }
        std::filesystem::recursive_directory_iterator iterator(
            root, std::filesystem::directory_options::skip_permission_denied, error);
        const std::filesystem::recursive_directory_iterator end;
        if (error) {
            snapshot.diagnostics.push_back({DiagnosticSeverity::Warning,
                root, 0, "macro directory could not be enumerated: "
                    + error.message()});
            continue;
        }
        while (iterator != end) {
            const auto entry = *iterator;
            iterator.increment(error);
            if (error) {
                snapshot.diagnostics.push_back({DiagnosticSeverity::Warning,
                    entry.path(), 0, "macro directory entry was skipped: "
                        + error.message()});
                error.clear();
            }
            std::error_code type_error;
            if (!entry.is_regular_file(type_error)) {
                continue;
            }
            const auto language = language_for_path(entry.path());
            if (!language) {
                continue;
            }
            const auto key = stable_path_key(entry.path());
            if (!seen.insert(key).second) {
                continue;
            }
            snapshot.macros.push_back(parse_file(entry.path(), *language, limits_));
        }
    }
    std::sort(snapshot.macros.begin(), snapshot.macros.end(),
        [](const MacroDescriptor &left, const MacroDescriptor &right) {
            if (left.menu != right.menu) {
                return left.menu < right.menu;
            }
            if (left.name != right.name) {
                return left.name < right.name;
            }
            return left.path.generic_string() < right.path.generic_string();
        });
    return snapshot;
}

} // namespace pbfiler::script
