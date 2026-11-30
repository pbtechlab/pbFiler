#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <stop_token>

namespace pbfiler::update {

struct Metadata {
    std::string version;
    std::string filename;
    std::uint64_t size = 0;
    std::string sha256;
};

// Returns -1, 0, or 1, or nullopt for an unsupported version tag.
std::optional<int> compare_versions(std::string_view left, std::string_view right);

// Reject malformed, incomplete, or mismatched relay responses.
std::optional<Metadata> parse_metadata(std::string_view json,
                                       std::string_view app,
                                       std::string_view platform,
                                       std::string_view suffix);

bool verify_download(const std::filesystem::path &file, const Metadata &metadata);
enum class SignatureStatus { Valid, Unsigned, Invalid, Unsupported };
enum class Distribution { Installer, Portable, Unknown };
// Only identify an installed copy when the registered install location is the
// directory actually containing this executable. Ambiguous evidence is unknown.
Distribution classify_windows_distribution(const std::filesystem::path &executable,
    const std::optional<std::filesystem::path> &registered_directory);
Distribution current_distribution();
// An unsigned result is distinct from successful signature verification.
SignatureStatus verify_executable_signature(const std::filesystem::path &file);
// macOS package assessment uses Gatekeeper; missing or rejected packages fail.
bool verify_macos_package(const std::filesystem::path &file);

// The caller owns an isolated staging directory and removes it after use.
std::optional<Metadata> fetch_metadata(std::string_view platform, std::string_view suffix,
                                       const std::filesystem::path &staging, std::stop_token stop);
bool download_verified(std::string_view platform, std::string_view suffix,
                       const Metadata &metadata, const std::filesystem::path &destination,
                       std::stop_token stop, std::string *error = nullptr);

} // namespace pbfiler::update
