#pragma once

#include "core/file_entry.h"
#include <functional>

namespace pbfiler::platform {
// Enumeration owns its COM apartment and reports entries on the caller's worker
// thread. Returning false from on_entry cancels without publishing stale data.
void enumerate_shell_folder(const std::filesystem::path &directory, bool include_hidden,
    const std::function<bool(FileEntry)> &on_entry, std::string &error);
bool shell_namespace_is_folder(const std::filesystem::path &target);
std::string shell_namespace_name(const std::filesystem::path &target);
std::filesystem::path shell_namespace_parent(const std::filesystem::path &target);
}
