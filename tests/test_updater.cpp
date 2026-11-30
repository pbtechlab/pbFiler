#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace {
void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

#if defined(_WIN32)
std::wstring quote(std::wstring_view value)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (const auto character : value) {
        if (character == L'\\') { ++slashes; continue; }
        result.append(slashes * (character == L'\"' ? 2 : 1), L'\\');
        slashes = 0;
        if (character == L'\"') result += L'\\';
        result += character;
    }
    result.append(slashes * 2, L'\\');
    return result + L'\"';
}

int invoke(const std::filesystem::path &updater, const std::vector<std::wstring> &arguments)
{
    auto command = quote(updater.native());
    for (const auto &argument : arguments) command += L" " + quote(argument);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    require(CreateProcessW(updater.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process), "start updater");
    CloseHandle(process.hThread);
    require(WaitForSingleObject(process.hProcess, 30000) == WAIT_OBJECT_0, "updater timeout");
    DWORD code = 99;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}

DWORD exited_process_id()
{
    wchar_t system[MAX_PATH]{};
    require(GetSystemDirectoryW(system, MAX_PATH) != 0, "system directory");
    const auto command_processor = std::filesystem::path(system) / "cmd.exe";
    auto command = quote(command_processor.native()) + L" /d /c exit 0";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    require(CreateProcessW(command_processor.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process), "create exited process");
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, 10000);
    const auto id = process.dwProcessId;
    CloseHandle(process.hProcess);
    return id;
}
#else
int invoke(const std::filesystem::path &updater, const std::vector<std::string> &arguments)
{
    std::vector<std::string> storage{updater.string()};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char *> argv;
    for (auto &value : storage) argv.push_back(value.data());
    argv.push_back(nullptr);
    pid_t process{};
    require(posix_spawn(&process, updater.c_str(), nullptr, nullptr, argv.data(), environ) == 0,
        "start updater");
    int status = 0;
    while (waitpid(process, &status, 0) < 0) require(errno == EINTR, "wait updater");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}
#endif
}

int main(int argc, char **argv)
{
    require(argc == 4, "usage");
    const auto updater = std::filesystem::absolute(argv[1]);
    const auto application = std::filesystem::absolute(argv[2]);
    const std::string version = argv[3];
    auto fixture_name = std::filesystem::path("pbfiler-updater-");
#if defined(_WIN32)
    fixture_name += L"日本語-";
#else
    fixture_name += "unicode-";
#endif
    fixture_name += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / fixture_name;
    std::error_code error;
    std::filesystem::create_directories(root, error);
    require(!error, "create fixture");
    const auto status = root / "update-status.txt";
    const auto restart = root / "does-not-exist";
#if defined(_WIN32)
    const auto payload = root / "payload";
    const auto target = root / "target";
    std::filesystem::create_directories(payload);
    std::filesystem::create_directories(target);
    std::filesystem::copy_file(application, payload / "pbFiler.exe");
    std::filesystem::copy_file(application, target / "pbFiler.exe");
    { std::ofstream(payload / "new-version.txt") << "new"; }
    { std::ofstream(target / "settings.json") << "preserve"; }
    const auto code = invoke(updater, {
        L"--pid", std::to_wstring(exited_process_id()), L"--mode", L"portable",
        L"--payload", payload.native(), L"--target", target.native(),
        L"--restart", restart.native(), L"--status", status.native(),
        L"--version", std::wstring(version.begin(), version.end())});
    require(code == 0, "portable update success");
    require(std::filesystem::is_regular_file(target / "new-version.txt"), "new file installed");
    require(std::filesystem::is_regular_file(target / "settings.json"), "user file preserved");
#else
    const auto payload = root / "payload";
    const auto target = root / "pbFiler.app";
    const auto next = payload / "pbFiler.app";
    std::filesystem::create_directories(next / "Contents/MacOS");
    std::filesystem::create_directories(target / "Contents/MacOS");
    const auto plist = [version](const std::filesystem::path &file, const std::string &value) {
        std::ofstream output(file);
        output << "<?xml version=\"1.0\"?><plist><dict>"
               << "<key>CFBundleShortVersionString</key><string>" << value
               << "</string></dict></plist>";
    };
    plist(next / "Contents/Info.plist", version);
    plist(target / "Contents/Info.plist", "0.0.1");
    { std::ofstream(next / "Contents/MacOS/pbFiler") << "new"; }
    { std::ofstream(target / "Contents/MacOS/pbFiler") << "old"; }
    const auto code = invoke(updater, {
        "--pid", "2147483647", "--mode", "portable",
        "--payload", payload.string(), "--target", target.string(),
        "--restart", restart.string(), "--status", status.string(),
        "--version", version, "--uid", std::to_string(getuid())});
    require(code == 0, "portable update success");
    std::ifstream installed(target / "Contents/MacOS/pbFiler");
    std::string contents;
    installed >> contents;
    require(contents == "new", "new bundle installed");
#endif
    std::ifstream result(status);
    std::string first, second;
    std::getline(result, first);
    std::getline(result, second);
    require(first == "success" && second == "update.completed", "success status");

    const auto failure_status = root / "failure-status.txt";
#if defined(_WIN32)
    const auto failure_payload = root / "failure-payload";
    std::filesystem::create_directories(failure_payload);
    std::filesystem::copy_file(application, failure_payload / "pbFiler.exe");
    { std::ofstream(failure_payload / "overwritten.txt") << "candidate"; }
    { std::ofstream(failure_payload / "new-only.txt") << "candidate"; }
    { std::ofstream(target / "overwritten.txt") << "original"; }
    const auto failure_code = invoke(updater, {
        L"--pid", std::to_wstring(exited_process_id()), L"--mode", L"portable",
        L"--payload", failure_payload.native(), L"--target", target.native(),
        L"--restart", restart.native(), L"--status", failure_status.native(),
        L"--version", L"999.999.999"});
    require(failure_code == 1, "version mismatch must fail");
    std::ifstream restored(target / "overwritten.txt");
    std::string restored_contents;
    restored >> restored_contents;
    require(restored_contents == "original", "overwritten file was not restored");
    require(!std::filesystem::exists(target / "new-only.txt"), "new file was not rolled back");
    require(std::filesystem::is_regular_file(target / "settings.json"), "settings lost during rollback");
#else
    const auto failure_payload = root / "failure-payload";
    const auto failure_app = failure_payload / "pbFiler.app";
    std::filesystem::create_directories(failure_app / "Contents/MacOS");
    plist(failure_app / "Contents/Info.plist", version);
    { std::ofstream(failure_app / "Contents/MacOS/pbFiler") << "candidate"; }
    const auto failure_code = invoke(updater, {
        "--pid", "2147483647", "--mode", "portable",
        "--payload", failure_payload.string(), "--target", target.string(),
        "--restart", restart.string(), "--status", failure_status.string(),
        "--version", "999.999.999", "--uid", std::to_string(getuid())});
    require(failure_code == 1, "version mismatch must fail");
    std::ifstream restored(target / "Contents/MacOS/pbFiler");
    std::string restored_contents;
    restored >> restored_contents;
    require(restored_contents == "new", "installed bundle changed after rejected update");
#endif
    std::ifstream failure_result(failure_status);
    std::getline(failure_result, first);
    std::getline(failure_result, second);
    require(first == "failure" && second == "update.version_mismatch", "failure status");
    std::filesystem::remove_all(root, error);
    return 0;
}
