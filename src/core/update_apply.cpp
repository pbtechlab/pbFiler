#include "core/update_apply.h"

#include "core/icon_library.h"
#include "core/path.h"
#include "platform/platform_actions.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winver.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <spawn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace pbfiler::update {
namespace {

bool cancelled(std::stop_token stop, std::string &error)
{
    if (!stop.stop_requested()) return false;
    error = "update.cancelled";
    return true;
}

std::filesystem::path system_tool(const char *name)
{
#if defined(_WIN32)
    std::array<wchar_t, MAX_PATH> directory{};
    const auto count = GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    if (!count || count >= directory.size()) return {};
    return std::filesystem::path(directory.data()) / (std::string(name) + ".exe");
#else
    return std::filesystem::path("/usr/bin") / name;
#endif
}

bool safe_archive_name(std::string name)
{
    if (name.empty() || name.front() == '/' || name.front() == '\\'
        || name.find('\\') != std::string::npos || name.find(':') != std::string::npos
        || name.find('\0') != std::string::npos) return false;
    while (!name.empty() && name.back() == '/') name.pop_back();
    if (name.empty()) return true;
    std::size_t start = 0;
    while (start <= name.size()) {
        const auto end = name.find('/', start);
        const auto part = name.substr(start, end == std::string::npos ? end : end - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

#if defined(_WIN32)
std::wstring quote(std::wstring_view value)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (const auto ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        result.append(slashes * (ch == L'\"' ? 2 : 1), L'\\');
        slashes = 0;
        if (ch == L'\"') result += L'\\';
        result += ch;
    }
    result.append(slashes * 2, L'\\');
    return result + L'\"';
}

bool run_capture(const std::filesystem::path &program,
                 const std::vector<std::string> &arguments,
                 std::stop_token stop, std::string &output)
{
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &security, 0)) return false;
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = write_pipe;
    startup.hStdError = write_pipe;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    auto command = quote(program.native());
    for (const auto &argument : arguments) command += L" " + quote(path::from_utf8(argument).native());
    PROCESS_INFORMATION process{};
    const bool started = CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    CloseHandle(write_pipe);
    if (!started) { CloseHandle(read_pipe); return false; }
    CloseHandle(process.hThread);
    std::array<char, 8192> bytes{};
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available) {
            DWORD read = 0;
            if (!ReadFile(read_pipe, bytes.data(),
                std::min<DWORD>(available, static_cast<DWORD>(bytes.size())), &read, nullptr)) break;
            if (output.size() + read > 8 * 1024 * 1024) {
                TerminateProcess(process.hProcess, 1);
                break;
            }
            output.append(bytes.data(), read);
        } else if (WaitForSingleObject(process.hProcess, 50) != WAIT_TIMEOUT) break;
        if (stop.stop_requested()) { TerminateProcess(process.hProcess, 1); break; }
    }
    WaitForSingleObject(process.hProcess, 5000);
    // The process can exit while bytes are still buffered in the pipe.
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(read_pipe, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)
            || read == 0) break;
        if (output.size() + read > 8 * 1024 * 1024) break;
        output.append(bytes.data(), read);
    }
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(read_pipe);
    CloseHandle(process.hProcess);
    return code == 0 && !stop.stop_requested();
}
#else
bool run_capture(const std::filesystem::path &program,
                 const std::vector<std::string> &arguments,
                 std::stop_token stop, std::string &output)
{
    int pipes[2]{};
    if (pipe(pipes) != 0) return false;
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(pipes[0]); close(pipes[1]); return false;
    }
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipes[0]);
    posix_spawn_file_actions_addclose(&actions, pipes[1]);
    std::vector<std::string> storage{path::to_utf8(program)};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char *> argv;
    for (auto &item : storage) argv.push_back(item.data());
    argv.push_back(nullptr);
    pid_t child{};
    const int started = posix_spawn(&child, program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipes[1]);
    if (started != 0) { close(pipes[0]); return false; }
    fcntl(pipes[0], F_SETFL, O_NONBLOCK);
    std::array<char, 8192> bytes{};
    int status = 0;
    for (;;) {
        const auto count = read(pipes[0], bytes.data(), bytes.size());
        if (count > 0) {
            if (output.size() + static_cast<std::size_t>(count) > 8 * 1024 * 1024) {
                kill(child, SIGKILL);
            } else output.append(bytes.data(), static_cast<std::size_t>(count));
        }
        const auto waited = waitpid(child, &status, WNOHANG);
        if (waited == child) break;
        if (waited < 0) { status = 1; break; }
        if (stop.stop_requested()) kill(child, SIGTERM);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    for (;;) {
        const auto count = read(pipes[0], bytes.data(), bytes.size());
        if (count <= 0) break;
        output.append(bytes.data(), static_cast<std::size_t>(count));
    }
    close(pipes[0]);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && !stop.stop_requested();
}
#endif

bool run_quiet(const std::filesystem::path &program,
               const std::vector<std::string> &arguments, std::stop_token stop)
{
    std::string ignored;
    return run_capture(program, arguments, stop, ignored);
}

bool validate_archive_listing(const std::string &listing, std::string &error,
                              std::size_t &entry_count)
{
    std::istringstream lines(listing);
    std::string line;
    entry_count = 0;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        ++entry_count;
        if (!safe_archive_name(line)) { error = "update.archive_invalid"; return false; }
    }
    if (entry_count == 0) { error = "update.archive_invalid"; return false; }
    return true;
}

bool validate_archive_type_listing(const std::string &listing,
                                   std::size_t expected_entries,
                                   std::string &error)
{
    const auto mode_character = [](char value, bool first) {
        constexpr std::string_view first_characters = "-dlcbps";
        constexpr std::string_view permission_characters = "rwxstST-";
        return (first ? first_characters : permission_characters).find(value)
            != std::string_view::npos;
    };
    std::istringstream lines(listing);
    std::string line;
    std::size_t entries = 0;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < 10 || !mode_character(line[0], true)
            || !std::all_of(line.begin() + 1, line.begin() + 10,
                [&](char value) { return mode_character(value, false); })) {
            continue; // zipinfo has a short archive header and footer.
        }
        ++entries;
        if (line[0] != '-' && line[0] != 'd') {
            error = "update.archive_invalid";
            return false;
        }
    }
    if (entries != expected_entries) {
        error = "update.archive_invalid";
        return false;
    }
    return true;
}

bool validate_tree(const std::filesystem::path &root, std::string &error)
{
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator iterator(root,
             std::filesystem::directory_options::skip_permission_denied, ec), end;
         iterator != end && !ec; iterator.increment(ec)) {
        const auto status = iterator->symlink_status(ec);
        if (ec || std::filesystem::is_symlink(status)) {
            error = "update.archive_invalid"; return false;
        }
#if defined(_WIN32)
        const auto attributes = GetFileAttributesW(iterator->path().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            error = "update.archive_invalid"; return false;
        }
#endif
    }
    if (ec) { error = "update.archive_invalid"; return false; }
    return true;
}

std::string normalized_version(std::string value)
{
    if (!value.empty() && (value.front() == 'v' || value.front() == 'V')) value.erase(value.begin());
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) value.pop_back();
    return value;
}

#if defined(_WIN32)
std::string windows_product_version(const std::filesystem::path &file)
{
    DWORD unused = 0;
    const auto size = GetFileVersionInfoSizeW(file.c_str(), &unused);
    if (!size) return {};
    std::vector<unsigned char> data(size);
    if (!GetFileVersionInfoW(file.c_str(), 0, size, data.data())) return {};
    VS_FIXEDFILEINFO *info = nullptr;
    UINT length = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void **>(&info), &length)
        || !info || length < sizeof(*info)) return {};
    return std::to_string(HIWORD(info->dwProductVersionMS)) + "."
        + std::to_string(LOWORD(info->dwProductVersionMS)) + "."
        + std::to_string(HIWORD(info->dwProductVersionLS));
}
#endif

bool verify_portable_payload(const std::filesystem::path &payload,
                             std::string_view version, std::stop_token stop,
                             std::string &error)
{
#if defined(_WIN32)
    const auto executable = payload / "pbFiler.exe";
    if (!std::filesystem::is_regular_file(executable)
        || !std::filesystem::is_regular_file(payload / "slint_cpp.dll")) {
        error = "update.archive_invalid"; return false;
    }
    const auto signature = verify_executable_signature(executable);
    if (signature == SignatureStatus::Invalid) { error = "update.signature_invalid"; return false; }
    if (windows_product_version(executable) != normalized_version(std::string(version))) {
        error = "update.version_mismatch"; return false;
    }
#elif defined(__APPLE__)
    const auto app = payload / "pbFiler.app";
    if (!std::filesystem::is_regular_file(app / "Contents/MacOS/pbFiler")) {
        error = "update.archive_invalid"; return false;
    }
    if (!run_quiet("/usr/bin/codesign", {"--verify", "--deep", "--strict", path::to_utf8(app)}, stop)
        || !run_quiet("/usr/sbin/spctl", {"--assess", "--type", "execute", path::to_utf8(app)}, stop)) {
        if (stop.stop_requested()) { error = "update.cancelled"; return false; }
        error = "update.signature_invalid"; return false;
    }
    std::string actual;
    if (!run_capture("/usr/libexec/PlistBuddy",
            {"-c", "Print :CFBundleShortVersionString", path::to_utf8(app / "Contents/Info.plist")}, stop, actual)
        || normalized_version(actual) != normalized_version(std::string(version))) {
        if (stop.stop_requested()) { error = "update.cancelled"; return false; }
        error = "update.version_mismatch"; return false;
    }
#endif
    return true;
}

std::filesystem::path updater_source()
{
#if defined(_WIN32)
    return platform::executable_path().parent_path() / "pbFilerUpdater.exe";
#elif defined(__APPLE__)
    return platform::executable_path().parent_path().parent_path() / "Helpers/pbFilerUpdater";
#else
    return {};
#endif
}

bool target_directory_writable(const std::filesystem::path &directory)
{
#if defined(_WIN32)
    const auto probe = directory / (L".pbfiler-update-access-"
        + std::to_wstring(GetCurrentProcessId()) + L"-"
        + std::to_wstring(GetTickCount64()) + L".tmp");
    const auto file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
#else
    return access(directory.c_str(), W_OK) == 0;
#endif
}

} // namespace

std::string platform_name()
{
#if defined(_WIN32)
    return "windows-x64";
#elif defined(__APPLE__)
    return "macos-arm64";
#else
    return {};
#endif
}

std::string asset_suffix(Distribution distribution)
{
#if defined(_WIN32)
    if (distribution == Distribution::Installer) return "win-x64-setup.exe";
    if (distribution == Distribution::Portable) return "win-x64.zip";
#elif defined(__APPLE__)
    if (distribution == Distribution::Installer) return "mac-arm64.pkg";
    if (distribution == Distribution::Portable) return "mac-arm64.zip";
#endif
    return {};
}

bool prepare_downloaded_update(Distribution distribution, const Metadata &metadata,
    const std::filesystem::path &archive, const std::filesystem::path &work_directory,
    std::stop_token stop, PreparedUpdate &prepared, std::string &error)
{
    if (cancelled(stop, error)) return false;
    prepared = {};
    prepared.distribution = distribution;
    prepared.staging_directory = work_directory;
    prepared.version = metadata.version;
    if (distribution == Distribution::Installer) {
#if defined(_WIN32)
        if (verify_executable_signature(archive) == SignatureStatus::Invalid) {
            error = "update.signature_invalid"; return false;
        }
        prepared.target = platform::executable_path().parent_path();
        prepared.restart_executable = prepared.target / "pbFiler.exe";
#elif defined(__APPLE__)
        if (!verify_macos_package(archive)) { error = "update.signature_invalid"; return false; }
        prepared.target = "/Applications/pbFiler.app";
        prepared.restart_executable = prepared.target;
#endif
        prepared.payload = archive;
        return true;
    }
    if (distribution != Distribution::Portable) { error = "update.distribution_unknown"; return false; }
    const auto extracted = work_directory / "payload";
    std::error_code ec;
    std::filesystem::create_directories(extracted, ec);
    if (ec) { error = "update.prepare_failed"; return false; }
    std::string listing;
    std::string type_listing;
    std::size_t entry_count = 0;
#if defined(_WIN32)
    const auto tar = system_tool("tar");
    if (tar.empty() || !run_capture(tar, {"-tf", path::to_utf8(archive)}, stop, listing)
        || !validate_archive_listing(listing, error, entry_count)
        || !run_capture(tar, {"-tvf", path::to_utf8(archive)}, stop, type_listing)
        || !validate_archive_type_listing(type_listing, entry_count, error)
        || !run_quiet(tar, {"-xf", path::to_utf8(archive), "-C", path::to_utf8(extracted)}, stop)) {
        if (error.empty()) error = stop.stop_requested() ? "update.cancelled" : "update.extract_failed";
        return false;
    }
#elif defined(__APPLE__)
    if (!run_capture("/usr/bin/unzip", {"-Z1", path::to_utf8(archive)}, stop, listing)
        || !validate_archive_listing(listing, error, entry_count)
        || !run_capture("/usr/bin/unzip", {"-Z", "-l", path::to_utf8(archive)}, stop,
            type_listing)
        || !validate_archive_type_listing(type_listing, entry_count, error)
        || !run_quiet("/usr/bin/ditto", {"-x", "-k", path::to_utf8(archive), path::to_utf8(extracted)}, stop)) {
        if (error.empty()) error = stop.stop_requested() ? "update.cancelled" : "update.extract_failed";
        return false;
    }
#endif
    if (!validate_tree(extracted, error) || cancelled(stop, error)
        || !verify_portable_payload(extracted, metadata.version, stop, error)) return false;
#if defined(_WIN32)
    prepared.target = platform::executable_path().parent_path();
    prepared.restart_executable = prepared.target / "pbFiler.exe";
#elif defined(__APPLE__)
    auto executable = platform::executable_path();
    auto target = executable.parent_path().parent_path().parent_path();
    if (target.extension() != ".app") { error = "update.distribution_unknown"; return false; }
    prepared.target = std::move(target);
    prepared.restart_executable = prepared.target;
#endif
    prepared.payload = extracted;
    return true;
}

bool launch_prepared_update(const PreparedUpdate &prepared,
    const std::filesystem::path &status_file, std::string &error)
{
    if (prepared.distribution == Distribution::Portable) {
#if defined(__APPLE__)
        const auto install_directory = prepared.target.parent_path();
#else
        const auto &install_directory = prepared.target;
#endif
        // Both the helper and the extracted payload live in user-writable
        // staging. Run them only with the privileges used to prepare them.
        if (!target_directory_writable(install_directory)) {
            error = "update.target_read_only";
            return false;
        }
    }
    const auto source = updater_source();
    if (!std::filesystem::is_regular_file(source)) { error = "update.updater_missing"; return false; }
#if defined(_WIN32)
    const auto launcher = prepared.staging_directory / "pbFilerUpdater.exe";
#else
    const auto launcher = prepared.staging_directory / "pbFilerUpdater";
#endif
    std::error_code ec;
    std::filesystem::copy_file(source, launcher,
        std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) { error = "update.prepare_failed"; return false; }
#if defined(__APPLE__)
    std::filesystem::permissions(launcher,
        std::filesystem::perms::owner_exec | std::filesystem::perms::owner_read
            | std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ec);
    if (ec) { error = "update.prepare_failed"; return false; }
#endif
    std::vector<std::string> arguments{
        "--pid", std::to_string(
#if defined(_WIN32)
            GetCurrentProcessId()
#else
            getpid()
#endif
        ), "--mode", prepared.distribution == Distribution::Installer ? "installer" : "portable",
        "--payload", path::to_utf8(prepared.payload), "--target", path::to_utf8(prepared.target),
        "--restart", path::to_utf8(prepared.restart_executable), "--status", path::to_utf8(status_file),
        "--version", prepared.version};
#if defined(__APPLE__)
    arguments.insert(arguments.end(), {"--uid", std::to_string(getuid())});
#endif
#if defined(_WIN32)
    auto command = quote(launcher.native());
    for (const auto &argument : arguments) command += L" " + quote(path::from_utf8(argument).native());
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, prepared.staging_directory.c_str(),
            &startup, &process)) { error = "update.launch_failed"; return false; }
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
#elif defined(__APPLE__)
    std::vector<std::string> storage{path::to_utf8(launcher)};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char *> argv;
    for (auto &item : storage) argv.push_back(item.data());
    argv.push_back(nullptr);
    pid_t child{};
    if (posix_spawn(&child, launcher.c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
        error = "update.launch_failed"; return false;
    }
#endif
    return true;
}

void cleanup_update_work(const std::filesystem::path &updates_directory)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(updates_directory, ec) || ec) return;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (const auto &entry : std::filesystem::directory_iterator(updates_directory, ec)) {
        if (ec || !entry.is_directory(ec) || ec) continue;
        const auto age = now - entry.last_write_time(ec);
        if (!ec && age > std::chrono::hours(24 * 7)) std::filesystem::remove_all(entry.path(), ec);
        ec.clear();
    }
}

} // namespace pbfiler::update
