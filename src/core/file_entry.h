#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace pbfiler {

struct FileEntry {
    std::filesystem::path path;
    std::string name;
    std::string extension;
    std::uintmax_t size = 0;
    std::optional<std::uintmax_t> directory_size;
    bool directory_size_complete = true;
    std::filesystem::file_time_type modified{};
    bool directory = false;
    bool symlink = false;
    bool hidden = false;
    bool read_only = false;
    bool grep_result = false;
    std::uint64_t line = 0;
    std::uint64_t byte_column = 0;
    std::string excerpt;
    std::string identity;
    bool shell_item = false;
    std::string type_name;
    bool volume = false;
    std::string volume_kind;
    std::optional<std::uintmax_t> volume_capacity;
    std::optional<std::uintmax_t> volume_available;
};

} // namespace pbfiler
