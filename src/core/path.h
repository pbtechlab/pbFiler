#pragma once

#include <filesystem>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pbfiler::path {

std::filesystem::path from_utf8(std::string_view value);
std::string to_utf8(const std::filesystem::path &value);
std::filesystem::path normalize(const std::filesystem::path &value);
#if defined(_WIN32)
std::filesystem::path for_io(const std::filesystem::path &value);
std::filesystem::path for_shell(const std::filesystem::path &value);
#else
inline const std::filesystem::path &for_io(const std::filesystem::path &value) { return value; }
#endif
// Strip trailing separators without turning a drive root into a drive-relative path.
std::filesystem::path directory_key(const std::filesystem::path &value);
std::filesystem::path parent_or_self(const std::filesystem::path &value);
std::string display_name(const std::filesystem::path &value);
std::filesystem::path comparison_name(const std::filesystem::path &name);
bool is_reserved_device_name(std::string_view filename);
std::error_code rename_no_replace(const std::filesystem::path &from,
                                  const std::filesystem::path &to);
// Dot names and native hidden attributes; does not follow symbolic links.
bool is_hidden(const std::filesystem::path &value);
bool equivalent_lexical(const std::filesystem::path &left,
                        const std::filesystem::path &right);
bool is_same_or_descendant(const std::filesystem::path &candidate,
                           const std::filesystem::path &parent);
// Filesystem query; call off the UI thread.
struct DirectoryIdentity {
    std::uint64_t volume;
    std::uint64_t file;
    bool operator==(const DirectoryIdentity &) const = default;
};
std::optional<DirectoryIdentity> directory_identity(const std::filesystem::path &directory);
#if defined(_WIN32)
std::optional<DirectoryIdentity> directory_handle_identity(void *handle);
#endif
bool is_network_volume(const std::filesystem::path &value);
bool is_unc_server_root(const std::filesystem::path &value);
// Windows Shell parsing names are identifiers, not relative filesystem paths.
bool is_shell_namespace(const std::filesystem::path &value);

} // namespace pbfiler::path
