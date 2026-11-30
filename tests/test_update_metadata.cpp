#include "core/update_metadata.h"
#include "core/update_apply.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <fstream>
#include <chrono>
#include <vector>
#if defined(__APPLE__)
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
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

void set_environment(const char *name, const std::optional<std::string> &value)
{
#if defined(_WIN32)
    _putenv_s(name, value ? value->c_str() : "");
#else
    if (value) setenv(name, value->c_str(), 1);
    else unsetenv(name);
#endif
}

#if defined(__APPLE__)
bool run_process(const std::filesystem::path &program,
                 const std::vector<std::string> &arguments)
{
    std::vector<std::string> storage{program.string()};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char *> argv;
    for (auto &value : storage) argv.push_back(value.data());
    argv.push_back(nullptr);
    pid_t child{};
    if (posix_spawn(&child, program.c_str(), nullptr, nullptr, argv.data(), environ) != 0)
        return false;
    int status = 0;
    pid_t waited = 0;
    do { waited = waitpid(child, &status, 0); }
    while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif
}

int main(int argc, char **argv)
{
    using namespace pbfiler::update;
    require(compare_versions("v0.1.9", "0.1.10") == -1, "numeric ordering");
    require(compare_versions("1.2", "v1.2.0.0") == 0, "missing components");
    require(compare_versions("V1.02.0003", "1.2.2") == 1, "leading zeros");
    require(compare_versions("99999999999999999999", "10") == 1, "large components");
    require(!compare_versions("1.2-beta", "1.2"), "prerelease rejected");
    require(!compare_versions("1..2", "1.2"), "empty component rejected");
    const std::string hash(64, 'A');
    const auto payload = "{\"app\":\"pbFiler\",\"platform\":\"windows-x64\","
        "\"version\":\"v1.2.3\",\"filename\":\"pbFiler-1.2.3-win-x64.zip\","
        "\"size\":123,\"sha256\":\"" + hash + "\"}";
    const auto valid = parse_metadata(payload, "pbFiler", "windows-x64", "win-x64.zip");
    require(valid && valid->size == 123 && valid->sha256 == std::string(64, 'a'), "valid metadata");
    require(!parse_metadata(payload, "other", "windows-x64", "win-x64.zip"), "wrong app");
    require(!parse_metadata(payload, "pbFiler", "macos-arm64", "win-x64.zip"), "wrong platform");
    require(!parse_metadata(payload, "pbFiler", "windows-x64", "setup.exe"), "wrong suffix");
    require(!parse_metadata("{\"app\":9}", "pbFiler", "windows-x64", "win-x64.zip"), "wrong field type");
    require(!parse_metadata("not json", "pbFiler", "windows-x64", "win-x64.zip"), "invalid JSON");
    require(!parse_metadata("{\"app\":\"pbFiler\",\"platform\":\"windows-x64\",\"version\":\"1\",\"filename\":\"pbFiler-win-x64.zip\",\"size\":1,\"sha256\":null}", "pbFiler", "windows-x64", "win-x64.zip"), "missing digest");
    require(!parse_metadata("{\"app\":\"pbFiler\",\"platform\":\"windows-x64\",\"version\":\"1\",\"filename\":\"pbFiler-win-x64.zip\",\"size\":0,\"sha256\":\"" + hash + "\"}", "pbFiler", "windows-x64", "win-x64.zip"), "zero size");
    require(!parse_metadata("{\"app\":\"pbFiler\",\"platform\":\"windows-x64\",\"version\":\"1\",\"filename\":\"../win-x64.zip\",\"size\":1,\"sha256\":\"" + hash + "\"}", "pbFiler", "windows-x64", "win-x64.zip"), "unsafe filename");
    require(!parse_metadata("{\"app\":\"pbFiler\",\"platform\":\"windows-x64\",\"version\":\"1\",\"filename\":\"../win-x64.zip\",\"size\":1,\"sha256\":null}", "pbFiler", "windows-x64", "win-x64.zip"), "unsafe filename and missing digest");
    const auto file = std::filesystem::temp_directory_path() /
        ("pbfiler-update-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    { std::ofstream out(file, std::ios::binary); out << "abc"; }
    Metadata fixture{"1", "test.zip", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"};
    require(verify_download(file, fixture), "valid download digest");
    fixture.size = 4;
    require(!verify_download(file, fixture), "wrong size");
    fixture.size = 3;
    fixture.sha256[0] = '0';
    require(!verify_download(file, fixture), "wrong digest");
    std::filesystem::remove(file);
    require(verify_executable_signature(file) != SignatureStatus::Valid, "missing file signature rejected");
    require(!verify_macos_package(file), "missing package rejected");
    const auto install = file.string() + "-install";
    const auto other = file.string() + "-other";
    require(std::filesystem::create_directory(install), "create installation fixture");
    require(std::filesystem::create_directory(other), "create portable fixture");
    { std::ofstream out(std::filesystem::path(install) / "pbFiler.exe"); out << "fixture"; }
    { std::ofstream out(std::filesystem::path(install) / "Uninstall.exe"); out << "fixture"; }
    { std::ofstream out(std::filesystem::path(other) / "pbFiler.exe"); out << "fixture"; }
    require(classify_windows_distribution(std::filesystem::path(install) / "pbFiler.exe", install) == Distribution::Installer, "registered installer");
    require(classify_windows_distribution(std::filesystem::path(other) / "pbFiler.exe", install) == Distribution::Portable, "other copy remains portable");
    require(classify_windows_distribution(std::filesystem::path(other) / "pbFiler.exe", std::nullopt) == Distribution::Portable, "unregistered portable");
    { std::ofstream marker(std::filesystem::path(install) / ".pbfiler-portable"); }
    require(classify_windows_distribution(std::filesystem::path(install) / "pbFiler.exe", install) == Distribution::Portable, "ZIP unpacked over a registered installation");
    std::filesystem::remove_all(install);
    std::filesystem::remove_all(other);
#if defined(__APPLE__)
    const auto malicious_root = std::filesystem::temp_directory_path() /
        ("pbfiler-update-link-test-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto malicious_source = malicious_root / "payload";
    const auto malicious_work = malicious_root / "work";
    const auto malicious_archive = malicious_root / "malicious.zip";
    require(std::filesystem::create_directories(malicious_source), "create malicious fixture");
    std::error_code symlink_error;
    std::filesystem::create_directory_symlink("/tmp", malicious_source / "escape", symlink_error);
    require(!symlink_error, "create archive symlink");
    require(run_process("/usr/bin/ditto", {"-c", "-k", "--keepParent",
        malicious_source.string(), malicious_archive.string()}), "create malicious archive");
    require(std::filesystem::create_directory(malicious_work), "create malicious work");
    Metadata malicious{"1.0.0", "malicious-mac-arm64.zip", 1, std::string(64, '0')};
    PreparedUpdate rejected;
    std::string rejection;
    require(!prepare_downloaded_update(Distribution::Portable, malicious,
        malicious_archive, malicious_work, {}, rejected, rejection)
        && rejection == "update.archive_invalid", "archive symlink rejected before extraction");
    std::filesystem::remove_all(malicious_root);
#endif
    if (argc == 2 && std::string_view(argv[1]) == "--online") {
#if defined(__APPLE__)
        constexpr std::string_view online_platform = "macos-arm64";
        constexpr std::string_view portable_suffix = "mac-arm64.zip";
        constexpr std::string_view installer_suffix = "mac-arm64.pkg";
#else
        constexpr std::string_view online_platform = "windows-x64";
        constexpr std::string_view portable_suffix = "win-x64.zip";
        constexpr std::string_view installer_suffix = "win-x64-setup.exe";
#endif
        const auto dir = std::filesystem::temp_directory_path() /
            ("pbfiler-update-online-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(std::filesystem::create_directory(dir), "create staging directory");
        const auto info = fetch_metadata(online_platform, portable_suffix, dir, {});
        require(info.has_value(), "relay metadata fetch");
        require(download_verified(online_platform, portable_suffix, *info,
            dir / "download.zip", {}), "relay download");
        auto invalid = *info;
        invalid.sha256[0] = invalid.sha256[0] == '0' ? '1' : '0';
        require(!verify_download(dir / "download.zip", invalid), "download rejects changed digest");
        std::string download_error;
        require(!download_verified(online_platform, portable_suffix, invalid,
            dir / "bad-hash.zip", {}, &download_error)
            && download_error == "update.integrity_failed"
            && !std::filesystem::exists(dir / "bad-hash.zip"), "hash mismatch rejected and removed");
        invalid = *info;
        invalid.version = "999.999.999";
        require(!download_verified(online_platform, portable_suffix, invalid,
            dir / "missing.zip", {}, &download_error)
            && download_error == "update.download_failed", "download failure reported");
        std::stop_source cancelled;
        cancelled.request_stop();
        require(!download_verified(online_platform, portable_suffix, *info,
            dir / "cancelled.zip", cancelled.get_token(), &download_error)
            && download_error == "update.cancelled", "cancelled download reported");

        const auto old_https = std::getenv("HTTPS_PROXY")
            ? std::optional<std::string>(std::getenv("HTTPS_PROXY")) : std::nullopt;
        const auto old_all = std::getenv("ALL_PROXY")
            ? std::optional<std::string>(std::getenv("ALL_PROXY")) : std::nullopt;
        const auto old_no = std::getenv("NO_PROXY")
            ? std::optional<std::string>(std::getenv("NO_PROXY")) : std::nullopt;
        set_environment("HTTPS_PROXY", "http://127.0.0.1:1");
        set_environment("ALL_PROXY", "http://127.0.0.1:1");
        set_environment("NO_PROXY", std::string{});
        std::filesystem::create_directory(dir / "offline");
        const auto offline = fetch_metadata(online_platform, portable_suffix, dir / "offline", {});
        set_environment("HTTPS_PROXY", old_https);
        set_environment("ALL_PROXY", old_all);
        set_environment("NO_PROXY", old_no);
        require(!offline, "communication failure remains non-fatal");
        PreparedUpdate prepared;
        std::string prepare_error;
#if defined(_WIN32)
        require(prepare_downloaded_update(Distribution::Portable, *info,
            dir / "download.zip", dir, {}, prepared, prepare_error),
            "released portable archive verification");
#elif defined(__APPLE__)
        require(!prepare_downloaded_update(Distribution::Portable, *info,
            dir / "download.zip", dir, {}, prepared, prepare_error)
            && prepare_error == "update.distribution_unknown",
            "released portable archive verification");
#endif
        const auto installer_dir = dir / "installer";
        std::filesystem::create_directory(installer_dir);
        const auto installer = fetch_metadata(online_platform, installer_suffix,
            installer_dir, {});
        require(installer.has_value(), "installer metadata fetch");
        const auto installer_file = installer_dir / installer->filename;
        require(download_verified(online_platform, installer_suffix, *installer,
            installer_file, {}), "installer download");
        require(prepare_downloaded_update(Distribution::Installer, *installer,
            installer_file, installer_dir, {}, prepared, prepare_error),
            "released installer verification");
        std::filesystem::remove_all(dir);
    }
}
