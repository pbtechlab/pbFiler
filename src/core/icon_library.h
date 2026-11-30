#pragma once
#include "core/bundled_icon_catalog.h"
#include <functional>
#include <stop_token>

namespace pbfiler {
// Invoke the operating system's curl without a shell, with cancellation.
void run_system_curl(const std::vector<std::string> &arguments, std::stop_token stop);
struct IconLibrarySpec {
    const char *directory;
    const char *version;
    const char *url;
    const char *sha512;
};
const IconLibrarySpec &icon_library_spec(IconCollection collection);
// Explicit user action only. Metadata ships with the app; artwork comes from
// a pinned upstream archive and is verified before any extraction.
void install_icon_library(IconCollection collection,
    const std::filesystem::path &metadata_directory,
    const std::filesystem::path &destination,
    std::stop_token stop, const std::function<void(std::string_view)> &progress = {});
// Also used to validate an already downloaded upstream archive offline.
void install_icon_library_archive(IconCollection collection,
    const std::filesystem::path &archive,
    const std::filesystem::path &metadata_directory,
    const std::filesystem::path &destination,
    std::stop_token stop, const std::function<void(std::string_view)> &progress = {});
}
