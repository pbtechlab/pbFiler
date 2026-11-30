#pragma once

#include <filesystem>
#include <functional>
#include <vector>

namespace pbfiler::platform {
using OpenPathsHandler = std::function<void(std::vector<std::filesystem::path>)>;
// Install on the AppKit thread after the GUI backend creates its delegate.
// An empty handler removes the forwarding hooks.
void set_open_paths_handler(OpenPathsHandler handler);
bool forward_to_running_application(const std::vector<std::filesystem::path> &paths);
}
