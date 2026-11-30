#pragma once

#include "platform/platform_actions.h"
#include <shlobj.h>
#include <cwchar>
#include <iterator>

namespace pbfiler::platform {

inline constexpr UINT background_paste_command = 0x8021;
inline constexpr UINT background_undo_command = 0x8022;
inline constexpr UINT background_redo_command = 0x8023;

inline FileContextAction context_file_action(IContextMenu *menu, UINT_PTR offset)
{
    wchar_t verb[256]{};
    if(!menu||FAILED(menu->GetCommandString(offset,GCS_VERBW,nullptr,
        reinterpret_cast<char*>(verb),std::size(verb))))return FileContextAction::None;
    if(_wcsicmp(verb,L"delete")==0)return FileContextAction::Delete;
    if(_wcsicmp(verb,L"rename")==0)return FileContextAction::Rename;
    if(_wcsicmp(verb,L"paste")==0)return FileContextAction::Paste;
    return FileContextAction::None;
}

// The folder's Shell extension menu does not supply the view host's Paste
// command. Keep it available independently of installed Shell extensions.
inline bool append_background_paste_command(HMENU menu, bool enabled, bool japanese)
{
    return AppendMenuW(menu, MF_STRING | (enabled ? MF_ENABLED : MF_GRAYED),
        background_paste_command,
        japanese ? L"貼り付け(&P)\tCtrl+V" : L"Paste (&P)\tCtrl+V") != FALSE;
}

// Shell extension command IDs are assigned afresh for every menu, including
// its lazily populated New submenu. Use canonical verbs rather than labels
// or positions, which vary with installed extensions and UI language.
inline FolderBackgroundAction background_creation_action(IContextMenu *menu, UINT_PTR offset)
{
    wchar_t verb[256]{};
    if (!menu || FAILED(menu->GetCommandString(offset, GCS_VERBW, nullptr,
            reinterpret_cast<char *>(verb), std::size(verb))))
        return FolderBackgroundAction::None;
    if (_wcsicmp(verb, L"NewFolder") == 0) return FolderBackgroundAction::NewFolder;
    if (_wcsicmp(verb, L".txt") == 0) return FolderBackgroundAction::NewTextFile;
    return FolderBackgroundAction::None;
}

} // namespace pbfiler::platform
