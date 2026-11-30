#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>

namespace pbfiler::platform {
inline std::string utf8_argument(const wchar_t *value)
{
    const int length = lstrlenW(value);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, value, length, nullptr, 0, nullptr, nullptr);
    std::string result(bytes > 0 ? static_cast<size_t>(bytes) : 0, '\0');
    if (bytes > 0 && WideCharToMultiByte(CP_UTF8, 0, value, length,
            result.data(), bytes, nullptr, nullptr) != bytes) return {};
    return result;
}
} // namespace pbfiler::platform
