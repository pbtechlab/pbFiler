#pragma once

#include "platform/file_drag_drop.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <oleidl.h>

namespace pbfiler::platform::windows_file_drag_drop_detail {
// Shared construction paths for native registration and non-interactive tests.
// Returned COM objects carry one reference and require the caller's OLE STA.
IDropTarget *make_drop_target(HWND owner, FileDropTargetOptions options);
IDataObject *make_data_object(std::vector<std::filesystem::path> paths,
                             DWORD allowed, DWORD preferred, bool tab_reference = false);
IDropSource *make_drop_source(HWND owner, bool tab_reference = false,
    std::function<void(bool)> feedback = {},
    std::function<std::optional<FileDropPoint>()> cursor_position = {});
}
