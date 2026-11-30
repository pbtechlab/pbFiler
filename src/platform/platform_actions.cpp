#include "platform/platform_actions.h"
#include "platform/thumbnail_provider.h"

namespace pbfiler::platform {
#if !defined(__APPLE__)
bool is_file_package(const std::filesystem::path &) { return false; }
#endif
std::filesystem::path resource_directory()
{
    const auto directory = executable_path().parent_path();
#if defined(__APPLE__)
    if (directory.filename() == "MacOS" && directory.parent_path().filename() == "Contents")
        return directory.parent_path() / "Resources";
#endif
    return directory;
}
}

#if !defined(_WIN32) && !defined(__APPLE__)
namespace pbfiler::platform {
ThumbnailPixels load_bookmark_icon(const std::filesystem::path &source,
                                  ThumbnailSize size, std::stop_token stop) noexcept
{
    return load_thumbnail(source, size, stop);
}
}
#endif

// Implementations are kept in platform/win and platform/mac. This translation
// unit deliberately remains platform-neutral and gives the layer a stable home.
