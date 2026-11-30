#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>
#include <vector>
#include <cstring>
#include <utility>

namespace pbfiler::platform::default_filer {

inline constexpr wchar_t backup_root[] = L"Software\\pbDev\\pbFiler\\DefaultFilerBackupV2";
inline constexpr wchar_t legacy_root[] = L"Software\\pbDev\\pbFiler\\DefaultFilerBackup";

struct Value {
    bool present = false;
    DWORD type = REG_NONE;
    std::vector<BYTE> bytes;
    bool operator==(const Value &) const = default;
};

inline Value string_value(const std::wstring &text)
{
    Value result{true, REG_SZ, std::vector<BYTE>((text.size() + 1) * sizeof(wchar_t))};
    std::memcpy(result.bytes.data(), text.c_str(), result.bytes.size());
    return result;
}

inline LONG read(HKEY root, const std::wstring &path, const wchar_t *name, Value &value)
{
    value = {};
    HKEY key = nullptr;
    LONG status = RegOpenKeyExW(root, path.c_str(), 0, KEY_QUERY_VALUE, &key);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    DWORD size = 0;
    status = RegQueryValueExW(key, name, nullptr, &value.type, nullptr, &size);
    if (status == ERROR_SUCCESS) {
        value.bytes.resize(size);
        status = RegQueryValueExW(key, name, nullptr, &value.type, value.bytes.data(), &size);
        value.bytes.resize(size);
        value.present = status == ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
}

inline LONG write(HKEY root, const std::wstring &path, const wchar_t *name, const Value &value)
{
    HKEY key = nullptr;
    LONG status = value.present
        ? RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)
        : RegOpenKeyExW(root, path.c_str(), 0, KEY_SET_VALUE, &key);
    if (!value.present && (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND))
        return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    status = value.present
        ? RegSetValueExW(key, name, 0, value.type, value.bytes.data(), static_cast<DWORD>(value.bytes.size()))
        : RegDeleteValueW(key, name);
    RegCloseKey(key);
    return !value.present && status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
}

struct Entry {
    std::wstring path;
    std::wstring name;
    std::wstring backup;
    Value desired;
    bool legacy_command = false;
};

struct DesktopFolder {
    const wchar_t *clsid;
    const wchar_t *target;
};
inline constexpr DesktopFolder desktop_folders[]{
    {L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}", L"shell:MyComputerFolder"},
    {L"{645FF040-5081-101B-9F08-00AA002F954E}", L"shell:RecycleBinFolder"},
    {L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}", L"shell:NetworkPlacesFolder"},
    {L"{26EE0668-A00A-44D7-9371-BEB064C98683}", L"shell:ControlPanelFolder"},
    {L"{21EC2020-3AEA-1069-A2DD-08002B30309D}", L"shell:ControlPanelFolder"},
};

inline std::vector<Entry> entries(const std::wstring &exe)
{
    // A path may end in '\\' (notably C:\\). Appending \\. keeps that slash
    // from escaping the closing quote in CommandLineToArgvW / the C runtime.
    const auto command = string_value(L"\"" + exe + L"\" \"%1\\.\"");
    std::vector<Entry> result;
    for (const auto *kind : {L"Directory", L"Drive"}) {
        const auto shell = std::wstring(kind) + L"\\shell";
        const auto backup = std::wstring(backup_root) + L"\\" + kind;
        // A distinct default verb avoids Explorer's inherited Folder/open delegate.
        // Keep explicit "open" requests working, without modifying virtual Folder objects.
        result.push_back({shell, L"", backup + L"\\default", string_value(L"pbFiler")});
        result.push_back({shell + L"\\pbFiler\\command", L"", backup + L"\\command", command});
        result.push_back({shell + L"\\pbFiler\\command", L"DelegateExecute", backup + L"\\delegate", string_value(L"")});
        result.push_back({shell + L"\\open\\command", L"", backup + L"\\open", command, true});
        result.push_back({shell + L"\\open\\command", L"DelegateExecute", backup + L"\\open-delegate", string_value(L"")});
    }
    for (const auto &folder : desktop_folders) {
        const auto shell = std::wstring(L"CLSID\\") + folder.clsid + L"\\shell";
        const auto backup = std::wstring(backup_root) + L"\\Desktop\\" + folder.clsid;
        // Namespace roots have no filesystem path. Use their fixed Shell
        // parsing name rather than appending a filesystem separator to %1.
        const auto open = string_value(L"\"" + exe + L"\" \"" + folder.target + L"\"");
        result.push_back({shell, L"", backup + L"\\default", string_value(L"pbFiler")});
        for (const auto *verb : {L"pbFiler", L"open"}) {
            const auto command_key = shell + L"\\" + verb + L"\\command";
            const auto saved = backup + L"\\" + verb;
            result.push_back({command_key, L"", saved + L"\\command", open});
            result.push_back({command_key, L"DelegateExecute", saved + L"\\delegate", string_value(L"")});
        }
    }
    return result;
}

inline Value dword_value(DWORD number)
{
    Value value{true, REG_DWORD, std::vector<BYTE>(sizeof(number))};
    std::memcpy(value.bytes.data(), &number, sizeof(number));
    return value;
}

inline bool number(const Value &value, DWORD &out)
{
    if (!value.present || value.type != REG_DWORD || value.bytes.size() != sizeof(out)) return false;
    std::memcpy(&out, value.bytes.data(), sizeof(out));
    return true;
}

inline LONG load_backup(HKEY user, const Entry &entry, Value &value, bool &found)
{
    Value marker;
    LONG status = read(user, entry.backup, L"present", marker);
    if (status != ERROR_SUCCESS) return status;
    found = marker.present;
    if (!found) return ERROR_SUCCESS;
    DWORD present = 0;
    if (!number(marker, present) || present > 1) return ERROR_INVALID_DATA;
    value = {};
    if (!present) return ERROR_SUCCESS;
    Value type, bytes;
    if ((status = read(user, entry.backup, L"type", type)) != ERROR_SUCCESS
        || (status = read(user, entry.backup, L"bytes", bytes)) != ERROR_SUCCESS) return status;
    if (!number(type, value.type) || !bytes.present || bytes.type != REG_BINARY) return ERROR_INVALID_DATA;
    value.present = true;
    value.bytes = std::move(bytes.bytes);
    return ERROR_SUCCESS;
}

inline LONG save_backup(HKEY user, const Entry &entry, const Value &value)
{
    LONG status = write(user, entry.backup, L"type", dword_value(value.type));
    if (status != ERROR_SUCCESS) return status;
    const Value bytes{true, REG_BINARY, value.bytes};
    if ((status = write(user, entry.backup, L"bytes", bytes)) != ERROR_SUCCESS) return status;
    // Commit the marker last, so an incomplete backup is never accepted.
    return write(user, entry.backup, L"present", dword_value(value.present ? 1 : 0));
}

inline LONG legacy_backup(HKEY user, const Entry &entry, Value &value, bool &found)
{
    found = false;
    if (!entry.legacy_command) return ERROR_SUCCESS;
    const auto kind = entry.path.substr(0, entry.path.find(L'\\'));
    const auto path = std::wstring(legacy_root) + L"\\" + kind;
    Value marker;
    LONG status = read(user, path, L"had_value", marker);
    if (status != ERROR_SUCCESS || !marker.present) return status;
    DWORD present = 0;
    if (!number(marker, present) || present > 1) return ERROR_INVALID_DATA;
    found = true;
    value = {};
    if (!present) return ERROR_SUCCESS;
    status = read(user, path, L"command", value);
    return status == ERROR_SUCCESS && !value.present ? ERROR_INVALID_DATA : status;
}

inline bool equal_command(const Value &left, const Value &right)
{
    if (left == right) return true;
    if (!left.present || !right.present || left.type != REG_SZ || right.type != REG_SZ
        || left.bytes.size() != right.bytes.size() || left.bytes.size() % sizeof(wchar_t) != 0
        || left.bytes.size() < sizeof(wchar_t)) return false;
    // Exact command matching, apart from Windows path casing. Substrings are insufficient.
    std::wstring a(left.bytes.size() / sizeof(wchar_t), L'\0'), b(a.size(), L'\0');
    std::memcpy(a.data(), left.bytes.data(), left.bytes.size());
    std::memcpy(b.data(), right.bytes.data(), right.bytes.size());
    return a.back() == L'\0' && b.back() == L'\0'
        && CompareStringOrdinal(a.data(), static_cast<int>(a.size() - 1),
            b.data(), static_cast<int>(b.size() - 1), TRUE) == CSTR_EQUAL;
}

inline bool is_registered(HKEY classes, const std::wstring &exe)
{
    if (exe.empty()) return false;
    for (const auto &entry : entries(exe)) {
        Value value;
        if (read(classes, entry.path, entry.name.c_str(), value) != ERROR_SUCCESS
            || !equal_command(value, entry.desired)) return false;
    }
    return true;
}

inline bool filesystem_registered(HKEY classes, const std::wstring &exe)
{
    if (exe.empty()) return false;
    for (const auto &entry : entries(exe)) {
        if (entry.path.starts_with(L"CLSID\\")) continue;
        Value value;
        if (read(classes, entry.path, entry.name.c_str(), value) != ERROR_SUCCESS
            || !equal_command(value, entry.desired)) return false;
    }
    return true;
}

inline bool owned_value(const Entry &entry, const Value &current, const std::wstring &exe)
{
    if (equal_command(current, entry.desired)) return true;
    // Also restore commands registered before the trailing-separator fix.
    return entry.name.empty() && entry.path.ends_with(L"\\command")
        && equal_command(current, string_value(L"\"" + exe + L"\" \"%1\""));
}

inline void prune_empty(HKEY user, std::wstring path)
{
    // Only empty keys under the registered shell verbs; preserve other values.
    while (path.find(L"\\shell") != std::wstring::npos) {
        HKEY key = nullptr;
        DWORD children = 1, values = 1;
        if (RegOpenKeyExW(user, path.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) break;
        const LONG status = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &children,
            nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr);
        RegCloseKey(key);
        if (status != ERROR_SUCCESS || children || values || RegDeleteKeyW(user, path.c_str()) != ERROR_SUCCESS) break;
        path.resize(path.rfind(L'\\'));
    }
}

// Injectable roots let tests use a private registry subtree, never real associations.
using ValueWriter = LONG (*)(HKEY, const std::wstring &, const wchar_t *, const Value &);

inline LONG set_registered(HKEY user, const std::wstring &exe, bool enable, ValueWriter apply_value = write)
{
    if (exe.empty()) return ERROR_INVALID_PARAMETER;
    const auto plan = entries(exe);
    std::vector<Value> current(plan.size()), original(plan.size());
    std::vector<bool> backed_up(plan.size());
    LONG status = ERROR_SUCCESS;
    for (size_t i = 0; i < plan.size(); ++i) {
        const auto &entry = plan[i];
        if ((status = read(user, L"Software\\Classes\\" + entry.path, entry.name.c_str(), current[i])) != ERROR_SUCCESS) return status;
        bool found = false;
        if ((status = load_backup(user, entry, original[i], found)) != ERROR_SUCCESS) return status;
        if (!found) {
            if ((status = legacy_backup(user, entry, original[i], found)) != ERROR_SUCCESS) return status;
            if (!found) original[i] = current[i];
            if (enable && (status = save_backup(user, entry, original[i])) != ERROR_SUCCESS) return status;
        }
        backed_up[i] = found || enable;
    }
    size_t changed = 0;
    for (; changed < plan.size(); ++changed) {
        const auto &entry = plan[changed];
        // If another application took ownership after us, keep its value on disable.
        if (!enable && (!backed_up[changed] || !owned_value(entry, current[changed], exe))) continue;
        status = apply_value(user, L"Software\\Classes\\" + entry.path, entry.name.c_str(), enable ? entry.desired : original[changed]);
        if (status != ERROR_SUCCESS) break;
    }
    if (status != ERROR_SUCCESS) {
        // Restore the state at entry if any write failed; retain all original backups.
        LONG rollback_status = ERROR_SUCCESS;
        for (size_t i = 0; i < changed; ++i) {
            if (!enable && (!backed_up[i] || !owned_value(plan[i], current[i], exe))) continue;
            const LONG restored = apply_value(user, L"Software\\Classes\\" + plan[i].path, plan[i].name.c_str(), current[i]);
            if (restored != ERROR_SUCCESS) rollback_status = restored;
        }
        return rollback_status != ERROR_SUCCESS ? rollback_status : status;
    }
    if (!enable) {
        // Do not discard recovery information until every restoration succeeded.
        for (const auto *root : {backup_root, legacy_root}) {
            status = RegDeleteTreeW(user, root);
            if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) return status;
        }
        for (const auto &entry : plan) prune_empty(user, L"Software\\Classes\\" + entry.path);
    }
    return ERROR_SUCCESS;
}

inline LONG remove_owned_registration(HKEY user, HKEY classes, const std::wstring &exe)
{
    if (exe.empty()) return ERROR_INVALID_PARAMETER;
    // Another installed/portable copy can own the shared backup. Leave it
    // intact unless a command actually points to this executable.
    for (const auto &entry : entries(exe)) {
        if (!entry.name.empty() || !entry.path.ends_with(L"\\command")) continue;
        Value current;
        const auto status = read(classes, entry.path, entry.name.c_str(), current);
        if (status != ERROR_SUCCESS) return status;
        if (owned_value(entry, current, exe)) return set_registered(user, exe, false);
    }
    return ERROR_SUCCESS;
}

} // namespace pbfiler::platform::default_filer
