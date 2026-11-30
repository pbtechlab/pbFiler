#include "platform/win/default_filer.h"
#include "platform/win/native_arguments.h"
#include <shellapi.h>
#include <objbase.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace df = pbfiler::platform::default_filer;
namespace {
void check(bool value, const char *message)
{
    if (!value) throw std::runtime_error(message);
}

int writes = 0;
LONG fail_fourth_write(HKEY root, const std::wstring &path, const wchar_t *name, const df::Value &value)
{
    if (++writes == 4) return ERROR_ACCESS_DENIED;
    return df::write(root, path, name, value);
}

struct Fixture {
    std::wstring path = L"Software\\pbDev\\pbFiler\\DefaultFilerTest-" + std::to_wstring(GetCurrentProcessId());
    HKEY user = nullptr;
    HKEY classes = nullptr;
    const std::wstring exe = L"C:\\Apps with spaces\\日本語\\pbFiler.exe";
    Fixture()
    {
        check(RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_ALL_ACCESS, nullptr, &user, nullptr) == ERROR_SUCCESS, "private test root");
        check(RegCreateKeyExW(user, L"Software\\Classes", 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_ALL_ACCESS, nullptr, &classes, nullptr) == ERROR_SUCCESS, "private classes root");
    }
    ~Fixture()
    {
        if (classes) RegCloseKey(classes);
        if (user) RegCloseKey(user);
        RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
    }
    void put(const std::wstring &path, const wchar_t *name, const df::Value &value)
    {
        check(df::write(user, path, name, value) == ERROR_SUCCESS, "fixture write");
    }
    df::Value get(const std::wstring &path, const wchar_t *name = L"")
    {
        df::Value value;
        check(df::read(user, path, name, value) == ERROR_SUCCESS, "fixture read");
        return value;
    }
    void set(bool enabled)
    {
        check(df::set_registered(user, exe, enabled) == ERROR_SUCCESS, "registration operation");
    }
};

void fresh_and_restore()
{
    Fixture f;
    // Machine-merged defaults and virtual Folder delegates must remain independent.
    f.put(L"Software\\Classes\\Folder\\shell\\open\\command", L"DelegateExecute", df::string_value(L"{explorer}"));
    check(!df::is_registered(f.classes, f.exe), "initially disabled");
    f.set(true);
    check(df::is_registered(f.classes, f.exe), "enabled and verified");
    f.set(true);
    f.set(false);
    check(!df::is_registered(f.classes, f.exe), "disabled");
    for (const auto &e : df::entries(f.exe)) check(!f.get(L"Software\\Classes\\" + e.path, e.name.c_str()).present, "remove owned values");
    check(f.get(L"Software\\Classes\\Folder\\shell\\open\\command", L"DelegateExecute") == df::string_value(L"{explorer}"), "keep virtual Folder");
    f.set(false);
}

void prior_values_and_migration()
{
    Fixture f;
    const auto previous = df::Value{true, REG_EXPAND_SZ, df::string_value(L"%SystemRoot%\\previous.exe \"%1\"").bytes};
    f.put(L"Software\\Classes\\Directory\\shell", L"", df::string_value(L"previous"));
    f.put(L"Software\\Classes\\Directory\\shell\\open\\command", L"", previous);
    f.put(L"Software\\Classes\\Directory\\shell\\open\\command", L"DelegateExecute", df::string_value(L"{previous}"));
    f.put(L"Software\\Classes\\Directory\\shell\\open\\command", L"Unrelated", df::dword_value(42));
    f.set(true);
    f.set(true);
    f.set(false);
    check(f.get(L"Software\\Classes\\Directory\\shell") == df::string_value(L"previous"), "restore default verb");
    check(f.get(L"Software\\Classes\\Directory\\shell\\open\\command") == previous, "restore bytes and REG_EXPAND_SZ");
    check(f.get(L"Software\\Classes\\Directory\\shell\\open\\command", L"DelegateExecute") == df::string_value(L"{previous}"), "restore delegate");
    check(f.get(L"Software\\Classes\\Directory\\shell\\open\\command", L"Unrelated") == df::dword_value(42), "keep unrelated values");
    // Legacy ON stored only the open command and falsely reported default status.
    for (const auto *kind : {L"Directory", L"Drive"}) {
        const auto legacy = std::wstring(df::legacy_root) + L"\\" + kind;
        f.put(legacy, L"had_value", df::dword_value(kind == std::wstring(L"Directory") ? 1 : 0));
        if (kind == std::wstring(L"Directory")) f.put(legacy, L"command", previous);
        f.put(L"Software\\Classes\\" + std::wstring(kind) + L"\\shell\\open\\command", L"", df::string_value(L"\"" + f.exe + L"\" \"%1\""));
    }
    check(!df::is_registered(f.classes, f.exe), "legacy ON is not a full association");
    f.set(true);
    f.set(false);
    check(f.get(L"Software\\Classes\\Directory\\shell\\open\\command") == previous, "migrate original legacy command");
    check(!f.get(L"Software\\Classes\\Drive\\shell\\open\\command").present, "migrate absent legacy command");
}

void failures_and_ownership()
{
    Fixture f;
    writes = 0;
    check(df::set_registered(f.user, f.exe, true, fail_fourth_write) == ERROR_ACCESS_DENIED, "enable failure returned");
    for (const auto &e : df::entries(f.exe)) check(!f.get(L"Software\\Classes\\" + e.path, e.name.c_str()).present, "enable rolled back");
    f.set(true);
    writes = 0;
    check(df::set_registered(f.user, f.exe, false, fail_fourth_write) == ERROR_ACCESS_DENIED, "disable failure returned");
    check(df::is_registered(f.classes, f.exe), "disable rolled back");
    check(f.get(std::wstring(df::backup_root) + L"\\Directory\\default", L"present").present, "keep backups after failure");
    f.put(L"Software\\Classes\\Directory\\shell", L"", df::string_value(L"another-app"));
    check(!df::is_registered(f.classes, f.exe), "default changed by another app");
    f.set(false);
    check(f.get(L"Software\\Classes\\Directory\\shell") == df::string_value(L"another-app"), "preserve newer owner");
    f.set(true);
    f.put(L"Software\\Classes\\Drive\\shell\\open\\command", L"", df::string_value(L"\"" + f.exe + L".other\" \"%1\""));
    check(!df::is_registered(f.classes, f.exe), "reject executable substring match");
    f.put(std::wstring(df::backup_root) + L"\\Directory\\default", L"present", df::string_value(L"corrupt"));
    check(df::set_registered(f.user, f.exe, false) == ERROR_INVALID_DATA, "reject corrupt backup without writes");
    check(f.get(L"Software\\Classes\\Directory\\shell") == df::string_value(L"pbFiler"), "corrupt backup leaves registration intact");
}

void legacy_direct_disable()
{
    Fixture f;
    for (const auto *kind : {L"Directory", L"Drive"}) {
        f.put(std::wstring(df::legacy_root) + L"\\" + kind, L"had_value", df::dword_value(0));
        f.put(L"Software\\Classes\\" + std::wstring(kind) + L"\\shell\\open\\command", L"",
            df::string_value(L"\"" + f.exe + L"\" \"%1\""));
    }
    f.set(false);
    check(!f.get(L"Software\\Classes\\Directory\\shell\\open\\command").present, "disable unmigrated Directory registration");
    check(!f.get(L"Software\\Classes\\Drive\\shell\\open\\command").present, "disable unmigrated Drive registration");
}

void desktop_folder_restore()
{
    Fixture f;
    const auto shell = std::wstring(L"Software\\Classes\\CLSID\\")
        + df::desktop_folders[1].clsid + L"\\shell";
    f.put(shell, L"", df::string_value(L"previous"));
    f.put(shell + L"\\open\\command", L"", df::string_value(L"previous.exe"));
    f.put(shell + L"\\open\\command", L"DelegateExecute", df::string_value(L"{previous-handler}"));
    f.put(shell + L"\\empty\\command", L"DelegateExecute", df::string_value(L"{empty-bin-handler}"));
    // Simulate upgrading a valid filesystem-only registration.
    for (const auto &entry : df::entries(f.exe))
        if (!entry.path.starts_with(L"CLSID\\"))
            f.put(L"Software\\Classes\\" + entry.path, entry.name.c_str(), entry.desired);
    check(df::filesystem_registered(f.classes, f.exe) && !df::is_registered(f.classes, f.exe),
          "filesystem-only registration must be eligible for upgrade");
    f.set(true);
    check(df::is_registered(f.classes, f.exe), "desktop upgrade did not register all roots");
    f.set(false);
    check(f.get(shell) == df::string_value(L"previous"), "desktop default verb was not restored");
    check(f.get(shell + L"\\open\\command") == df::string_value(L"previous.exe"), "desktop open command was not restored");
    check(f.get(shell + L"\\open\\command", L"DelegateExecute") == df::string_value(L"{previous-handler}"), "desktop delegate was not restored");
    check(f.get(shell + L"\\empty\\command", L"DelegateExecute") == df::string_value(L"{empty-bin-handler}"), "empty-bin action was changed");
}

void launch_roundtrip()
{
    Fixture f;
    const auto directory = std::filesystem::temp_directory_path()
        / (L"pbFiler launch 日本語 " + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path directory;
        ~Cleanup() { SetEnvironmentVariableW(L"PBFILER_TEST_ARGUMENT_RESULT", nullptr); std::error_code ec; std::filesystem::remove_all(directory, ec); }
    } cleanup{directory};
    wchar_t module[32768]{};
    check(GetModuleFileNameW(nullptr, module, 32768) != 0, "test executable path");
    const auto recorder = directory / L"pbFiler.exe";
    std::filesystem::copy_file(module, recorder, std::filesystem::copy_options::overwrite_existing);
    check(df::set_registered(f.user, recorder.wstring(), true) == ERROR_SUCCESS, "register test recorder");
    const auto result = directory / L"arguments.bin";
    check(SetEnvironmentVariableW(L"PBFILER_TEST_ARGUMENT_RESULT", result.c_str()) != 0, "recorder result environment");
    for (const auto *kind : {L"Directory", L"Drive"}) {
        HKEY type = nullptr;
        check(RegOpenKeyExW(f.classes, kind, 0, KEY_READ, &type) == ERROR_SUCCESS, "private shell class");
        const auto target = kind == std::wstring(L"Drive") ? directory.root_path().wstring() : directory.wstring();
        for (const auto &candidate : kind == std::wstring(L"Drive")
                ? std::vector<std::wstring>{target} : std::vector<std::wstring>{target, target + L"\\"}) {
            for (const auto *verb : {static_cast<const wchar_t *>(nullptr), L"open"}) {
                std::filesystem::remove(result);
                SHELLEXECUTEINFOW info{sizeof(info)};
                // CLASSKEY limits resolution to our private class; the recorder has no UI.
                info.fMask = SEE_MASK_CLASSKEY | SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC
                    | SEE_MASK_NO_CONSOLE | SEE_MASK_FLAG_NO_UI;
                info.hkeyClass = type;
                info.lpVerb = verb;
                info.lpFile = candidate.c_str();
                info.nShow = SW_HIDE;
                const bool launched = ShellExecuteExW(&info) != 0;
                if (!launched) { RegCloseKey(type); check(false, "ShellExecute private class launch"); }
                check(info.hProcess != nullptr, "recorder process handle");
                const DWORD waited = WaitForSingleObject(info.hProcess, 5000);
                if (waited != WAIT_OBJECT_0) TerminateProcess(info.hProcess, 1);
                CloseHandle(info.hProcess);
                check(waited == WAIT_OBJECT_0, "recorder completed");
                std::ifstream input(result, std::ios::binary);
                int count = 0;
                input.read(reinterpret_cast<char *>(&count), sizeof(count));
                std::wstring received(target.size() + 4, L'\0');
                input.read(reinterpret_cast<char *>(received.data()), received.size() * sizeof(wchar_t));
                received.resize(static_cast<size_t>(input.gcount()) / sizeof(wchar_t));
                std::error_code path_error;
                if (count != 2 || !std::filesystem::equivalent(received, target, path_error) || path_error) {
                    std::wcerr << L"Expected " << target << L", got " << received << L", argc=" << count << L'\n';
                    RegCloseKey(type);
                    check(false, "folder/drive argument roundtrip");
                }
            }
        }
        RegCloseKey(type);
    }
    for (const auto &folder : df::desktop_folders) {
        HKEY type = nullptr;
        const auto key = std::wstring(L"CLSID\\") + folder.clsid;
        check(RegOpenKeyExW(f.classes, key.c_str(), 0, KEY_READ, &type) == ERROR_SUCCESS,
              "private desktop class");
        for (const auto *verb : {static_cast<const wchar_t *>(nullptr), L"open"}) {
            std::filesystem::remove(result);
            SHELLEXECUTEINFOW info{sizeof(info)};
            info.fMask = SEE_MASK_CLASSKEY | SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC
                | SEE_MASK_NO_CONSOLE | SEE_MASK_FLAG_NO_UI;
            info.hkeyClass = type;
            info.lpVerb = verb;
            const auto target = std::wstring(L"::") + folder.clsid;
            info.lpFile = target.c_str();
            info.nShow = SW_HIDE;
            check(ShellExecuteExW(&info) && info.hProcess, "desktop Shell verb did not launch");
            const auto waited = WaitForSingleObject(info.hProcess, 5000);
            CloseHandle(info.hProcess);
            check(waited == WAIT_OBJECT_0, "desktop recorder did not exit");
            std::ifstream input(result, std::ios::binary);
            int count = 0;
            input.read(reinterpret_cast<char *>(&count), sizeof(count));
            std::wstring received(256, L'\0');
            input.read(reinterpret_cast<char *>(received.data()), received.size() * sizeof(wchar_t));
            received.resize(static_cast<std::size_t>(input.gcount()) / sizeof(wchar_t));
            check(count == 2 && received == folder.target, "desktop Shell alias argument was corrupted");
        }
        RegCloseKey(type);
    }
}
} // namespace

int wmain(int argc, wchar_t **argv)
{
    wchar_t result_path[32768]{};
    if (argc > 1 && GetEnvironmentVariableW(L"PBFILER_TEST_ARGUMENT_RESULT", result_path, 32768)) {
        std::ofstream result(std::filesystem::path(result_path), std::ios::binary);
        result.write(reinterpret_cast<const char *>(&argc), sizeof(argc));
        result.write(reinterpret_cast<const char *>(argv[1]), std::wcslen(argv[1]) * sizeof(wchar_t));
        return result ? 0 : 1;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try {
        fresh_and_restore();
        prior_values_and_migration();
        failures_and_ownership();
        legacy_direct_disable();
        desktop_folder_restore();
        check(pbfiler::platform::utf8_argument(L"C:\\日本語 with spaces\\資料")
            == "C:\\日本語 with spaces\\資料", "UTF-8 launch argument conversion");
        check(pbfiler::platform::utf8_argument(L"C:\\") == "C:\\", "drive argument conversion");
        check(pbfiler::platform::utf8_argument(L"").empty(), "empty argument conversion");
        {
            Fixture fixture;
            check(df::set_registered(fixture.user, fixture.exe, true) == ERROR_SUCCESS,
                  "install registration for uninstall test");
            check(df::remove_owned_registration(fixture.user, fixture.classes,
                      L"C:\\Another copy\\pbFiler.exe") == ERROR_SUCCESS,
                  "unrelated copy cleanup failed");
            check(df::is_registered(fixture.classes, fixture.exe),
                  "uninstall removed another copy's associations");
            check(df::remove_owned_registration(fixture.user, fixture.classes, fixture.exe) == ERROR_SUCCESS,
                  "uninstall did not restore owned associations");
            check(!df::is_registered(fixture.classes, fixture.exe), "uninstall left owned associations");
        }
        launch_roundtrip();
        CoUninitialize();
        std::cout << "Default filer registration, migration, restoration and rollback passed\n";
        return 0;
    } catch (const std::exception &error) {
        CoUninitialize();
        std::cerr << error.what() << '\n';
        return 1;
    }
}
