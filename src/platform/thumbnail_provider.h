#pragma once

#include "core/thumbnail_worker.h"

#include <filesystem>
#include <stop_token>

namespace pbfiler::platform {

// Loads the best native thumbnail for source. An empty result represents an
// unsupported item, a platform failure, or cooperative cancellation. Platform
// exceptions never cross this boundary.
ThumbnailPixels load_thumbnail(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept;

ThumbnailPixels load_file_icon(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept;

// Registered OS file-class artwork, given an extension (or an empty path for
// extensionless files). Does not open a source file or extract a thumbnail.
ThumbnailPixels load_file_type_icon(const std::filesystem::path &extension,
                                    ThumbnailSize size,
                                    std::stop_token stop) noexcept;

// Decodes image content directly, preserving straight RGBA including a fully
// transparent image. Does not substitute a Shell file-type icon.
ThumbnailPixels load_bookmark_icon(const std::filesystem::path &source,
                                  ThumbnailSize size,
                                  std::stop_token stop) noexcept;

} // namespace pbfiler::platform
