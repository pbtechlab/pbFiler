#pragma once

#include "script/script_host.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace pbfiler::script {

enum class DiagnosticSeverity { Info, Warning, Error };

struct MacroDiagnostic {
    DiagnosticSeverity severity = DiagnosticSeverity::Warning;
    std::filesystem::path path;
    std::size_t line = 0;
    std::string message;
};

struct MacroDescriptor {
    std::filesystem::path path;
    ScriptLanguage language = ScriptLanguage::Lua;
    std::string name;
    std::string menu;
    std::string key;
    std::string description;
    std::string context_parent;
    bool enabled = true;
    std::vector<MacroDiagnostic> diagnostics;
};

struct MacroRegistrySnapshot {
    std::vector<MacroDescriptor> macros;
    std::vector<MacroDiagnostic> diagnostics;
};

struct MacroParseLimits {
    std::size_t maximum_header_bytes = 64 * 1024;
    std::size_t maximum_header_lines = 256;
};

// MacroRegistry performs filesystem and text parsing only. It never owns a
// ScriptHost or calls an engine factory, so refreshing a menu has zero VM
// initialization cost.
class MacroRegistry {
public:
    explicit MacroRegistry(std::vector<std::filesystem::path> roots,
                           MacroParseLimits limits = {});

    MacroRegistrySnapshot scan() const;
    static std::optional<ScriptLanguage> language_for_path(
        const std::filesystem::path &path);
    static MacroDescriptor parse_file(const std::filesystem::path &path,
                                      ScriptLanguage language,
                                      MacroParseLimits limits = {});

private:
    std::vector<std::filesystem::path> roots_;
    MacroParseLimits limits_;
};

} // namespace pbfiler::script
