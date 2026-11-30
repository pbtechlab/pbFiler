#pragma once

#include "platform/file_drag_drop.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <exception>
#include <limits>
#include <set>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace pbfiler::platform::file_drag_drop_detail {

constexpr std::size_t maximum_payload_bytes = 8U * 1024U * 1024U;
constexpr std::size_t maximum_path_count = 16U * 1024U;
constexpr std::size_t maximum_path_bytes = 1024U * 1024U;

inline FileDragEffect clamp_effect(FileDragEffect requested,
                                   FileDragEffect allowed) noexcept
{
    for (const auto effect : {FileDragEffect::Move, FileDragEffect::Copy,
                              FileDragEffect::Link}) {
        if (has_file_drag_effect(requested, effect)
            && has_file_drag_effect(allowed, effect)) {
            return effect;
        }
    }
    return FileDragEffect::None;
}

inline FileDragEffect choose_effect(FileDragEffect proposed,
                                    FileDragEffect allowed,
                                    FileDragEffect fallback) noexcept
{
    if (const auto selected = clamp_effect(proposed, allowed);
        selected != FileDragEffect::None) return selected;
    return clamp_effect(fallback, allowed);
}

inline bool valid_utf8(std::string_view value) noexcept
{
    std::size_t index = 0;
    while (index < value.size()) {
        const auto lead = static_cast<unsigned char>(value[index++]);
        if (lead <= 0x7fU) {
            continue;
        }
        std::uint32_t codepoint = 0;
        std::size_t continuation_count = 0;
        if (lead >= 0xc2U && lead <= 0xdfU) {
            codepoint = lead & 0x1fU;
            continuation_count = 1;
        } else if (lead >= 0xe0U && lead <= 0xefU) {
            codepoint = lead & 0x0fU;
            continuation_count = 2;
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            codepoint = lead & 0x07U;
            continuation_count = 3;
        } else {
            return false;
        }
        if (continuation_count > value.size() - index) {
            return false;
        }
        for (std::size_t item = 0; item < continuation_count; ++item) {
            const auto next = static_cast<unsigned char>(value[index++]);
            if ((next & 0xc0U) != 0x80U) {
                return false;
            }
            codepoint = (codepoint << 6U) | (next & 0x3fU);
        }
        const std::uint32_t minimum = continuation_count == 1 ? 0x80U
            : continuation_count == 2 ? 0x800U : 0x10000U;
        if (codepoint < minimum || codepoint > 0x10ffffU
            || (codepoint >= 0xd800U && codepoint <= 0xdfffU)) {
            return false;
        }
    }
    return true;
}

inline int hex_value(char value) noexcept
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

inline bool percent_decode(std::string_view value, std::string &decoded,
                           std::string &error)
{
    decoded.clear();
    decoded.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        const char character = value[index];
        if (character != '%') {
            decoded.push_back(character);
            continue;
        }
        if (index + 2 >= value.size()) {
            error = "file URI contains an incomplete percent escape";
            return false;
        }
        const int high = hex_value(value[index + 1]);
        const int low = hex_value(value[index + 2]);
        if (high < 0 || low < 0) {
            error = "file URI contains an invalid percent escape";
            return false;
        }
        const char byte = static_cast<char>((high << 4) | low);
        if (byte == '\0') {
            error = "file URI contains an encoded NUL";
            return false;
        }
        decoded.push_back(byte);
        index += 2;
    }
    if (!valid_utf8(decoded)) {
        error = "file URI is not valid UTF-8";
        return false;
    }
    return true;
}

inline bool ascii_iequal(std::string_view left,
                         std::string_view right) noexcept
{
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(left[index]))
            != std::tolower(static_cast<unsigned char>(right[index]))) {
            return false;
        }
    }
    return true;
}

inline bool starts_with_file_scheme(std::string_view value) noexcept
{
    return value.size() >= 5 && ascii_iequal(value.substr(0, 5), "file:");
}

inline bool path_from_utf8(std::string_view value,
                           std::filesystem::path &path,
                           std::string &error)
{
    if (value.empty() || value.size() > maximum_path_bytes) {
        error = value.empty() ? "file path is empty" : "file path is too long";
        return false;
    }
    if (value.find('\0') != std::string_view::npos || !valid_utf8(value)) {
        error = "file path is not valid UTF-8";
        return false;
    }
    try {
        std::u8string encoded;
        encoded.reserve(value.size());
        for (const unsigned char byte : value) {
            encoded.push_back(static_cast<char8_t>(byte));
        }
        path = std::filesystem::path(encoded);
    } catch (const std::exception &exception) {
        error = exception.what();
        return false;
    } catch (...) {
        error = "file path conversion failed";
        return false;
    }
    return true;
}

inline bool path_from_file_uri(std::string_view uri,
                               std::filesystem::path &path,
                               std::string &error)
{
    if (!starts_with_file_scheme(uri)) {
        error = "drop text contains a non-file URI";
        return false;
    }
    auto remainder = uri.substr(5);
    std::string_view authority;
    std::string_view encoded_path;
    if (remainder.starts_with("//")) {
        remainder.remove_prefix(2);
        const auto slash = remainder.find('/');
        if (slash == std::string_view::npos) {
            error = "file URI has no absolute path";
            return false;
        }
        authority = remainder.substr(0, slash);
        encoded_path = remainder.substr(slash);
    } else {
        encoded_path = remainder;
    }
    if (encoded_path.empty() || encoded_path.front() != '/') {
        error = "file URI path must be absolute";
        return false;
    }
    if (encoded_path.find('?') != std::string_view::npos
        || encoded_path.find('#') != std::string_view::npos) {
        error = "file URI query and fragment components are unsupported";
        return false;
    }

    std::string decoded;
    if (!percent_decode(encoded_path, decoded, error)) {
        return false;
    }

#if defined(_WIN32)
    const bool local_authority = authority.empty()
        || ascii_iequal(authority, "localhost");
    std::string native;
    if (!local_authority) {
        if (authority == "." || authority == ".."
            || authority.find_first_of("%\\/:?#@[]") != std::string_view::npos
            || !valid_utf8(authority)) {
            error = "file URI contains an invalid UNC host";
            return false;
        }
        native = "\\\\";
        native.append(authority);
        native.append(decoded);
    } else {
        native = std::move(decoded);
        if (native.size() >= 3 && native[0] == '/'
            && std::isalpha(static_cast<unsigned char>(native[1]))
            && native[2] == ':') {
            native.erase(0, 1);
        }
    }
    std::replace(native.begin(), native.end(), '/', '\\');
    return path_from_utf8(native, path, error);
#else
    if (!authority.empty() && !ascii_iequal(authority, "localhost")) {
        error = "remote file URIs are unsupported on this platform";
        return false;
    }
    return path_from_utf8(decoded, path, error);
#endif
}

template <typename Character>
inline std::basic_string<Character> comparison_text(
    std::basic_string<Character> value)
{
    if constexpr (std::is_same_v<Character, wchar_t>) {
        std::transform(value.begin(), value.end(), value.begin(),
            [](wchar_t character) {
                return static_cast<wchar_t>(std::towlower(character));
            });
    }
    return value;
}

inline std::filesystem::path comparison_path(
    const std::filesystem::path &value) noexcept
{
    std::error_code error;
    auto result = std::filesystem::weakly_canonical(value, error);
    if (error) {
        error.clear();
        result = value.is_absolute()
            ? value : std::filesystem::absolute(value, error);
        if (error) result = value;
    }
    return result.lexically_normal();
}

inline bool component_equal(const std::filesystem::path &left,
                            const std::filesystem::path &right)
{
    using Character = std::filesystem::path::value_type;
    if constexpr (std::is_same_v<Character, wchar_t>) {
        return comparison_text(left.native()) == comparison_text(right.native());
    } else {
        return left.native() == right.native();
    }
}

inline bool same_or_descendant(const std::filesystem::path &candidate,
                               const std::filesystem::path &parent) noexcept
{
    try {
        const auto child = comparison_path(candidate);
        const auto base = comparison_path(parent);
        auto child_part = child.begin();
        auto base_part = base.begin();
        for (; base_part != base.end(); ++base_part, ++child_part) {
            if (child_part == child.end()
                || !component_equal(*child_part, *base_part)) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

inline bool sanitize_paths(
    const std::vector<std::filesystem::path> &input,
    std::vector<std::filesystem::path> &output,
    std::string &error) noexcept
{
    try {
        if (input.empty()) {
            error = "file drop contains no paths";
            return false;
        }
        if (input.size() > maximum_path_count) {
            error = "file drop contains too many paths";
            return false;
        }
        output.clear();
        output.reserve(input.size());
        std::set<std::filesystem::path> seen;
        std::size_t total_bytes = 0;
        for (const auto &item : input) {
            if (item.empty() || !item.is_absolute()) {
                error = "file drop paths must be absolute";
                return false;
            }
            const auto native = item.native();
            if (native.size() > maximum_path_bytes
                    / sizeof(std::filesystem::path::value_type)) {
                error = "file drop path is too long";
                return false;
            }
            const std::size_t path_bytes = native.size()
                * sizeof(std::filesystem::path::value_type);
            if (path_bytes > maximum_payload_bytes - total_bytes) {
                error = "file drop path data is too large";
                return false;
            }
            total_bytes += path_bytes;
            if (native.find(typename std::filesystem::path::value_type{})
                != decltype(native)::npos) {
                error = "file drop path contains a NUL";
                return false;
            }
#if defined(_WIN32)
            const auto folded = comparison_text(native);
            if (folded.rfind(L"\\\\.\\", 0) == 0
                || folded.rfind(L"\\??\\", 0) == 0
                || folded.rfind(L"\\\\?\\globalroot\\", 0) == 0) {
                error = "Windows device namespace paths cannot be dragged";
                return false;
            }
#endif
            auto normalized = item.lexically_normal();
            auto key = normalized;
#if defined(_WIN32)
            key = std::filesystem::path(comparison_text(key.native()));
#endif
            if (seen.insert(std::move(key)).second) {
                output.push_back(std::move(normalized));
            }
        }
        if (output.empty()) {
            error = "file drop contains no usable paths";
            return false;
        }
        return true;
    } catch (const std::exception &exception) {
        error = exception.what();
        return false;
    } catch (...) {
        error = "file drop path validation failed";
        return false;
    }
}

inline bool validate_destination(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    std::string &error) noexcept
{
    try {
        if (destination.empty() || !destination.is_absolute()) {
            error = "drop destination must be an absolute path";
            return false;
        }
        std::vector<std::filesystem::path> sanitized;
        if (!sanitize_paths(sources, sanitized, error)) {
            return false;
        }
        for (const auto &source : sanitized) {
            if (same_or_descendant(destination, source)) {
                error = "cannot drop an item onto itself or beneath itself";
                return false;
            }
        }
        error.clear();
        return true;
    } catch (...) {
        error = "drop destination validation failed";
        return false;
    }
}

inline FileDropDecodeResult decode_slint_input(
    const SlintFileDropInput &input) noexcept
{
    FileDropDecodeResult result;
    try {
        std::vector<std::filesystem::path> candidates;
        if (!input.native_paths.empty()) {
            candidates = input.native_paths;
        } else {
            if (input.plain_text_utf8.empty()) {
                result.error = "Slint drop data has no file representation";
                return result;
            }
            if (input.plain_text_utf8.size() > maximum_payload_bytes
                || input.plain_text_utf8.find('\0') != std::string::npos
                || !valid_utf8(input.plain_text_utf8)) {
                result.error = "Slint drop text is malformed or too large";
                return result;
            }
            std::size_t start = 0;
            while (start <= input.plain_text_utf8.size()) {
                const auto end = input.plain_text_utf8.find('\n', start);
                auto line = std::string_view(input.plain_text_utf8).substr(
                    start, end == std::string::npos
                        ? input.plain_text_utf8.size() - start : end - start);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (!line.empty() && line.front() != '#') {
                    std::filesystem::path path;
                    if (starts_with_file_scheme(line)) {
                        if (!path_from_file_uri(line, path, result.error)) {
                            return result;
                        }
                    } else if (!path_from_utf8(line, path, result.error)) {
                        return result;
                    }
                    candidates.push_back(std::move(path));
                    if (candidates.size() > maximum_path_count) {
                        result.error = "Slint drop contains too many paths";
                        return result;
                    }
                }
                if (end == std::string::npos) break;
                start = end + 1;
            }
        }
        if (!sanitize_paths(candidates, result.paths, result.error)) {
            result.paths.clear();
            return result;
        }
        result.effect = choose_effect(input.proposed_effect,
                                      input.allowed_effects,
                                      input.fallback_effect);
        if (input.reject_recursive_drop
            && result.effect != FileDragEffect::Link) {
            if (input.destination.empty()) {
                result.paths.clear();
                result.error =
                    "drop destination is required for recursive-drop protection";
                return result;
            }
            if (!validate_destination(result.paths, input.destination,
                                      result.error)) {
                result.paths.clear();
                return result;
            }
        }
        if (result.effect == FileDragEffect::None) {
            result.paths.clear();
            result.error = "Slint drop has no permitted effect";
        }
    } catch (const std::exception &exception) {
        result.paths.clear();
        result.effect = FileDragEffect::None;
        result.error = exception.what();
    } catch (...) {
        result.paths.clear();
        result.effect = FileDragEffect::None;
        result.error = "Slint file drop decoding failed";
    }
    return result;
}

} // namespace pbfiler::platform::file_drag_drop_detail
