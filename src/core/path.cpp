#include "core/path.h"

#include <algorithm>
#include <cerrno>
#include <cwctype>
#include <type_traits>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/mount.h>
#include <sys/xattr.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace pbfiler::path {

bool is_reserved_device_name(std::string_view filename)
{
    auto stem = std::string(filename.substr(0, filename.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    for (char &c : stem) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul"
        || stem == "conin$" || stem == "conout$") return true;
    if (!stem.starts_with("com") && !stem.starts_with("lpt")) return false;
    const auto number = std::string_view(stem).substr(3);
    return (number.size() == 1 && number.front() >= '1' && number.front() <= '9')
        || number == "¹" || number == "²" || number == "³";
}

std::error_code rename_no_replace(const std::filesystem::path &from,
                                  const std::filesystem::path &to)
{
#if defined(_WIN32)
    if (!MoveFileExW(for_io(from).c_str(), for_io(to).c_str(), 0))
        return {static_cast<int>(GetLastError()), std::system_category()};
#elif defined(__APPLE__)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) < 0)
        return {errno, std::generic_category()};
#else
    if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) < 0)
        return {errno, std::generic_category()};
#endif
    return {};
}

bool is_hidden(const std::filesystem::path &value)
{
    const auto name = value.filename().native();
    if (!name.empty() && name.front() == '.') return true;
#if defined(_WIN32)
    const auto attributes = GetFileAttributesW(for_io(value).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES
        && (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
#elif defined(__APPLE__)
    struct stat info{};
    if (::lstat(value.c_str(), &info) == 0 && (info.st_flags & UF_HIDDEN)) return true;
    // Finder's invisible flag predates UF_HIDDEN and is still used by some apps.
    unsigned char finder_info[32]{};
    return ::getxattr(value.c_str(), "com.apple.FinderInfo", finder_info,
                     sizeof(finder_info), 0, XATTR_NOFOLLOW) == sizeof(finder_info)
        && (finder_info[8] & 0x40) != 0;
#else
    return false;
#endif
}

namespace {

#if defined(__APPLE__)
std::string comparison_form(std::string_view value)
{
    CFStringRef original = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8 *>(value.data()), value.size(), kCFStringEncodingUTF8, false);
    if (!original) return std::string(value);
    CFMutableStringRef normalized = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, original);
    CFRelease(original);
    if (!normalized) return std::string(value);
    CFStringNormalize(normalized, kCFStringNormalizationFormC);
    const auto capacity = CFStringGetMaximumSizeForEncoding(CFStringGetLength(normalized), kCFStringEncodingUTF8) + 1;
    std::string result(static_cast<std::size_t>(capacity), '\0');
    const bool converted = CFStringGetCString(normalized, result.data(), capacity, kCFStringEncodingUTF8);
    CFRelease(normalized);
    if (!converted) return std::string(value);
    result.resize(std::char_traits<char>::length(result.c_str()));
    return result;
}
#endif

template <typename Char>
std::basic_string<Char> fold_case(std::basic_string<Char> text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](Char ch) {
        if constexpr (std::is_same_v<Char, wchar_t>) {
            return static_cast<Char>(std::towlower(ch));
        } else {
            return static_cast<Char>(std::tolower(static_cast<unsigned char>(ch)));
        }
    });
    return text;
}

} // namespace

std::filesystem::path comparison_name(const std::filesystem::path &name)
{
#if defined(_WIN32)
    return fold_case(name.native());
#elif defined(__APPLE__)
    return comparison_form(name.native());
#else
    return name;
#endif
}

std::filesystem::path from_utf8(std::string_view value)
{
    return std::filesystem::u8path(value.begin(), value.end());
}

std::string to_utf8(const std::filesystem::path &value)
{
    const auto encoded = value.u8string();
    return {reinterpret_cast<const char *>(encoded.data()), encoded.size()};
}

std::filesystem::path normalize(const std::filesystem::path &value)
{
    if (value.empty()) {
        return {};
    }
#if defined(_WIN32)
    if (is_shell_namespace(value)) {
        const auto lower = fold_case(value.native());
        if (lower == L"shell:mycomputerfolder" || lower == L"shell:thispcfolder")
            return L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
        if (lower == L"shell:controlpanelfolder")
            return L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0";
        if (lower == L"shell:recyclebinfolder")
            return L"::{645FF040-5081-101B-9F08-00AA002F954E}";
        if (lower == L"shell:networkplacesfolder")
            return L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}";
        return value.lexically_normal();
    }
#endif
    std::error_code ec;
    auto absolute = value.is_absolute() ? value : std::filesystem::absolute(value, ec);
    if (ec) {
        absolute = value;
    }
    return absolute.lexically_normal();
}

#if defined(_WIN32)
std::filesystem::path for_io(const std::filesystem::path &value)
{
    const auto &s = value.native();
    if (s.size() < MAX_PATH - 12 || s.starts_with(LR"(\\?\)") || s.starts_with(LR"(\\.\)"))
        return value;
    const auto absolute = normalize(value);
    const auto &name = absolute.native();
    if (name.starts_with(LR"(\\?\)") || name.starts_with(LR"(\\.\)")) return absolute;
    if (name.starts_with(LR"(\\)")) return LR"(\\?\UNC\)" + name.substr(2);
    if (absolute.is_absolute() && absolute.root_name().native().size() == 2)
        return LR"(\\?\)" + name;
    return value;
}

std::filesystem::path for_shell(const std::filesystem::path &value)
{
    const auto &s = value.native();
    if (!s.starts_with(LR"(\\?\)")) return value;
    std::filesystem::path regular;
    if (s.size() >= 7 && s[5] == L':' && s[6] == L'\\') regular = s.substr(4);
    else if (s.size() >= 8 && _wcsnicmp(s.c_str() + 4, L"UNC\\", 4) == 0)
        regular = LR"(\\)" + s.substr(8);
    else return value;
    // These verbatim names may resolve to different objects in the Shell.
    for (const auto &component : regular.relative_path()) {
        const auto &name = component.native();
        if (!name.empty() && (name.back() == L'.' || name.back() == L' '
            || is_reserved_device_name(to_utf8(component)))) return value;
    }
    return regular;
}
#endif

std::filesystem::path directory_key(const std::filesystem::path &value)
{
    auto normalized = normalize(value);
    while (normalized.has_relative_path() && normalized.filename().empty())
        normalized = normalized.parent_path();
    return normalized;
}

std::filesystem::path parent_or_self(const std::filesystem::path &value)
{
    const auto normalized = directory_key(value);
    const auto parent = normalized.parent_path();
    return parent.empty() ? normalized : parent;
}

std::string display_name(const std::filesystem::path &value)
{
    const auto normalized = directory_key(value);
    const auto name = normalized.filename();
    return to_utf8(name.empty() ? normalized : name);
}

bool equivalent_lexical(const std::filesystem::path &left,
                        const std::filesystem::path &right)
{
#if defined(_WIN32)
    return fold_case(for_shell(normalize(left)).native()) == fold_case(for_shell(normalize(right)).native());
#elif defined(__APPLE__)
    return comparison_form(normalize(left).native()) == comparison_form(normalize(right).native());
#else
    return normalize(left).native() == normalize(right).native();
#endif
}

bool is_same_or_descendant(const std::filesystem::path &candidate,
                           const std::filesystem::path &parent)
{
#if defined(_WIN32)
    auto child_native = for_shell(normalize(candidate)).native();
    auto parent_native = for_shell(normalize(parent)).native();
#else
    auto child_native = normalize(candidate).native();
    auto parent_native = normalize(parent).native();
#endif
#if defined(__APPLE__)
    child_native = comparison_form(child_native);
    parent_native = comparison_form(parent_native);
#endif
    if constexpr (std::is_same_v<std::filesystem::path::value_type, wchar_t>) {
        child_native = fold_case(std::move(child_native));
        parent_native = fold_case(std::move(parent_native));
    }
    if (child_native == parent_native) {
        return true;
    }
    auto with_separator = parent_native;
    if (!with_separator.empty() && with_separator.back() != std::filesystem::path::preferred_separator) {
        with_separator.push_back(std::filesystem::path::preferred_separator);
    }
    return child_native.size() > with_separator.size()
        && child_native.compare(0, with_separator.size(), with_separator) == 0;
}

#if defined(_WIN32)
std::optional<DirectoryIdentity> directory_handle_identity(void *handle)
{
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) return {};
    const auto id = (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    if (!id) return {};
    return DirectoryIdentity{info.dwVolumeSerialNumber, id};
}
#endif

std::optional<DirectoryIdentity> directory_identity(const std::filesystem::path &directory)
{
#if defined(_WIN32)
    auto handle = CreateFileW(for_io(directory).c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {};
    auto id = directory_handle_identity(handle);
    CloseHandle(handle);
    return id;
#else
    struct stat info{};
    if (::stat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return {};
    return DirectoryIdentity{static_cast<std::uint64_t>(info.st_dev),
                             static_cast<std::uint64_t>(info.st_ino)};
#endif
}

bool is_network_volume(const std::filesystem::path &value)
{
#if defined(_WIN32)
    const std::wstring_view name = value.native();
    if (name.starts_with(L"\\\\?\\UNC\\")) return true;
    if (name.starts_with(L"\\\\?\\") || name.starts_with(L"\\\\.\\")) {
        if (name.size() >= 7 && name[5] == L':')
            return GetDriveTypeW(std::wstring(name.substr(4, 3)).c_str()) == DRIVE_REMOTE;
    } else if (name.starts_with(L"\\\\")) {
        return true;
    }
    const auto root = value.root_path();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#elif defined(__APPLE__)
    struct statfs info{};
    return statfs(value.c_str(), &info) == 0 && !(info.f_flags & MNT_LOCAL);
#else
    return false;
#endif
}

bool is_unc_server_root(const std::filesystem::path &value)
{
#if defined(_WIN32)
    auto native = value.native();
    std::replace(native.begin(), native.end(), L'/', L'\\');
    while (native.size() > 2 && native.back() == L'\\') {
        native.pop_back();
    }
    if (native.size() <= 2 || native[0] != L'\\' || native[1] != L'\\') {
        return false;
    }
    if (native.rfind(L"\\\\?\\", 0) == 0
        || native.rfind(L"\\\\.\\", 0) == 0) {
        return false;
    }
    return native.find(L'\\', 2) == std::wstring::npos;
#else
    (void)value;
    return false;
#endif
}

bool is_shell_namespace(const std::filesystem::path &value)
{
#if defined(_WIN32)
    const auto text = fold_case(value.native());
    return text.starts_with(L"::{") || text.starts_with(L"shell:");
#else
    (void)value;
    return false;
#endif
}

} // namespace pbfiler::path
