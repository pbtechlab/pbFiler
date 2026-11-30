#include "platform/python_runtime.h"

#include <Windows.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pbfiler::platform {
namespace {

using script::PythonCandidate;
using script::PythonCandidateKind;
using script::PythonProbeResult;
using script::PythonRuntime;

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    Handle(Handle &&other) noexcept
        : value_(std::exchange(other.value_, nullptr)) {}
    Handle &operator=(Handle &&other) noexcept
    {
        if (this != &other) {
            reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    HANDLE get() const noexcept { return value_; }
    HANDLE release() noexcept { return std::exchange(value_, nullptr); }
    explicit operator bool() const noexcept
    {
        return value_ && value_ != INVALID_HANDLE_VALUE;
    }
    void reset(HANDLE value = nullptr) noexcept
    {
        if (*this) CloseHandle(value_);
        value_ = value;
    }

private:
    HANDLE value_ = nullptr;
};

class RegistryKey {
public:
    RegistryKey() = default;
    ~RegistryKey() { if (value_) RegCloseKey(value_); }
    RegistryKey(const RegistryKey &) = delete;
    RegistryKey &operator=(const RegistryKey &) = delete;
    HKEY *put() noexcept { return &value_; }
    HKEY get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ != nullptr; }

private:
    HKEY value_ = nullptr;
};

std::wstring widen(std::string_view text)
{
    if (text.empty()) return {};
    const auto required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (required <= 0) throw std::runtime_error("Invalid UTF-8 path");
    std::wstring result(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), result.data(), required) != required) {
        throw std::runtime_error("UTF-8 path conversion failed");
    }
    return result;
}

std::string narrow(std::wstring_view text)
{
    if (text.empty()) return {};
    const auto required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) throw std::runtime_error("Invalid UTF-16 path");
    std::string result(static_cast<std::size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), result.data(), required, nullptr,
            nullptr) != required) {
        throw std::runtime_error("UTF-16 path conversion failed");
    }
    return result;
}

std::string windows_error(DWORD code)
{
    LPWSTR message = nullptr;
    const auto size = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPWSTR>(&message), 0, nullptr);
    std::string result = "Windows error " + std::to_string(code);
    if (size && message) {
        auto text = narrow(std::wstring_view(message, size));
        while (!text.empty()
               && (text.back() == '\r' || text.back() == '\n'
                   || text.back() == ' ')) {
            text.pop_back();
        }
        if (!text.empty()) result += ": " + text;
    }
    if (message) LocalFree(message);
    return result;
}

std::wstring quote_argument(std::wstring_view argument)
{
    if (argument.empty()) return L"\"\"";
    if (argument.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
        return std::wstring(argument);
    }
    std::wstring result = L"\"";
    std::size_t backslashes = 0;
    for (const auto character : argument) {
        if (character == L'\\') {
            ++backslashes;
        } else if (character == L'\"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'\"');
            backslashes = 0;
        } else {
            result.append(backslashes, L'\\');
            backslashes = 0;
            result.push_back(character);
        }
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'\"');
    return result;
}

std::wstring command_line(const PythonCandidate &candidate,
                          std::string_view program)
{
    std::wstring result = quote_argument(widen(candidate.command));
    for (const auto &argument : candidate.arguments) {
        result += L' ';
        result += quote_argument(widen(argument));
    }
    result += L" -c ";
    result += quote_argument(widen(program));
    return result;
}

std::string run_probe_process(const PythonCandidate &candidate,
                              const script::ExecutionControl &control,
                              std::string &error)
{
    static constexpr std::string_view program = R"PYTHON(import os, sys
v = sys.version_info
name = "python%d%d.dll" % (v.major, v.minor)
choices = [os.path.join(sys.base_prefix, name),
           os.path.join(os.path.dirname(sys.executable), name)]
library = next((os.path.abspath(p) for p in choices if os.path.isfile(p)),
               os.path.abspath(choices[0]))
payload = "PBFILER_EXEC=" + os.path.abspath(sys.executable) + "\n"
payload += "PBFILER_VERSION=%d.%d.%d\n" % (v.major, v.minor, v.micro)
payload += "PBFILER_LIBRARY=" + library + "\n"
sys.stdout.buffer.write(payload.encode("utf-8"))
)PYTHON";

    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read_value = nullptr;
    HANDLE write_value = nullptr;
    if (!CreatePipe(&read_value, &write_value, &security, 0)) {
        error = "Could not create Python probe pipe: "
            + windows_error(GetLastError());
        return {};
    }
    Handle read_pipe(read_value);
    Handle write_pipe(write_value);
    if (!SetHandleInformation(read_pipe.get(), HANDLE_FLAG_INHERIT, 0)) {
        error = "Could not configure Python probe pipe: "
            + windows_error(GetLastError());
        return {};
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_pipe.get();
    startup.hStdError = write_pipe.get();
    PROCESS_INFORMATION process{};
    auto line = command_line(candidate, program);
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        error = "Could not start '" + candidate.command + "': "
            + windows_error(GetLastError());
        return {};
    }
    Handle process_handle(process.hProcess);
    Handle thread_handle(process.hThread);
    write_pipe.reset();

    std::string output;
    bool finished = false;
    try {
        while (!finished) {
            control.throw_if_interrupted();
            DWORD available = 0;
            if (!PeekNamedPipe(read_pipe.get(), nullptr, 0, nullptr, &available,
                               nullptr)) {
                const auto code = GetLastError();
                if (code != ERROR_BROKEN_PIPE) {
                    error = "Could not read Python probe output: "
                        + windows_error(code);
                    TerminateProcess(process_handle.get(), 1);
                    WaitForSingleObject(process_handle.get(), 5000);
                }
                break;
            }
            while (available > 0) {
                char buffer[4096];
                DWORD read = 0;
                const auto amount = std::min<DWORD>(available, sizeof buffer);
                if (!ReadFile(read_pipe.get(), buffer, amount, &read, nullptr)) break;
                output.append(buffer, read);
                if (output.size() > 1024 * 1024) {
                    error = "Python probe output exceeded 1 MiB";
                    TerminateProcess(process_handle.get(), 1);
                    WaitForSingleObject(process_handle.get(), 5000);
                    return {};
                }
                available -= read;
            }
            finished = WaitForSingleObject(process_handle.get(), 20)
                == WAIT_OBJECT_0;
        }
    } catch (...) {
        TerminateProcess(process_handle.get(), 1);
        WaitForSingleObject(process_handle.get(), 5000);
        throw;
    }

    for (;;) {
        char buffer[4096];
        DWORD read = 0;
        if (!ReadFile(read_pipe.get(), buffer, sizeof buffer, &read, nullptr)
            || read == 0) break;
        output.append(buffer, read);
    }
    WaitForSingleObject(process_handle.get(), 5000);
    DWORD exit_code = 1;
    GetExitCodeProcess(process_handle.get(), &exit_code);
    if (exit_code != 0) {
        error = "Python probe exited with code " + std::to_string(exit_code);
        if (!output.empty()) error += ": " + output;
        return {};
    }
    return output;
}

std::optional<std::tuple<int, int, int>> parse_version(std::string_view value)
{
    int parts[3]{0, 0, 0};
    std::size_t begin = 0;
    for (int index = 0; index < 3; ++index) {
        auto end = value.find_first_not_of("0123456789", begin);
        if (end == begin) return std::nullopt;
        if (end == std::string_view::npos) end = value.size();
        const auto parsed = std::from_chars(value.data() + begin,
                                             value.data() + end, parts[index]);
        if (parsed.ec != std::errc{}) return std::nullopt;
        if (index < 2) {
            if (end == value.size() || value[end] != '.') {
                return std::nullopt;
            }
            begin = end + 1;
        }
    }
    return std::tuple(parts[0], parts[1], parts[2]);
}

bool supported_version(std::string_view value)
{
    const auto parsed = parse_version(value);
    return parsed && (std::get<0>(*parsed) > 3
        || (std::get<0>(*parsed) == 3 && std::get<1>(*parsed) >= 11));
}

std::string field(std::string_view output, std::string_view name)
{
    const auto marker = std::string(name) + "=";
    const auto start = output.find(marker);
    if (start == std::string_view::npos) return {};
    const auto value_start = start + marker.size();
    auto end = output.find('\n', value_start);
    if (end == std::string_view::npos) end = output.size();
    while (end > value_start && output[end - 1] == '\r') --end;
    return std::string(output.substr(value_start, end - value_start));
}

std::string absolute_utf8(std::string_view path)
{
    return narrow(std::filesystem::absolute(
        std::filesystem::path(widen(path))).lexically_normal().wstring());
}

bool has_library_extension(std::string_view command)
{
    auto extension = std::filesystem::path(widen(command)).extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t value) { return static_cast<wchar_t>(towlower(value)); });
    return extension == L".dll";
}

PythonProbeResult probe_library(const PythonCandidate &candidate)
{
    PythonProbeResult result;
    const auto path = widen(absolute_utf8(candidate.command));
    auto module = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) module = LoadLibraryW(path.c_str());
    if (!module) {
        result.error = "Could not inspect CPython library: "
            + windows_error(GetLastError());
        return result;
    }
    PythonApi api;
    std::string symbol_error;
    if (!api.resolve([module](const char *name) -> void * {
            return reinterpret_cast<void *>(GetProcAddress(module, name));
        }, symbol_error)) {
        result.error = "Configured DLL is not a supported CPython runtime: "
            + symbol_error;
        FreeLibrary(module);
        return result;
    }
    const std::string full_version = api.get_version();
    FreeLibrary(module);
    const auto separator = full_version.find(' ');
    const auto version = full_version.substr(0, separator);
    if (!supported_version(version)) {
        result.error = "CPython " + version + " is older than 3.11";
        return result;
    }
    const auto parsed = parse_version(version);
    const auto runtime_directory = std::filesystem::path(path).parent_path();
    const auto version_digits = std::to_wstring(std::get<0>(*parsed))
        + std::to_wstring(std::get<1>(*parsed));
    const auto standard_library = runtime_directory / L"Lib" / L"encodings";
    const auto zipped_library = runtime_directory
        / (L"python" + version_digits + L".zip");
    std::error_code filesystem_error;
    if (!std::filesystem::is_directory(standard_library, filesystem_error)
        && !std::filesystem::is_regular_file(zipped_library,
                                             filesystem_error)) {
        result.error = "Configured CPython DLL has no adjacent standard library";
        return result;
    }
    result.usable = true;
    result.runtime.library = narrow(path);
    result.runtime.version = version;
    result.runtime.details.emplace("source", "configured-library");
    return result;
}

PythonProbeResult probe_candidate(const PythonCandidate &candidate,
                                  const script::ExecutionControl &control)
{
    control.throw_if_interrupted();
    if (has_library_extension(candidate.command)) {
        return probe_library(candidate);
    }

    PythonProbeResult result;
    auto output = run_probe_process(candidate, control, result.error);
    if (output.empty()) return result;
    auto executable = field(output, "PBFILER_EXEC");
    auto version = field(output, "PBFILER_VERSION");
    auto library = field(output, "PBFILER_LIBRARY");
    if (executable.empty() || version.empty() || library.empty()) {
        result.error = "Python probe returned incomplete runtime information";
        return result;
    }
    if (!supported_version(version)) {
        result.error = "CPython " + version + " is older than 3.11";
        return result;
    }
    std::error_code filesystem_error;
    if (!std::filesystem::is_regular_file(std::filesystem::path(widen(library)),
                                          filesystem_error)) {
        result.error = "CPython runtime library was not found: " + library;
        return result;
    }
    PythonCandidate library_candidate;
    library_candidate.command = library;
    const auto library_probe = probe_library(library_candidate);
    if (!library_probe.usable) {
        result.error = "CPython runtime library is not loadable by this process: "
            + library_probe.error;
        return result;
    }
    result.usable = true;
    result.runtime.executable = std::move(executable);
    result.runtime.library = std::move(library);
    result.runtime.version = std::move(version);
    result.runtime.details.emplace("probe", candidate.command);
    return result;
}

std::optional<std::wstring> environment_value(const wchar_t *name)
{
    const auto required = GetEnvironmentVariableW(name, nullptr, 0);
    if (!required) return std::nullopt;
    std::wstring value(required, L'\0');
    const auto written = GetEnvironmentVariableW(name, value.data(), required);
    if (!written || written >= required) return std::nullopt;
    value.resize(written);
    return value;
}

std::optional<std::wstring> registry_string(HKEY key, const wchar_t *name)
{
    DWORD type = 0;
    DWORD size = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS
        || (type != REG_SZ && type != REG_EXPAND_SZ) || size < sizeof(wchar_t)) {
        return std::nullopt;
    }
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(key, name, nullptr, &type,
            reinterpret_cast<BYTE *>(value.data()), &size) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    if (type == REG_EXPAND_SZ) {
        const auto required = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
        if (required) {
            std::wstring expanded(required, L'\0');
            if (ExpandEnvironmentStringsW(value.c_str(), expanded.data(), required)) {
                while (!expanded.empty() && expanded.back() == L'\0') {
                    expanded.pop_back();
                }
                value = std::move(expanded);
            }
        }
    }
    return value;
}

struct RegistryCandidate {
    int major = 0;
    int minor = 0;
    PythonCandidate candidate;
};

void append_registry_candidates(std::vector<RegistryCandidate> &output,
                                HKEY hive, REGSAM view)
{
    RegistryKey root;
    if (RegOpenKeyExW(hive, L"Software\\Python\\PythonCore", 0,
            KEY_READ | view, root.put()) != ERROR_SUCCESS) return;

    for (DWORD index = 0;; ++index) {
        wchar_t name[256];
        DWORD name_size = static_cast<DWORD>(std::size(name));
        const auto status = RegEnumKeyExW(root.get(), index, name, &name_size,
            nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status != ERROR_SUCCESS) continue;
        const auto version_text = narrow(std::wstring_view(name, name_size));
        const auto parsed = parse_version(version_text + ".0");
        if (!parsed || std::get<0>(*parsed) != 3 || std::get<1>(*parsed) < 11) {
            continue;
        }

        RegistryKey install;
        const auto subkey = std::wstring(name, name_size) + L"\\InstallPath";
        if (RegOpenKeyExW(root.get(), subkey.c_str(), 0, KEY_READ | view,
                install.put()) != ERROR_SUCCESS) continue;
        auto executable = registry_string(install.get(), L"ExecutablePath");
        if (!executable) {
            const auto directory = registry_string(install.get(), nullptr);
            if (directory) {
                executable = (std::filesystem::path(*directory) / L"python.exe")
                                 .wstring();
            }
        }
        if (!executable || executable->empty()) continue;
        PythonCandidate candidate;
        candidate.command = narrow(*executable);
        candidate.hints.emplace("registryVersion", version_text);
        output.push_back({std::get<0>(*parsed), std::get<1>(*parsed),
                          std::move(candidate)});
    }
}

class WindowsPythonModule final : public PythonRuntimeModule {
public:
    WindowsPythonModule(HMODULE module, PythonApi api, std::string path)
        : module_(module), api_(std::move(api)), path_(std::move(path)) {}
    ~WindowsPythonModule() override { if (module_) FreeLibrary(module_); }
    PythonApi &api() noexcept override { return api_; }
    const PythonApi &api() const noexcept override { return api_; }
    const std::string &loaded_path() const noexcept override { return path_; }
    void keep_loaded_until_process_exit() noexcept override { module_ = nullptr; }

private:
    HMODULE module_ = nullptr;
    PythonApi api_;
    std::string path_;
};

} // namespace

PythonRuntimeDiscovery make_python_runtime_discovery(
    std::optional<std::string> configured)
{
    PythonRuntimeDiscovery result;
    if (!configured) {
        if (const auto environment = environment_value(L"PBFILER_PYTHON")) {
            configured = narrow(*environment);
        }
    }
    if (configured && !configured->empty()) {
        result.inputs.configured = PythonCandidate{
            PythonCandidateKind::Configured, *configured, {}, {}};
    }
    result.inputs.launchers.push_back(
        {PythonCandidateKind::Launcher, "py", {"-3"}, {}});
    result.inputs.path_entries.push_back(
        {PythonCandidateKind::Path, "python3", {}, {}});
    result.inputs.path_entries.push_back(
        {PythonCandidateKind::Path, "python", {}, {}});

    std::vector<RegistryCandidate> registry;
    append_registry_candidates(registry, HKEY_CURRENT_USER, KEY_WOW64_64KEY);
    append_registry_candidates(registry, HKEY_CURRENT_USER, KEY_WOW64_32KEY);
    append_registry_candidates(registry, HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY);
    append_registry_candidates(registry, HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY);
    std::stable_sort(registry.begin(), registry.end(),
        [](const auto &left, const auto &right) {
            return std::tie(left.major, left.minor)
                > std::tie(right.major, right.minor);
        });
    for (auto &entry : registry) {
        result.inputs.registry_entries.push_back(std::move(entry.candidate));
    }
    result.probe = [](const PythonCandidate &candidate,
                      const script::ExecutionControl &control) {
        return probe_candidate(candidate, control);
    };
    return result;
}

std::unique_ptr<PythonRuntimeModule> load_python_runtime(
    const PythonRuntime &runtime, std::string &error)
{
    if (runtime.library.empty()) {
        error = "Detected Python runtime did not provide a DLL path";
        return {};
    }
    std::string path;
    try {
        path = absolute_utf8(runtime.library);
    } catch (const std::exception &exception) {
        error = exception.what();
        return {};
    }
    const auto wide_path = widen(path);
    auto module = LoadLibraryExW(wide_path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) {
        module = LoadLibraryW(wide_path.c_str());
        if (!module) {
            error = "Could not load CPython runtime '" + path + "': "
                + windows_error(GetLastError());
            return {};
        }
    }

    PythonApi api;
    if (!api.resolve([module](const char *name) -> void * {
            return reinterpret_cast<void *>(GetProcAddress(module, name));
        }, error)) {
        FreeLibrary(module);
        return {};
    }
    const std::string full_version = api.get_version();
    const auto separator = full_version.find(' ');
    const auto version = full_version.substr(0, separator);
    if (!supported_version(version)) {
        error = "Loaded CPython " + version + " is older than 3.11";
        FreeLibrary(module);
        return {};
    }
    return std::make_unique<WindowsPythonModule>(module, std::move(api),
                                                 std::move(path));
}

} // namespace pbfiler::platform
