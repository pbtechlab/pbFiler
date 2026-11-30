#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winver.h>
#else
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace {

struct Options {
    unsigned long long pid = 0;
    std::string mode;
    std::filesystem::path payload;
    std::filesystem::path target;
    std::filesystem::path restart;
    std::filesystem::path status;
    std::string version;
#if defined(__APPLE__)
    uid_t uid = 0;
#endif
};

#if defined(_WIN32)
std::string ascii(std::wstring_view value)
{
    std::string result;
    result.reserve(value.size());
    for (const auto character : value) {
        if (character < 0x20 || character > 0x7e) return {};
        result.push_back(static_cast<char>(character));
    }
    return result;
}

std::optional<Options> parse_options(int argc, wchar_t **argv)
{
    if (argc != 15) return std::nullopt;
    std::map<std::wstring, std::wstring> values;
    for (int index = 1; index + 1 < argc; index += 2) {
        const std::wstring key = argv[index];
        if (!key.starts_with(L"--") || !values.emplace(key, argv[index + 1]).second)
            return std::nullopt;
    }
    const std::array required{L"--pid", L"--mode", L"--payload", L"--target",
                              L"--restart", L"--status", L"--version"};
    for (const auto *key : required) if (!values.contains(key)) return std::nullopt;
    Options result;
    try { result.pid = std::stoull(values.at(L"--pid")); }
    catch (...) { return std::nullopt; }
    result.mode = ascii(values.at(L"--mode"));
    result.payload = values.at(L"--payload");
    result.target = values.at(L"--target");
    result.restart = values.at(L"--restart");
    result.status = values.at(L"--status");
    result.version = ascii(values.at(L"--version"));
    if (result.pid == 0 || result.pid > std::numeric_limits<DWORD>::max()
        || (result.mode != "installer" && result.mode != "portable")
        || result.payload.empty() || result.target.empty() || result.restart.empty()
        || result.status.empty() || result.version.empty()) return std::nullopt;
    return result;
}
#else
std::optional<Options> parse_options(int argc, char **argv)
{
    if (argc != 17) return std::nullopt;
    std::map<std::string, std::string> values;
    for (int index = 1; index + 1 < argc; index += 2) {
        const std::string key = argv[index];
        if (!key.starts_with("--") || !values.emplace(key, argv[index + 1]).second)
            return std::nullopt;
    }
    const std::array required{"--pid", "--mode", "--payload", "--target",
                              "--restart", "--status", "--version", "--uid"};
    for (const auto *key : required) if (!values.contains(key)) return std::nullopt;
    Options result;
    try { result.pid = std::stoull(values.at("--pid")); }
    catch (...) { return std::nullopt; }
    result.mode = values.at("--mode");
    result.payload = values.at("--payload");
    result.target = values.at("--target");
    result.restart = values.at("--restart");
    result.status = values.at("--status");
    result.version = values.at("--version");
    unsigned long long uid = 0;
    try { uid = std::stoull(values.at("--uid")); }
    catch (...) { return std::nullopt; }
    if (uid > static_cast<unsigned long long>(std::numeric_limits<uid_t>::max()))
        return std::nullopt;
    result.uid = static_cast<uid_t>(uid);
    if (result.pid == 0
        || result.pid > static_cast<unsigned long long>(std::numeric_limits<pid_t>::max())
        || (result.mode != "installer" && result.mode != "portable")
        || result.payload.empty() || result.target.empty() || result.restart.empty()
        || result.status.empty() || result.version.empty()) return std::nullopt;
    return result;
}
#endif

void write_status(const std::filesystem::path &file, bool success, std::string_view message)
{
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) return;
    auto temporary = file;
    temporary += ".tmp";
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) return;
    output << (success ? "success\n" : "failure\n") << message << '\n';
    output.close();
    if (!output) return;
    std::filesystem::remove(file, error);
    error.clear();
    std::filesystem::rename(temporary, file, error);
}

void wait_for_process(unsigned long long pid)
{
#if defined(_WIN32)
    const auto process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process) { WaitForSingleObject(process, INFINITE); CloseHandle(process); }
#else
    for (;;) {
        if (kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
#endif
}

std::string normalized_version(std::string value)
{
    if (!value.empty() && (value.front() == 'v' || value.front() == 'V')) value.erase(value.begin());
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n'
                              || value.back() == ' ' || value.back() == '\t')) value.pop_back();
    return value;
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

bool launch(const std::filesystem::path &file, std::wstring parameters,
            bool wait, DWORD *exit_code = nullptr)
{
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"open";
    info.lpFile = file.c_str();
    info.lpParameters = parameters.empty() ? nullptr : parameters.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info) || !info.hProcess) return false;
    if (wait) {
        WaitForSingleObject(info.hProcess, INFINITE);
        if (exit_code) GetExitCodeProcess(info.hProcess, exit_code);
    }
    CloseHandle(info.hProcess);
    return true;
}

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
#else
bool spawn_and_wait(const std::filesystem::path &program,
                    const std::vector<std::string> &arguments,
                    std::string *captured = nullptr)
{
    int pipes[2]{-1, -1};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    if (captured) {
        if (pipe(pipes) != 0) { posix_spawn_file_actions_destroy(&actions); return false; }
        posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&actions, pipes[1], STDERR_FILENO);
        posix_spawn_file_actions_addclose(&actions, pipes[0]);
        posix_spawn_file_actions_addclose(&actions, pipes[1]);
    }
    std::vector<std::string> storage{program.string()};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char *> argv;
    for (auto &item : storage) argv.push_back(item.data());
    argv.push_back(nullptr);
    pid_t child{};
    const int started = posix_spawn(&child, program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (captured) close(pipes[1]);
    if (started != 0) { if (captured) close(pipes[0]); return false; }
    if (captured) {
        std::array<char, 1024> bytes{};
        for (;;) {
            const auto count = read(pipes[0], bytes.data(), bytes.size());
            if (count <= 0) break;
            if (captured->size() + static_cast<std::size_t>(count) <= 64 * 1024)
                captured->append(bytes.data(), static_cast<std::size_t>(count));
        }
        close(pipes[0]);
    }
    int value = 0;
    while (waitpid(child, &value, 0) < 0) if (errno != EINTR) return false;
    return WIFEXITED(value) && WEXITSTATUS(value) == 0;
}

bool launch_app(const std::filesystem::path &app, const std::filesystem::path &status,
                uid_t original_uid)
{
    if (geteuid() == 0 && original_uid != 0) {
        return spawn_and_wait("/bin/launchctl",
            {"asuser", std::to_string(static_cast<unsigned long long>(original_uid)),
             "/usr/bin/open", "-n", app.string(), "--args", "--update-result",
             status.string()});
    }
    return spawn_and_wait("/usr/bin/open",
        {"-n", app.string(), "--args", "--update-result", status.string()});
}

std::string bundle_version(const std::filesystem::path &app)
{
    std::string output;
    if (!spawn_and_wait("/usr/libexec/PlistBuddy",
            {"-c", "Print :CFBundleShortVersionString",
             (app / "Contents/Info.plist").string()}, &output)) return {};
    return normalized_version(std::move(output));
}
#endif

bool safe_relative(const std::filesystem::path &relative)
{
    if (relative.empty() || relative.is_absolute() || relative.has_root_name()) return false;
    for (const auto &component : relative)
        if (component.empty() || component == "." || component == "..") return false;
    return true;
}

#if defined(_WIN32)
bool overlay_portable(const std::filesystem::path &payload,
                      const std::filesystem::path &target,
                      const std::filesystem::path &work,
                      std::string_view expected_version,
                      std::string &error)
{
    const auto backup = work / "backup";
    std::error_code ec;
    if (!std::filesystem::is_directory(payload, ec) || ec
        || !std::filesystem::is_directory(target, ec) || ec) {
        error = "update.install_failed"; return false;
    }
    std::filesystem::remove_all(backup, ec);
    ec.clear();
    std::filesystem::create_directories(backup, ec);
    if (ec) { error = "update.backup_failed"; return false; }
    std::vector<std::filesystem::path> installed;
    std::vector<std::filesystem::path> backed_up;
    for (std::filesystem::recursive_directory_iterator iterator(payload,
             std::filesystem::directory_options::none, ec), end;
         iterator != end && !ec; iterator.increment(ec)) {
        const auto status = iterator->symlink_status(ec);
        if (ec || std::filesystem::is_symlink(status)) {
            error = "update.archive_invalid"; break;
        }
        if (!std::filesystem::is_regular_file(status)) continue;
        const auto relative = std::filesystem::relative(iterator->path(), payload, ec);
        if (ec || !safe_relative(relative)) { error = "update.archive_invalid"; break; }
        const auto destination = target / relative;
        const auto saved = backup / relative;
        std::filesystem::create_directories(destination.parent_path(), ec);
        if (ec) { error = "update.install_failed"; break; }
        if (std::filesystem::exists(destination, ec) && !ec) {
            std::filesystem::create_directories(saved.parent_path(), ec);
            if (!ec) std::filesystem::copy_file(destination, saved,
                std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) { error = "update.backup_failed"; break; }
            backed_up.push_back(relative);
        }
        auto temporary = destination;
        temporary += L".pbfiler-update-new";
        std::filesystem::remove(temporary, ec);
        ec.clear();
        std::filesystem::copy_file(iterator->path(), temporary,
            std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) { error = "update.install_failed"; break; }
        if (!MoveFileExW(temporary.c_str(), destination.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::filesystem::remove(temporary, ec);
            error = "update.install_failed"; break;
        }
        installed.push_back(relative);
    }
    if (!ec && error.empty()
        && normalized_version(windows_product_version(target / "pbFiler.exe"))
            != normalized_version(std::string(expected_version))) {
        error = "update.version_mismatch";
    }
    if (!ec && error.empty()) {
        std::filesystem::remove_all(backup, ec);
        return true;
    }
    ec.clear();
    for (auto iterator = installed.rbegin(); iterator != installed.rend(); ++iterator)
        std::filesystem::remove(target / *iterator, ec);
    for (auto iterator = backed_up.rbegin(); iterator != backed_up.rend(); ++iterator) {
        const auto destination = target / *iterator;
        std::filesystem::create_directories(destination.parent_path(), ec);
        std::filesystem::copy_file(backup / *iterator, destination,
            std::filesystem::copy_options::overwrite_existing, ec);
    }
    if (error.empty()) error = "update.install_failed";
    return false;
}
#else
bool replace_bundle(const std::filesystem::path &payload,
                    const std::filesystem::path &target,
                    std::string_view expected_version,
                    std::string &error)
{
    const auto next = payload / "pbFiler.app";
    const auto suffix = std::to_string(static_cast<unsigned long long>(getpid()));
    const auto staged = target.parent_path() / (".pbFiler-update-" + suffix + ".app");
    const auto backup = target.parent_path() / (".pbFiler-previous-" + suffix + ".app");
    std::error_code ec;
    if (!std::filesystem::is_directory(next, ec) || ec) {
        error = "update.archive_invalid"; return false;
    }
    std::filesystem::remove_all(staged, ec);
    ec.clear();
    std::filesystem::remove_all(backup, ec);
    ec.clear();
    if (!spawn_and_wait("/usr/bin/ditto", {next.string(), staged.string()})) {
        error = "update.install_failed"; return false;
    }
    if (bundle_version(staged) != normalized_version(std::string(expected_version))) {
        std::filesystem::remove_all(staged, ec);
        error = "update.version_mismatch"; return false;
    }
    if (std::filesystem::exists(target, ec)) {
        std::filesystem::rename(target, backup, ec);
        if (ec) {
            std::filesystem::remove_all(staged, ec);
            error = "update.backup_failed"; return false;
        }
    }
    std::filesystem::rename(staged, target, ec);
    if (!ec && bundle_version(target) == normalized_version(std::string(expected_version))) {
        std::filesystem::remove_all(backup, ec);
        return true;
    }
    if (!ec) error = "update.version_mismatch";
    std::filesystem::remove_all(target, ec);
    if (std::filesystem::exists(backup)) {
        std::error_code restore;
        std::filesystem::rename(backup, target, restore);
    }
    std::filesystem::remove_all(staged, ec);
    if (error.empty()) error = "update.install_failed";
    return false;
}
#endif

bool installed_version_matches(const Options &options)
{
    const auto expected = normalized_version(options.version);
#if defined(_WIN32)
    return normalized_version(windows_product_version(options.target / "pbFiler.exe")) == expected;
#else
    return bundle_version(options.target) == expected;
#endif
}

int run(const Options &options)
{
    wait_for_process(options.pid);
    std::string error;
    bool success = false;
    if (options.mode == "installer") {
#if defined(_WIN32)
        DWORD code = 1;
        success = launch(options.payload, {}, true, &code) && code == 0;
#else
        success = spawn_and_wait("/usr/bin/open", {"-W", "-n", options.payload.string()});
#endif
        if (!success) error = "update.installer_failed";
    } else {
#if defined(_WIN32)
        success = overlay_portable(options.payload, options.target,
                                   options.status.parent_path(), options.version, error);
#else
        success = replace_bundle(options.payload, options.target, options.version, error);
#endif
    }
    if (success && !installed_version_matches(options)) {
        success = false;
        error = "update.version_mismatch";
    }
    write_status(options.status, success, success ? "update.completed" : error);
    if (std::filesystem::exists(options.restart)) {
#if defined(_WIN32)
        launch(options.restart, L"--update-result " + quote(options.status.native()), false);
#else
        launch_app(options.restart, options.status, options.uid);
#endif
    }
    return success ? 0 : 1;
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
{
    const auto options = parse_options(argc, argv);
    return options ? run(*options) : 2;
}
