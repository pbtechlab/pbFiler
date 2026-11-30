#include "core/update_metadata.h"
#include "core/icon_library.h"
#include "core/path.h"

#include <algorithm>
#include <cctype>
#include <vector>
#include <array>
#include <fstream>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <wintrust.h>
#include <softpub.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
extern char **environ;
#endif

#include <nlohmann/json.hpp>

namespace pbfiler::update {
namespace {

std::optional<std::vector<std::string_view>> components(std::string_view version)
{
    if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) {
        version.remove_prefix(1);
    }
    if (version.empty() || version.size() > 256) return std::nullopt;
    std::vector<std::string_view> result;
    while (true) {
        const auto end = version.find('.');
        auto part = version.substr(0, end);
        if (part.empty() || !std::all_of(part.begin(), part.end(),
            [](unsigned char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
        while (part.size() > 1 && part.front() == '0') part.remove_prefix(1);
        result.push_back(part);
        if (result.size() > 32) return std::nullopt;
        if (end == std::string_view::npos) break;
        version.remove_prefix(end + 1);
    }
    return result;
}

bool valid_filename(std::string_view filename, std::string_view suffix)
{
    if (filename.empty() || filename.size() > 255 || suffix.empty()
        || !filename.ends_with(suffix) || filename == "." || filename == "..") return false;
    return std::all_of(filename.begin(), filename.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
    });
}

} // namespace

Distribution classify_windows_distribution(const std::filesystem::path &executable,
    const std::optional<std::filesystem::path> &registered_directory)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(executable, error) || error) return Distribution::Unknown;
    if (std::filesystem::is_regular_file(executable.parent_path() / ".pbfiler-portable", error))
        return Distribution::Portable;
    if (error && error != std::errc::no_such_file_or_directory) return Distribution::Unknown;
    if (!registered_directory) return Distribution::Portable;
    const bool same = std::filesystem::equivalent(executable.parent_path(), *registered_directory, error);
    if (error) return Distribution::Unknown;
    if (!same) return Distribution::Portable;
    const bool uninstaller = std::filesystem::is_regular_file(*registered_directory / "Uninstall.exe", error);
    if (error || !uninstaller) return Distribution::Unknown;
    return Distribution::Installer;
}

Distribution current_distribution()
{
#if defined(_WIN32)
    std::array<wchar_t, 32768> executable{};
    const auto n = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!n || n >= executable.size()) return Distribution::Unknown;
    std::array<wchar_t, 32768> registered{};
    DWORD size = static_cast<DWORD>(registered.size() * sizeof(wchar_t));
    const auto status = RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\pbFiler",
        L"InstallLocation", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
        nullptr, registered.data(), &size);
    if (status == ERROR_FILE_NOT_FOUND)
        return classify_windows_distribution(std::filesystem::path(executable.data()), std::nullopt);
    if (status != ERROR_SUCCESS || !registered[0]) return Distribution::Unknown;
    return classify_windows_distribution(std::filesystem::path(executable.data()),
        std::filesystem::path(registered.data()));
#elif defined(__APPLE__)
    std::array<char, 4096> executable{};
    std::uint32_t size = static_cast<std::uint32_t>(executable.size());
    if (_NSGetExecutablePath(executable.data(), &size) != 0) return Distribution::Unknown;
    std::error_code error;
    auto path = std::filesystem::weakly_canonical(executable.data(), error);
    if (error) return Distribution::Unknown;
    // Contents/MacOS/pbFiler -> pbFiler.app. A command-line build is not a
    // supported update target.
    if (path.parent_path().filename() != "MacOS"
        || path.parent_path().parent_path().filename() != "Contents") {
        return Distribution::Unknown;
    }
    const auto bundle = path.parent_path().parent_path().parent_path();
    if (bundle.extension() != ".app") return Distribution::Unknown;
    const auto resources = bundle / "Contents/Resources";
    // New packages carry a signed marker. The portable marker wins when a
    // ZIP was deliberately copied over an older receipt-bearing installation.
    if (std::filesystem::is_regular_file(resources / ".pbfiler-portable", error) && !error)
        return Distribution::Portable;
    error.clear();
    const auto applications = std::filesystem::weakly_canonical("/Applications/pbFiler.app", error);
    if (error || bundle != applications) return Distribution::Portable;
    error.clear();
    if (std::filesystem::is_regular_file(resources / ".pbfiler-installer", error) && !error)
        return Distribution::Installer;

    // Compatibility for PKGs published before the signed marker existed.
    char tool[] = "/usr/sbin/pkgutil";
    char info[] = "--pkg-info";
    char package[] = "com.pbtechlab.pbFiler";
    char *arguments[] = {tool, info, package, nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return Distribution::Unknown;
    const int added = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO,
            "/dev/null", O_WRONLY, 0)
        | posix_spawn_file_actions_addopen(&actions, STDERR_FILENO,
            "/dev/null", O_WRONLY, 0);
    pid_t child{};
    const int started = added ? added
        : posix_spawn(&child, tool, &actions, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (started != 0) return Distribution::Unknown;
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return Distribution::Unknown;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0
        ? Distribution::Installer : Distribution::Portable;
#else
    return Distribution::Unknown;
#endif
}

SignatureStatus verify_executable_signature(const std::filesystem::path &file)
{
#if defined(_WIN32)
    std::error_code error;
    if (!std::filesystem::is_regular_file(file, error) || error) return SignatureStatus::Invalid;
    WINTRUST_FILE_INFO info{};
    info.cbStruct = sizeof(info);
    info.pcwszFilePath = file.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const auto result = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);
    if (result == ERROR_SUCCESS) return SignatureStatus::Valid;
    if (result == TRUST_E_NOSIGNATURE) return SignatureStatus::Unsigned;
    return SignatureStatus::Invalid;
#else
    return SignatureStatus::Unsupported;
#endif
}

bool verify_macos_package(const std::filesystem::path &file)
{
#if defined(__APPLE__)
    std::error_code error;
    if (!std::filesystem::is_regular_file(file, error) || error || file.extension() != ".pkg") return false;
    const auto path = file.native();
    char executable[] = "/usr/sbin/spctl";
    char assess[] = "--assess";
    char type[] = "--type";
    char install[] = "install";
    char *arguments[] = {executable, assess, type, install, const_cast<char *>(path.c_str()), nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    const int added = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0)
        | posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t child{};
    const int started = added ? added : posix_spawn(&child, executable, &actions, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (started != 0) return false;
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#else
    (void)file;
    return false;
#endif
}

bool verify_download(const std::filesystem::path &file, const Metadata &metadata)
{
    std::error_code error;
    if (metadata.size == 0 || metadata.sha256.size() != 64
        || std::filesystem::file_size(file, error) != metadata.size || error) return false;
    std::ifstream input(file, std::ios::binary);
    if (!input) return false;
#if defined(_WIN32)
    struct Hash {
        BCRYPT_ALG_HANDLE algorithm{};
        BCRYPT_HASH_HANDLE hash{};
        ~Hash() { if (hash) BCryptDestroyHash(hash); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
    } state;
    if (BCryptOpenAlgorithmProvider(&state.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0
        || BCryptCreateHash(state.algorithm, &state.hash, nullptr, 0, nullptr, 0, 0) < 0) return false;
#elif defined(__APPLE__)
    CC_SHA256_CTX state;
    if (!CC_SHA256_Init(&state)) return false;
#else
    return false;
#endif
    std::array<unsigned char, 65536> buffer{};
    std::uint64_t total = 0;
    while (input) {
        input.read(reinterpret_cast<char *>(buffer.data()), buffer.size());
        const auto count = static_cast<unsigned long>(input.gcount());
        total += count;
        if (total > metadata.size) return false;
#if defined(_WIN32)
        if (BCryptHashData(state.hash, buffer.data(), count, 0) < 0) return false;
#elif defined(__APPLE__)
        if (!CC_SHA256_Update(&state, buffer.data(), static_cast<CC_LONG>(count))) return false;
#endif
    }
    if (!input.eof() || total != metadata.size) return false;
    std::array<unsigned char, 32> digest{};
#if defined(_WIN32)
    if (BCryptFinishHash(state.hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) return false;
#elif defined(__APPLE__)
    if (!CC_SHA256_Final(digest.data(), &state)) return false;
#endif
    constexpr char hex[] = "0123456789abcdef";
    std::string actual;
    for (auto byte : digest) { actual += hex[byte >> 4]; actual += hex[byte & 15]; }
    return actual == metadata.sha256;
}

std::optional<int> compare_versions(std::string_view left, std::string_view right)
{
    const auto a = components(left);
    const auto b = components(right);
    if (!a || !b) return std::nullopt;
    const auto count = std::max(a->size(), b->size());
    for (std::size_t i = 0; i < count; ++i) {
        const std::string_view x = i < a->size() ? (*a)[i] : "0";
        const std::string_view y = i < b->size() ? (*b)[i] : "0";
        if (x.size() != y.size()) return x.size() < y.size() ? -1 : 1;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

std::optional<Metadata> parse_metadata(std::string_view data, std::string_view app,
                                       std::string_view platform, std::string_view suffix)
{
    if (data.size() > 64 * 1024) return std::nullopt;
    const auto json = nlohmann::json::parse(data, nullptr, false);
    try {
        if (!json.is_object() || json.value("app", std::string{}) != app
            || json.value("platform", std::string{}) != platform) return std::nullopt;
        if (!json.at("version").is_string() || !json.at("filename").is_string()
            || !json.at("size").is_number_unsigned() || !json.at("sha256").is_string()) {
            return std::nullopt;
        }
        Metadata result{json.at("version").get<std::string>(),
                        json.at("filename").get<std::string>(),
                        json.at("size").get<std::uint64_t>(),
                        json.at("sha256").get<std::string>()};
        if (!components(result.version) || !valid_filename(result.filename, suffix)
            || result.size == 0 || result.sha256.size() != 64
            || !std::all_of(result.sha256.begin(), result.sha256.end(), [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
                    || (c >= 'A' && c <= 'F');
            })) return std::nullopt;
        std::transform(result.sha256.begin(), result.sha256.end(), result.sha256.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return result;
    } catch (const nlohmann::json::exception &) {
        return std::nullopt;
    }
}

namespace {
bool valid_request(std::string_view platform, std::string_view suffix)
{
    return (platform == "windows-x64" && (suffix == "win-x64-setup.exe" || suffix == "win-x64.zip"))
        || (platform == "macos-arm64" && (suffix == "mac-arm64.pkg" || suffix == "mac-arm64.zip"));
}
std::string relay_url(std::string_view platform, std::string_view suffix)
{
    return "https://pbtechlab.com/update/index.php?app=pbFiler&platform="
        + std::string(platform) + "&asset_suffix=" + std::string(suffix);
}
void fetch(const std::string &url, const std::filesystem::path &output,
           std::uint64_t max_size, std::stop_token stop)
{
    run_system_curl({"--disable", "--fail", "--silent", "--show-error", "--location",
        "--proto", "=https", "--proto-redir", "=https", "--max-redirs", "5",
        "--connect-timeout", "15", "--max-time", "120", "--max-filesize",
        std::to_string(max_size), "--output", path::to_utf8(output), url}, stop);
}
}

std::optional<Metadata> fetch_metadata(std::string_view platform, std::string_view suffix,
                                       const std::filesystem::path &staging, std::stop_token stop)
{
    if (!valid_request(platform, suffix)) return std::nullopt;
    const auto file = staging / "metadata.json";
    try {
        fetch(relay_url(platform, suffix), file, 65536, stop);
        std::error_code error;
        const auto size = std::filesystem::file_size(file, error);
        if (error || size > 65536) return std::nullopt;
        std::ifstream input(file, std::ios::binary);
        if (!input) return std::nullopt;
        const std::string data((std::istreambuf_iterator<char>(input)), {});
        return parse_metadata(data, "pbFiler", platform, suffix);
    } catch (...) { return std::nullopt; }
}

bool download_verified(std::string_view platform, std::string_view suffix,
                       const Metadata &metadata, const std::filesystem::path &destination,
                       std::stop_token stop, std::string *error_message)
{
    const auto fail = [error_message](const char *message) {
        if (error_message) *error_message = message;
        return false;
    };
    if (!valid_request(platform, suffix) || !components(metadata.version)
        || !valid_filename(metadata.filename, suffix) || metadata.size == 0
        || metadata.size > 1024ULL * 1024 * 1024 || metadata.sha256.size() != 64
        || !std::all_of(metadata.sha256.begin(), metadata.sha256.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
                || (c >= 'A' && c <= 'F');
        })) return fail("update.metadata_invalid");
    try {
        fetch(relay_url(platform, suffix) + "&action=download&version=" + metadata.version,
              destination, metadata.size, stop);
        if (stop.stop_requested()) {
            std::error_code ignored;
            std::filesystem::remove(destination, ignored);
            return fail("update.cancelled");
        }
        if (verify_download(destination, metadata)) {
            if (error_message) error_message->clear();
            return true;
        }
        std::error_code ignored;
        std::filesystem::remove(destination, ignored);
        return fail("update.integrity_failed");
    } catch (...) {
        if (stop.stop_requested()) {
            std::error_code ignored;
            std::filesystem::remove(destination, ignored);
            return fail("update.cancelled");
        }
    }
    std::error_code error;
    std::filesystem::remove(destination, error);
    return fail("update.download_failed");
}

} // namespace pbfiler::update
