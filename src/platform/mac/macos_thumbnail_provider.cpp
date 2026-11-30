#include "platform/thumbnail_provider.h"

namespace pbfiler::platform {

ThumbnailPixels load_thumbnail(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept
{
    (void)source;
    (void)size;
    if (stop.stop_requested()) {
        return {};
    }

    // Future macOS implementation boundary:
    // 1. Compile this bridge as Objective-C++.
    // 2. Use QLThumbnailGenerator/QLThumbnailGenerationRequest from
    //    QuickLookThumbnailing.framework.
    // 3. Wait only on a worker thread, map cancellation to the request, and
    //    convert the CGImage result to straight, top-down RGBA bytes.
    return {};
}

ThumbnailPixels load_file_icon(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept
{
    return load_thumbnail(source, size, stop);
}

ThumbnailPixels load_file_type_icon(const std::filesystem::path &extension,
                                    ThumbnailSize size, std::stop_token stop) noexcept
{
    return load_file_icon(extension, size, stop);
}

} // namespace pbfiler::platform
