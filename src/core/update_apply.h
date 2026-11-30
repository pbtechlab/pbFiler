#pragma once

#include "core/update_metadata.h"

#include <filesystem>
#include <stop_token>
#include <string>

namespace pbfiler::update {

struct PreparedUpdate {
    Distribution distribution = Distribution::Unknown;
    std::filesystem::path staging_directory;
    std::filesystem::path payload;
    std::filesystem::path target;
    std::filesystem::path restart_executable;
    std::string version;
};

std::string platform_name();
std::string asset_suffix(Distribution distribution);

// Validates the OS signature when present, extracts portable archives into an
// isolated directory, and verifies the runnable payload before handoff.
bool prepare_downloaded_update(Distribution distribution, const Metadata &metadata,
    const std::filesystem::path &archive, const std::filesystem::path &work_directory,
    std::stop_token stop, PreparedUpdate &prepared, std::string &error);

// Copies the updater outside the running installation, starts it, then returns.
// The updater waits for this process to exit before modifying files.
bool launch_prepared_update(const PreparedUpdate &prepared,
    const std::filesystem::path &status_file, std::string &error);

// Removes completed update work left by an updater launched from that folder.
void cleanup_update_work(const std::filesystem::path &updates_directory);

} // namespace pbfiler::update
