#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <filesystem>
#include <fstream>
#include <string>

// A drop recipient without a console, native window, or desktop input.
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    wchar_t output[32768]{};
    if (!GetEnvironmentVariableW(L"PBFILER_DROP_TEST_OUTPUT", output, 32768)) return 2;
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 3;
    const auto temporary = std::filesystem::path(output).wstring() + L".tmp";
    std::ofstream stream(temporary, std::ios::binary);
    const int count = argc - 1;
    stream.write(reinterpret_cast<const char *>(&count), sizeof(count));
    for (int i = 1; i < argc; ++i) {
        const std::wstring value(argv[i]);
        const auto size = static_cast<unsigned int>(value.size());
        stream.write(reinterpret_cast<const char *>(&size), sizeof(size));
        stream.write(reinterpret_cast<const char *>(value.data()), size * sizeof(wchar_t));
    }
    LocalFree(argv);
    stream.close();
    return MoveFileExW(temporary.c_str(), output, MOVEFILE_REPLACE_EXISTING) ? 0 : 4;
}
