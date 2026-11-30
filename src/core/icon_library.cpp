#include "core/icon_library.h"
#include "core/path.h"
#include <array>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <thread>
#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#else
#include <CommonCrypto/CommonDigest.h>
#include <spawn.h>
#include <sys/wait.h>
#include <signal.h>
extern char **environ;
#endif

namespace pbfiler {
namespace {
using namespace std::chrono_literals;
void cancelled(std::stop_token stop) {
    if (stop.stop_requested()) throw std::runtime_error("icons.download_cancelled");
}
void report(const std::function<void(std::string_view)> &progress, std::string_view stage) {
    if (progress) progress(stage);
}
std::filesystem::path system_tool(const char *name) {
#if defined(_WIN32)
    std::array<wchar_t, MAX_PATH> directory{};
    const auto size = GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    if (!size || size >= directory.size()) throw std::runtime_error("icons.tools_unavailable");
    return std::filesystem::path(directory.data()) / (std::string(name) + ".exe");
#else
    return std::filesystem::path("/usr/bin") / name;
#endif
}
void run_tool(const char *name, const std::vector<std::string> &args,
    std::stop_token stop, std::string_view error_key) {
    cancelled(stop);
    const auto tool = system_tool(name);
#if defined(_WIN32)
    const auto quote = [](std::wstring_view input) {
        std::wstring result = L"\"";
        std::size_t slashes = 0;
        for (const auto ch : input) {
            if (ch == L'\\') { ++slashes; continue; }
            result.append(slashes * (ch == L'\"' ? 2 : 1), L'\\');
            slashes = 0;
            if (ch == L'\"') result += L'\\';
            result += ch;
        }
        result.append(slashes * 2, L'\\');
        return result + L'\"';
    };
    auto command = quote(tool.native());
    for (const auto &arg : args) command += L" " + quote(path::from_utf8(arg).native());
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
        throw std::runtime_error("icons.tools_unavailable");
    CloseHandle(process.hThread);
    const auto deadline = std::chrono::steady_clock::now() + 150s;
    bool interrupted = false;
    while (WaitForSingleObject(process.hProcess, 100) == WAIT_TIMEOUT) {
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
            interrupted = true;
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, 5000);
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
#else
    std::vector<std::string> storage{path::to_utf8(tool)};
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char *> argv;
    for (auto &arg : storage) argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t process;
    if (posix_spawn(&process, tool.c_str(), nullptr, nullptr, argv.data(), environ) != 0)
        throw std::runtime_error("icons.tools_unavailable");
    const auto deadline = std::chrono::steady_clock::now() + 150s;
    bool interrupted = false;
    int status = 0;
    while (waitpid(process, &status, WNOHANG) == 0) {
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
            interrupted = true; kill(process, SIGKILL); waitpid(process, &status, 0); break;
        }
        std::this_thread::sleep_for(100ms);
    }
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
    cancelled(stop);
    if (interrupted || code != 0) throw std::runtime_error(std::string(error_key));
}
std::string sha512(const std::filesystem::path &file, std::stop_token stop) {
    if (std::filesystem::file_size(file) > 100 * 1024 * 1024)
        throw std::runtime_error("icons.integrity_failed");
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("icons.integrity_failed");
    std::array<unsigned char, 64> digest{};
#if defined(_WIN32)
    struct Hash {
        BCRYPT_ALG_HANDLE algorithm{};
        BCRYPT_HASH_HANDLE value{};
        ~Hash() { if (value) BCryptDestroyHash(value); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
    } hash;
    if (BCryptOpenAlgorithmProvider(&hash.algorithm, BCRYPT_SHA512_ALGORITHM, nullptr, 0) < 0
        || BCryptCreateHash(hash.algorithm, &hash.value, nullptr, 0, nullptr, 0, 0) < 0)
        throw std::runtime_error("icons.integrity_failed");
#else
    CC_SHA512_CTX hash; CC_SHA512_Init(&hash);
#endif
    std::array<unsigned char, 65536> bytes{};
    while (input) {
        cancelled(stop);
        input.read(reinterpret_cast<char *>(bytes.data()), bytes.size());
        const auto count = static_cast<unsigned long>(input.gcount());
#if defined(_WIN32)
        if (BCryptHashData(hash.value, bytes.data(), count, 0) < 0)
            throw std::runtime_error("icons.integrity_failed");
#else
        CC_SHA512_Update(&hash, bytes.data(), static_cast<CC_LONG>(count));
#endif
    }
    if (!input.eof()) throw std::runtime_error("icons.integrity_failed");
#if defined(_WIN32)
    if (BCryptFinishHash(hash.value, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
        throw std::runtime_error("icons.integrity_failed");
#else
    CC_SHA512_Final(digest.data(), &hash);
#endif
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto b : digest) { result += hex[b >> 4]; result += hex[b & 15]; }
    return result;
}
struct Staging {
    std::filesystem::path directory;
    explicit Staging(const std::filesystem::path &destination) {
        std::filesystem::create_directories(destination.parent_path());
        directory = destination.parent_path() / ("." + destination.filename().string() + "-install-"
            + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!std::filesystem::create_directory(directory))
            throw std::runtime_error("icons.install_busy");
    }
    ~Staging() {
        std::error_code error;
        // Retain a backup if a filesystem error prevented rollback or cleanup.
        if (std::filesystem::exists(directory / "previous", error) || error) return;
        std::filesystem::remove_all(directory, error);
    }
};
void install(IconCollection collection, const std::filesystem::path &archive,
    const std::filesystem::path &metadata, const std::filesystem::path &destination,
    const std::filesystem::path &staging, std::stop_token stop,
    const std::function<void(std::string_view)> &progress) {
    cancelled(stop);
    report(progress, "icons.verifying");
    if (sha512(archive, stop) != icon_library_spec(collection).sha512)
        throw std::runtime_error("icons.integrity_failed");
    report(progress, "icons.extracting");
    const auto extracted = staging / "upstream";
    std::filesystem::create_directory(extracted);
    std::vector<std::string> args{"-xf", path::to_utf8(archive), "-C", path::to_utf8(extracted)};
    if (collection == IconCollection::Material) args.push_back("package/icons");
    else { args.push_back("package/color/svg"); args.push_back("package/black/svg"); }
    // Only pinned, hash-verified upstream artwork directories are extracted.
    run_tool("tar", args, stop, "icons.extract_failed");
    report(progress, "icons.installing");
    const auto ready = staging / "ready";
    std::filesystem::create_directories(ready / "icons");
    std::filesystem::copy_file(metadata / "catalog.json", ready / "catalog.json");
    for (const auto name : {"NOTICE.txt", "AUTHORS.json"})
        if (std::filesystem::exists(metadata / name)) std::filesystem::copy_file(metadata / name, ready / name);
    BundledIconCatalog catalog(collection);
    catalog.load(metadata, {}, false);
    for (const auto &entry : catalog.entries()) {
        cancelled(stop);
        std::filesystem::path source;
        if (collection == IconCollection::Material) source = extracted / "package/icons" / (entry.id + ".svg");
        else source = extracted / "package" / entry.variant / "svg" / (entry.id.substr(entry.id.find('-') + 1) + ".svg");
        if (!std::filesystem::is_regular_file(source) || std::filesystem::is_symlink(source))
            throw std::runtime_error("icons.extract_failed");
        std::filesystem::copy_file(source, ready / "icons" / (entry.id + ".svg"));
    }
    catalog.load(ready);
    cancelled(stop);
    // A complete previous installation stays intact on every failure.
    const auto previous = staging / "previous";
    const bool replacing = std::filesystem::exists(destination);
    if (replacing) std::filesystem::rename(destination, previous);
    try { std::filesystem::rename(ready, destination); }
    catch (...) {
        if (replacing) std::filesystem::rename(previous, destination);
        throw;
    }
    if (replacing) { std::error_code error; std::filesystem::remove_all(previous, error); }
}
}
const IconLibrarySpec &icon_library_spec(IconCollection collection) {
    static const IconLibrarySpec material{"material-icon-theme", "5.39.0",
        "https://registry.npmjs.org/material-icon-theme/-/material-icon-theme-5.39.0.tgz",
        "e9d5105c980d0659256882c83a50995e14814ec0662e4b75d573284d8ed4c9be198a47a51a0647398e0074e58103e497cf9d5c5567ce5674c7ad3c0633dd5e63"};
    static const IconLibrarySpec openmoji{"openmoji", "17.0.0",
        "https://registry.npmjs.org/openmoji/-/openmoji-17.0.0.tgz",
        "1019d8acd19d71dc3e3925e610d78d135c81351bbab4eada4e6a0ec946c99139af4fff97113a7c4592d2245cc3de5acf73937d0b3b323e7453934569e14688f7"};
    return collection == IconCollection::Material ? material : openmoji;
}
void run_system_curl(const std::vector<std::string> &arguments, std::stop_token stop) {
    run_tool("curl", arguments, stop, "update.download_failed");
}
void install_icon_library_archive(IconCollection collection, const std::filesystem::path &archive,
    const std::filesystem::path &metadata, const std::filesystem::path &destination,
    std::stop_token stop, const std::function<void(std::string_view)> &progress) {
    Staging staging(destination);
    install(collection, archive, metadata, destination, staging.directory, stop, progress);
}
void install_icon_library(IconCollection collection, const std::filesystem::path &metadata,
    const std::filesystem::path &destination, std::stop_token stop,
    const std::function<void(std::string_view)> &progress) {
    Staging staging(destination);
    const auto archive = staging.directory / "artwork.tgz";
    report(progress, "icons.downloading");
    run_tool("curl", {"--disable", "--fail", "--silent", "--show-error", "--location",
        "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "15",
        "--max-time", "120", "--max-filesize", "104857600", "--output", path::to_utf8(archive),
        icon_library_spec(collection).url}, stop, "icons.download_failed");
    install(collection, archive, metadata, destination, staging.directory, stop, progress);
}
}
