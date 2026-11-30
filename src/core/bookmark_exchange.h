#pragma once

#include "core/settings.h"
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pbfiler::bookmarks {
struct ImportResult {
    std::vector<BookmarkSettings> items;
    std::size_t skipped = 0;
};

// Throws on invalid input. No caller state is modified until parsing and
// hierarchy validation have completed.
ImportResult parse(std::string_view bytes, bool hidemaru);
ImportResult load(const std::filesystem::path &file);
std::string serialize(const std::vector<BookmarkSettings> &items);
bool save(const std::filesystem::path &file,
          const std::vector<BookmarkSettings> &items, std::string &error);
std::vector<BookmarkSettings> append(const std::vector<BookmarkSettings> &existing,
                                    const std::vector<BookmarkSettings> &imported);
} // namespace pbfiler::bookmarks
