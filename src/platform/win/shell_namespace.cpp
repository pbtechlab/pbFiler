#include "platform/win/shell_namespace.h"
#include "core/path.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <mutex>
#include <unordered_map>

namespace pbfiler::platform {
namespace {
struct Apartment {
    HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(status)) CoUninitialize(); }
    bool ready() const { return SUCCEEDED(status) || status == RPC_E_CHANGED_MODE; }
};
template<class T> struct Com {
    T *value = nullptr;
    ~Com() { if (value) value->Release(); }
    T *operator->() const { return value; }
};
struct Pidl {
    PIDLIST_ABSOLUTE value = nullptr;
    ~Pidl() { CoTaskMemFree(value); }
};
std::string name_of(PCIDLIST_ABSOLUTE pidl, SIGDN kind)
{
    PWSTR text = nullptr;
    if (FAILED(SHGetNameFromIDList(pidl, kind, &text))) return {};
    const auto result = path::to_utf8(std::filesystem::path(text));
    CoTaskMemFree(text);
    return result;
}
bool control_panel_applet(const std::filesystem::path &target)
{
    const auto text = path::normalize(target).native();
    // Control Panel applets may advertise SFGAO_FOLDER but represent native
    // settings screens. They must invoke their Shell command on activation.
    constexpr wchar_t prefix[] = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\";
    return text.size() >= std::size(prefix) - 1
        && CompareStringOrdinal(text.data(), static_cast<int>(std::size(prefix) - 1),
            prefix, static_cast<int>(std::size(prefix) - 1), TRUE) == CSTR_EQUAL;
}
}

bool shell_namespace_is_folder(const std::filesystem::path &target)
{
    if (!path::is_shell_namespace(target) || control_panel_applet(target)) return false;
    Apartment apartment;
    if (!apartment.ready()) return false;
    Pidl pidl;
    SFGAOF attributes = SFGAO_FOLDER;
    return SUCCEEDED(SHParseDisplayName(path::normalize(target).c_str(), nullptr,
        &pidl.value, attributes, &attributes)) && (attributes & SFGAO_FOLDER);
}

std::string shell_namespace_name(const std::filesystem::path &target)
{
    static std::mutex mutex;
    static std::unordered_map<std::string, std::string> names;
    const auto normalized = path::normalize(target);
    const auto key = path::to_utf8(normalized);
    {
        std::lock_guard lock(mutex);
        if (const auto found = names.find(key); found != names.end()) return found->second;
    }
    Apartment apartment;
    Pidl pidl;
    auto name = apartment.ready() && SUCCEEDED(SHParseDisplayName(normalized.c_str(),
        nullptr, &pidl.value, 0, nullptr)) ? name_of(pidl.value, SIGDN_NORMALDISPLAY) : std::string{};
    if (name.empty()) return key;
    std::lock_guard lock(mutex);
    if (names.size() >= 512) names.clear();
    names.insert_or_assign(key, name);
    return name;
}

std::filesystem::path shell_namespace_parent(const std::filesystem::path &target)
{
    Apartment apartment;
    Pidl pidl;
    if (!apartment.ready() || FAILED(SHParseDisplayName(path::normalize(target).c_str(),
        nullptr, &pidl.value, 0, nullptr)) || !ILRemoveLastID(pidl.value)) return target;
    const auto parent = name_of(pidl.value, SIGDN_DESKTOPABSOLUTEPARSING);
    return parent.empty() ? target : path::from_utf8(parent);
}

void enumerate_shell_folder(const std::filesystem::path &directory, bool include_hidden,
    const std::function<bool(FileEntry)> &on_entry, std::string &error)
{
    error.clear();
    Apartment apartment;
    Pidl parent;
    Com<IShellFolder> desktop, folder;
    HRESULT status = apartment.ready() ? SHGetDesktopFolder(&desktop.value) : apartment.status;
    if (SUCCEEDED(status)) status = SHParseDisplayName(path::normalize(directory).c_str(),
        nullptr, &parent.value, 0, nullptr);
    if (SUCCEEDED(status)) {
        if (ILIsEmpty(parent.value)) {
            folder.value = desktop.value;
            folder->AddRef();
        } else status = desktop->BindToObject(parent.value, nullptr, IID_PPV_ARGS(&folder.value));
    }
    Com<IEnumIDList> enumerator;
    if (SUCCEEDED(status)) {
        const auto flags = static_cast<SHCONTF>(SHCONTF_FOLDERS | SHCONTF_NONFOLDERS
            | (include_hidden ? SHCONTF_INCLUDEHIDDEN : 0));
        status = folder->EnumObjects(nullptr, flags, &enumerator.value);
    }
    if (FAILED(status)) {
        error = "Cannot enumerate Windows Shell folder (" + std::to_string(static_cast<unsigned long>(status)) + ")";
        return;
    }
    if (!enumerator.value) return;
    for (;;) {
        PITEMID_CHILD raw = nullptr;
        status = enumerator->Next(1, &raw, nullptr);
        if (status != S_OK) break;
        Pidl child; child.value = raw;
        Pidl absolute; absolute.value = ILCombine(parent.value, raw);
        if (!absolute.value) continue;
        SFGAOF attributes = SFGAO_FOLDER | SFGAO_FILESYSTEM | SFGAO_HIDDEN | SFGAO_READONLY;
        PCUITEMID_CHILD relative = raw;
        if (FAILED(folder->GetAttributesOf(1, &relative, &attributes))) attributes = 0;
        const auto parsing = name_of(absolute.value, SIGDN_DESKTOPABSOLUTEPARSING);
        if (parsing.empty()) continue;
        FileEntry entry;
        entry.path = path::normalize(path::from_utf8(parsing));
        entry.name = name_of(absolute.value, SIGDN_NORMALDISPLAY);
        if (entry.name.empty() || entry.name.starts_with("::{")) {
            STRRET display{};
            wchar_t buffer[4096]{};
            if (SUCCEEDED(folder->GetDisplayNameOf(raw, SHGDN_NORMAL, &display))
                && SUCCEEDED(StrRetToBufW(&display, raw, buffer, std::size(buffer))))
                entry.name = path::to_utf8(std::filesystem::path(buffer));
        }
        // Uninstalled extensions can leave enumerated items with no registered
        // display name. Do not expose their internal GUID as a usable applet.
        if (entry.name.empty() || entry.name.starts_with("::{")) continue;
        entry.directory = (attributes & SFGAO_FOLDER) && !control_panel_applet(entry.path);
        entry.hidden = (attributes & SFGAO_HIDDEN) != 0;
        entry.read_only = (attributes & SFGAO_READONLY) != 0;
        entry.shell_item = true;
        SHFILEINFOW info{};
        if (SHGetFileInfoW(reinterpret_cast<LPCWSTR>(absolute.value), 0, &info,
                sizeof(info), SHGFI_PIDL | SHGFI_TYPENAME))
            entry.type_name = path::to_utf8(std::filesystem::path(info.szTypeName));
        if ((include_hidden || !entry.hidden) && !on_entry(std::move(entry))) return;
    }
    if (FAILED(status)) error = "Windows Shell enumeration failed (" + std::to_string(static_cast<unsigned long>(status)) + ")";
}
}
