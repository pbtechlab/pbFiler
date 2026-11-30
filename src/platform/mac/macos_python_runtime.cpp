#include "platform/python_runtime.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace pbfiler::platform {
namespace {

using script::PythonCandidate;
using script::PythonCandidateKind;
using script::PythonProbeResult;
using script::PythonRuntime;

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
            if (end == value.size() || value[end] != '.') return std::nullopt;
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

std::string run_probe_process(const PythonCandidate &candidate,
                              const script::ExecutionControl &control,
                              std::string &error)
{
    static constexpr std::string_view program = R"PYTHON(import os, sys, sysconfig
v = sys.version_info
choices = []
library = sysconfig.get_config_var("LDLIBRARY")
for directory in (sysconfig.get_config_var("LIBDIR"),
                  sysconfig.get_config_var("LIBPL")):
    if directory and library:
        choices.append(os.path.join(directory, library))
framework = sysconfig.get_config_var("PYTHONFRAMEWORK")
prefix = sysconfig.get_config_var("PYTHONFRAMEWORKPREFIX")
if framework and prefix:
    choices.append(os.path.join(prefix, framework + ".framework", "Versions",
                                "%d.%d" % (v.major, v.minor), framework))
selected = next((os.path.realpath(p) for p in choices if os.path.isfile(p)), "")
payload = "PBFILER_EXEC=" + os.path.realpath(sys.executable) + "\n"
payload += "PBFILER_VERSION=%d.%d.%d\n" % (v.major, v.minor, v.micro)
payload += "PBFILER_LIBRARY=" + selected + "\n"
sys.stdout.buffer.write(payload.encode("utf-8"))
)PYTHON";

    int descriptors[2];
    if (pipe(descriptors) != 0) {
        error = std::string("Could not create Python probe pipe: ")
            + std::strerror(errno);
        return {};
    }
    std::vector<std::string> storage;
    storage.reserve(candidate.arguments.size() + 3);
    storage.push_back(candidate.command);
    storage.insert(storage.end(), candidate.arguments.begin(),
                   candidate.arguments.end());
    storage.emplace_back("-c");
    storage.emplace_back(program);
    std::vector<char *> arguments;
    arguments.reserve(storage.size() + 1);
    for (auto &item : storage) arguments.push_back(item.data());
    arguments.push_back(nullptr);

    const auto child = fork();
    if (child < 0) {
        const auto code = errno;
        close(descriptors[0]);
        close(descriptors[1]);
        error = std::string("Could not fork Python probe: ")
            + std::strerror(code);
        return {};
    }
    if (child == 0) {
        dup2(descriptors[1], STDOUT_FILENO);
        dup2(descriptors[1], STDERR_FILENO);
        close(descriptors[0]);
        close(descriptors[1]);
        execvp(arguments[0], arguments.data());
        _exit(127);
    }

    close(descriptors[1]);
    const auto flags = fcntl(descriptors[0], F_GETFL, 0);
    if (flags < 0 || fcntl(descriptors[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        const auto code = errno;
        kill(child, SIGKILL);
        int wait_status = 0;
        waitpid(child, &wait_status, 0);
        close(descriptors[0]);
        error = std::string("Could not configure Python probe pipe: ")
            + std::strerror(code);
        return {};
    }
    std::string output;
    int wait_status = 0;
    bool complete = false;
    try {
        while (!complete) {
            control.throw_if_interrupted();
            char buffer[4096];
            for (;;) {
                const auto count = read(descriptors[0], buffer, sizeof buffer);
                if (count > 0) {
                    output.append(buffer, static_cast<std::size_t>(count));
                    if (output.size() > 1024 * 1024) {
                        kill(child, SIGKILL);
                        waitpid(child, &wait_status, 0);
                        close(descriptors[0]);
                        error = "Python probe output exceeded 1 MiB";
                        return {};
                    }
                    continue;
                }
                if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK
                    && errno != EINTR) {
                    error = std::string("Could not read Python probe output: ")
                        + std::strerror(errno);
                }
                break;
            }
            const auto waited = waitpid(child, &wait_status, WNOHANG);
            if (waited == child) complete = true;
            else if (waited < 0) {
                error = std::string("Could not wait for Python probe: ")
                    + std::strerror(errno);
                kill(child, SIGKILL);
                waitpid(child, &wait_status, 0);
                complete = true;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    } catch (...) {
        kill(child, SIGKILL);
        waitpid(child, &wait_status, 0);
        close(descriptors[0]);
        throw;
    }

    fcntl(descriptors[0], F_SETFL, flags & ~O_NONBLOCK);
    for (;;) {
        char buffer[4096];
        const auto count = read(descriptors[0], buffer, sizeof buffer);
        if (count > 0) output.append(buffer, static_cast<std::size_t>(count));
        else if (count < 0 && errno == EINTR) continue;
        else break;
    }
    close(descriptors[0]);
    if (!WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0) {
        error = "Python probe failed";
        if (WIFEXITED(wait_status)) {
            error += " with exit code " + std::to_string(WEXITSTATUS(wait_status));
        }
        if (!output.empty()) error += ": " + output;
        return {};
    }
    return output;
}

bool has_library_extension(std::string_view command)
{
    const auto path = std::filesystem::path(command);
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char value) {
                       return static_cast<char>(std::tolower(value));
                   });
    return extension == ".dylib" || extension == ".so"
        || (path.filename() == "Python"
            && path.string().find(".framework/") != std::string::npos);
}

PythonProbeResult probe_library(const PythonCandidate &candidate)
{
    PythonProbeResult result;
    std::error_code path_error;
    const auto path = std::filesystem::absolute(candidate.command, path_error);
    if (path_error) {
        result.error = "Invalid CPython library path: " + path_error.message();
        return result;
    }
    auto *module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        const auto *detail = dlerror();
        result.error = std::string("Could not inspect CPython library: ")
            + (detail ? detail : "unknown dlopen error");
        return result;
    }
    PythonApi api;
    std::string symbol_error;
    if (!api.resolve([module](const char *name) -> void * {
            return dlsym(module, name);
        }, symbol_error)) {
        result.error = "Configured library is not a supported CPython runtime: "
            + symbol_error;
        dlclose(module);
        return result;
    }
    const std::string full_version = api.get_version();
    dlclose(module);
    const auto separator = full_version.find(' ');
    const auto version = full_version.substr(0, separator);
    if (!supported_version(version)) {
        result.error = "CPython " + version + " is older than 3.11";
        return result;
    }
    const auto parsed = parse_version(version);
    const auto version_directory = "python" + std::to_string(std::get<0>(*parsed))
        + "." + std::to_string(std::get<1>(*parsed));
    const auto base = path.filename() == "Python"
        ? path.parent_path() : path.parent_path().parent_path();
    std::error_code filesystem_error;
    if (!std::filesystem::is_directory(
            base / "lib" / version_directory / "encodings", filesystem_error)
        && !std::filesystem::is_directory(
            path.parent_path() / version_directory / "encodings",
            filesystem_error)) {
        result.error =
            "Configured CPython library has no adjacent standard library";
        return result;
    }
    result.usable = true;
    result.runtime.library = path.lexically_normal().string();
    result.runtime.version = version;
    result.runtime.details.emplace("source", "configured-library");
    return result;
}

PythonProbeResult probe_candidate(const PythonCandidate &candidate,
                                  const script::ExecutionControl &control)
{
    control.throw_if_interrupted();
    if (has_library_extension(candidate.command)) return probe_library(candidate);
    PythonProbeResult result;
    const auto output = run_probe_process(candidate, control, result.error);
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
    if (!std::filesystem::is_regular_file(library, filesystem_error)) {
        result.error = "CPython shared library was not found: " + library;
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

class MacPythonModule final : public PythonRuntimeModule {
public:
    MacPythonModule(void *module, PythonApi api, std::string path)
        : module_(module), api_(std::move(api)), path_(std::move(path)) {}
    ~MacPythonModule() override { if (module_) dlclose(module_); }
    PythonApi &api() noexcept override { return api_; }
    const PythonApi &api() const noexcept override { return api_; }
    const std::string &loaded_path() const noexcept override { return path_; }
    void keep_loaded_until_process_exit() noexcept override { module_ = nullptr; }

private:
    void *module_ = nullptr;
    PythonApi api_;
    std::string path_;
};

} // namespace

PythonRuntimeDiscovery make_python_runtime_discovery(
    std::optional<std::string> configured)
{
    PythonRuntimeDiscovery result;
    if (!configured) {
        if (const auto *environment = std::getenv("PBFILER_PYTHON");
            environment && *environment) {
            configured = std::string(environment);
        }
    }
    if (configured && !configured->empty()) {
        result.inputs.configured = PythonCandidate{
            PythonCandidateKind::Configured, *configured, {}, {}};
    }
    result.inputs.path_entries.push_back(
        {PythonCandidateKind::Path, "python3", {}, {}});
    result.inputs.path_entries.push_back(
        {PythonCandidateKind::Path, "python", {}, {}});
    for (const char *path : {"/opt/homebrew/bin/python3",
             "/usr/local/bin/python3",
             "/Library/Frameworks/Python.framework/Versions/Current/bin/python3",
             "/usr/bin/python3"}) {
        result.inputs.platform_defaults.push_back(
            {PythonCandidateKind::PlatformDefault, path, {}, {}});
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
        error = "Detected Python runtime did not provide a shared-library path";
        return {};
    }
    std::error_code path_error;
    auto path = std::filesystem::absolute(runtime.library, path_error);
    if (path_error) {
        error = "Invalid CPython library path: " + path_error.message();
        return {};
    }
    path = path.lexically_normal();
    dlerror();
    // CPython extension modules commonly resolve Python C symbols from the
    // process-global image when the interpreter is embedded.
    auto *module = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!module) {
        const auto *detail = dlerror();
        error = "Could not load CPython runtime '" + path.string() + "': "
            + (detail ? detail : "unknown dlopen error");
        return {};
    }
    PythonApi api;
    if (!api.resolve([module](const char *name) -> void * {
            return dlsym(module, name);
        }, error)) {
        dlclose(module);
        return {};
    }
    const std::string full_version = api.get_version();
    const auto separator = full_version.find(' ');
    const auto version = full_version.substr(0, separator);
    if (!supported_version(version)) {
        error = "Loaded CPython " + version + " is older than 3.11";
        dlclose(module);
        return {};
    }
    return std::make_unique<MacPythonModule>(module, std::move(api),
                                             path.string());
}

} // namespace pbfiler::platform
