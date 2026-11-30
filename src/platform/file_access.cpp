#include "platform/platform_actions.h"
#include "core/path.h"

#include <algorithm>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <restartmanager.h>
#include <tlhelp32.h>
#include <unordered_map>
#include <unordered_set>
#elif defined(__APPLE__)
#include <libproc.h>
#endif

namespace pbfiler::platform {
namespace fs = std::filesystem;
QuitOutcome FileUser::quit_outcome(std::error_code error) const
{
    if (!error) return QuitOutcome::Exited;
    if (holder_exited) {
        const bool holder_gone = holder_exited();
        const bool owner_gone = !owner_pid || (owner_exited && owner_exited());
        if (holder_gone && owner_gone)
            return error == std::errc::no_such_process ? QuitOutcome::AlreadyExited : QuitOutcome::Exited;
        if (owner_pid && owner_gone) return QuitOutcome::HolderStillRunning;
        if (owner_pid && holder_gone) return QuitOutcome::OwnerStillRunning;
    }
    if (error == std::errc::no_such_process) return QuitOutcome::AlreadyExited;
    if (error == std::errc::timed_out) return QuitOutcome::TimedOut;
    return QuitOutcome::Failed;
}

#ifdef __APPLE__
std::function<std::error_code()> mac_file_user_force_quit_action(unsigned long pid);
#endif

AccessIssue access_issue(const std::error_code &error)
{
#ifdef _WIN32
    if (error.category() == std::system_category()
        && (error.value() == ERROR_SHARING_VIOLATION || error.value() == ERROR_LOCK_VIOLATION
            || error.value() == ERROR_USER_MAPPED_FILE)) return AccessIssue::Sharing;
#endif
    if (error == std::errc::device_or_resource_busy || error == std::errc::text_file_busy)
        return AccessIssue::Sharing;
    if (error == std::errc::read_only_file_system) return AccessIssue::ReadOnly;
    if (error == std::errc::permission_denied || error == std::errc::operation_not_permitted)
        return AccessIssue::Denied;
    return AccessIssue::Other;
}

namespace {
#ifdef _WIN32
struct Handle {
    HANDLE value;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

bool may_force_quit(HANDLE process, DWORD pid)
{
    DWORD shell_pid{}, own_session{}, session{};
    GetWindowThreadProcessId(GetShellWindow(), &shell_pid);
    using IsCritical = BOOL (WINAPI *)(HANDLE, PBOOL);
    static const auto is_critical = reinterpret_cast<IsCritical>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsProcessCritical"));
    BOOL critical = TRUE;
    return pid != GetCurrentProcessId() && pid != shell_pid
        && ProcessIdToSessionId(pid, &session) && ProcessIdToSessionId(GetCurrentProcessId(), &own_session)
        && session == own_session && is_critical && is_critical(process, &critical) && !critical;
}

std::error_code terminate_instance(DWORD pid, FILETIME creation, HANDLE observed)
{
    const auto gone = std::make_error_code(std::errc::no_such_process);
    if (WaitForSingleObject(observed, 0) == WAIT_OBJECT_0) return gone;
    // Windows can refuse termination while an earlier exit is in progress.
    // The original synchronization handle stays usable through that transition.
    const auto check_error = [observed, gone](std::error_code error) {
        return WaitForSingleObject(observed, 5000) == WAIT_OBJECT_0 ? gone : error;
    };
    Handle current{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)};
    if (!current.value) {
        const DWORD error = GetLastError();
        return check_error({static_cast<int>(error), std::system_category()});
    }
    FILETIME birth{}, exited{}, kernel{}, cpu{};
    if (!GetProcessTimes(current.value, &birth, &exited, &kernel, &cpu))
        return check_error({static_cast<int>(GetLastError()), std::system_category()});
    if (CompareFileTime(&birth, &creation) != 0 || WaitForSingleObject(current.value, 0) == WAIT_OBJECT_0)
        return gone;
    if (!may_force_quit(current.value, pid)) return check_error(std::make_error_code(std::errc::operation_not_permitted));
    if (!TerminateProcess(current.value, ERROR_PROCESS_ABORTED)) {
        return check_error({static_cast<int>(GetLastError()), std::system_category()});
    }
    const auto wait = WaitForSingleObject(current.value, 5000);
    if (wait == WAIT_OBJECT_0) return {};
    if (wait == WAIT_TIMEOUT) return std::make_error_code(std::errc::timed_out);
    return {static_cast<int>(GetLastError()), std::system_category()};
}

fs::path process_image(HANDLE process)
{
    std::wstring image(32768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process, 0, image.data(), &length)) return {};
    image.resize(length);
    return image;
}

struct AppProcessTree {
    FILETIME observed{};
    std::unordered_map<DWORD, DWORD> parents;
    std::unordered_set<DWORD> windows;

    AppProcessTree()
    {
        GetSystemTimeAsFileTime(&observed);
        Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (snapshot.value != INVALID_HANDLE_VALUE && Process32FirstW(snapshot.value, &entry)) {
            do { parents.emplace(entry.th32ProcessID, entry.th32ParentProcessID); }
            while (Process32NextW(snapshot.value, &entry));
        }
        EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), collect_window, reinterpret_cast<LPARAM>(this));
    }

    static BOOL CALLBACK collect_window(HWND window, LPARAM context)
    {
        if ((GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE) && !GetWindow(window, GW_OWNER)
            && !(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
            DWORD pid{};
            GetWindowThreadProcessId(window, &pid);
            reinterpret_cast<AppProcessTree *>(context)->windows.insert(pid);
        }
        return TRUE;
    }

    void bind_owner(FileUser &user, FILETIME child_birth) const
    {
        if (user.executable.empty() || windows.contains(user.pid) || CompareFileTime(&child_birth, &observed) > 0) return;
        DWORD pid = user.pid;
        for (size_t depth = 0; depth < parents.size(); ++depth) {
            const auto link = parents.find(pid);
            if (link == parents.end() || !link->second || link->second == pid) return;
            pid = link->second;
            Handle parent{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
            FILETIME birth{}, exit{}, kernel{}, cpu{};
            if (!parent.value || WaitForSingleObject(parent.value, 0) != WAIT_TIMEOUT
                || !GetProcessTimes(parent.value, &birth, &exit, &kernel, &cpu)
                || CompareFileTime(&birth, &child_birth) > 0 || !may_force_quit(parent.value, pid)
                || !path::equivalent_lexical(process_image(parent.value), user.executable)) return;
            child_birth = birth;
            if (!windows.contains(pid)) continue;
            auto observed = std::make_shared<Handle>(parent.value);
            parent.value = nullptr;
            user.owner_pid = pid;
            user.owner_exited = [observed] { return WaitForSingleObject(observed->value, 0) == WAIT_OBJECT_0; };
            user.force_quit = [pid, birth, observed, quit_holder = user.force_quit] {
                const auto owner_error = terminate_instance(pid, birth, observed->value);
                if (owner_error && owner_error != std::errc::no_such_process) return owner_error;
                const auto holder_error = quit_holder();
                return holder_error == std::errc::no_such_process ? owner_error : holder_error;
            };
            return;
        }
    }
};

void add_user(std::vector<FileUser> &users, const fs::path &resource, DWORD pid,
              const AppProcessTree &apps, const wchar_t *app_name = L"", const FILETIME *started = nullptr)
{
    if (!pid || std::any_of(users.begin(), users.end(), [&](const FileUser &u) {
        return u.pid == pid && u.resource == resource;
    })) return;
    FileUser user{resource, pid, path::to_utf8(fs::path(app_name)), {}};
    Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    if (process.value) {
        FILETIME creation{}, exit{}, kernel{}, cpu{};
        const bool have_creation = GetProcessTimes(process.value, &creation, &exit, &kernel, &cpu);
        if (started && have_creation && CompareFileTime(&creation, started) != 0) return;
        user.executable = process_image(process.value);
        if (have_creation && may_force_quit(process.value, pid)) {
            auto observed = std::make_shared<Handle>(OpenProcess(SYNCHRONIZE, FALSE, pid));
            if (observed->value) {
                user.holder_exited = [observed] { return WaitForSingleObject(observed->value, 0) == WAIT_OBJECT_0; };
                user.force_quit = [pid, creation, observed] { return terminate_instance(pid, creation, observed->value); };
                apps.bind_owner(user, creation);
            }
        }
    }
    if (user.name.empty()) user.name = path::to_utf8(user.executable.filename());
    users.push_back(std::move(user));
}

// Query the filesystem directly: Restart Manager may omit an ordinary data handle
// and does not accept directory resources. Zero desired access works with exclusive opens.
void handle_users(const fs::path &resource, std::vector<FileUser> &users, const AppProcessTree &apps)
{
    using Query = NTSTATUS (NTAPI *)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    static const auto query = reinterpret_cast<Query>(GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
    if (!query) return;
    Handle handle{CreateFileW(path::for_io(resource).c_str(), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (handle.value == INVALID_HANDLE_VALUE) return;
    std::vector<ULONG_PTR> buffer(65);
    IO_STATUS_BLOCK io{};
    constexpr auto process_ids_using_file = static_cast<FILE_INFORMATION_CLASS>(47);
    for (;;) {
        const auto status = query(handle.value, &io, buffer.data(),
            static_cast<ULONG>(buffer.size() * sizeof(ULONG_PTR)), process_ids_using_file);
        if (status == static_cast<NTSTATUS>(0x80000005L) || status == static_cast<NTSTATUS>(0xc0000004L)
            || status == static_cast<NTSTATUS>(0xc0000023L)) {
            if (buffer.size() >= 1024 * 1024) return;
            buffer.resize(buffer.size() * 2);
            continue;
        }
        if (status < 0) return;
        // The leading ULONG count is followed by pointer-aligned PID slots.
        const auto count = std::min<size_t>(static_cast<ULONG>(buffer.front()), buffer.size() - 1);
        for (size_t i = 0; i < count; ++i) {
            const auto pid = static_cast<DWORD>(buffer[i + 1]);
            if (pid != GetCurrentProcessId()) add_user(users, resource, pid, apps);
        }
        return;
    }
}

void file_users(const fs::path &resource, std::vector<FileUser> &users, const AppProcessTree &apps)
{
    DWORD session{};
    WCHAR key[CCH_RM_SESSION_KEY + 1]{};
    if (RmStartSession(&session, 0, key) != ERROR_SUCCESS) return;
    struct End { DWORD session; ~End() { RmEndSession(session); } } end{session};
    const wchar_t *file = resource.c_str();
    if (RmRegisterResources(session, 1, &file, 0, nullptr, 0, nullptr) != ERROR_SUCCESS) return;
    std::vector<RM_PROCESS_INFO> processes(8);
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT count = static_cast<UINT>(processes.size()), needed = 0;
        DWORD reboot{};
        const auto status = RmGetList(session, &needed, &count, processes.data(), &reboot);
        if (status == ERROR_MORE_DATA && needed <= 4096) { processes.resize(needed); continue; }
        if (status != ERROR_SUCCESS) return;
        for (UINT i = 0; i < count; ++i) {
            const auto &p = processes[i];
            add_user(users, resource, p.Process.dwProcessId, apps, p.strAppName, &p.Process.ProcessStartTime);
        }
        return;
    }
}

void inspect(const fs::path &resource, std::vector<FileUser> &users, std::stop_token stop, const AppProcessTree &apps,
             const FileUsersUpdate &update)
{
    const auto attrs = GetFileAttributesW(path::for_io(resource).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    size_t published = users.size();
    const auto publish = [&] {
        if (update && published != users.size() && !stop.stop_requested()) {
            update(users);
            published = users.size();
        }
    };
    handle_users(resource, users, apps);
    publish();
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) { file_users(resource, users, apps); return; }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) || path::is_network_volume(resource)) return;

    // A loaded executable or DLL can outlive the file handle that created its image section.
    for (const auto &[pid, parent] : apps.parents) {
        if (stop.stop_requested()) return;
        if (!pid) continue;
        Handle modules{CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid)};
        MODULEENTRY32W module{sizeof(module)};
        if (modules.value == INVALID_HANDLE_VALUE || !Module32FirstW(modules.value, &module)) continue;
        do {
            if (path::is_same_or_descendant(module.szExePath, resource)) {
                add_user(users, module.szExePath, pid, apps);
                break;
            }
        } while (Module32NextW(modules.value, &module));
    }

    publish();

    // Keep scanning siblings after an inaccessible directory. A single open file
    // can block a rename regardless of its depth or position in the enumeration.
    std::vector<fs::path> directories{resource};
    while (!directories.empty() && !stop.stop_requested()) {
        auto directory = std::move(directories.back());
        directories.pop_back();
        std::error_code ec;
        fs::directory_iterator it(path::for_io(directory), fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end && !stop.stop_requested(); it.increment(ec)) {
            const auto child = directory / it->path().filename();
            const auto native = path::for_io(child);
            const auto flags = GetFileAttributesW(native.c_str());
            if (flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const bool is_dir = (flags & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (is_dir) directories.push_back(child);
            // Test both delete sharing and existing read/write access. Release the
            // probe immediately, before asking Windows for the actual process IDs.
            DWORD error{};
            {
                Handle probe{CreateFileW(native.c_str(), DELETE, 0, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
                if (probe.value == INVALID_HANDLE_VALUE) error = GetLastError();
            }
            if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED &&
                error != ERROR_USER_MAPPED_FILE && error != ERROR_LOCK_VIOLATION) continue;
            const auto before = users.size();
            handle_users(child, users, apps);
            if (!is_dir && before == users.size() && error != ERROR_ACCESS_DENIED) file_users(child, users, apps);
        }
        publish();
    }
}
#elif defined(__APPLE__)
void inspect(const fs::path &resource, std::vector<FileUser> &users, std::stop_token)
{
    const int bytes = proc_listpidspath(PROC_ALL_PIDS, 0, resource.c_str(), 0, nullptr, 0);
    if (bytes <= 0) return;
    std::vector<int> pids(bytes / sizeof(int) + 16);
    const int used = proc_listpidspath(PROC_ALL_PIDS, 0, resource.c_str(), 0,
                                      pids.data(), static_cast<int>(pids.size() * sizeof(int)));
    for (int i = 0; i < used / static_cast<int>(sizeof(int)); ++i) {
        char image[PROC_PIDPATHINFO_MAXSIZE]{};
        proc_pidpath(pids[i], image, sizeof(image));
        fs::path executable(image);
        users.push_back({resource, static_cast<unsigned long>(pids[i]), path::to_utf8(executable.filename()),
                         executable, mac_file_user_force_quit_action(pids[i])});
    }
}
#endif
}

std::vector<FileUser> find_file_users(const FileFailure &failure, std::stop_token stop, const FileUsersUpdate &update)
{
    std::vector<FileUser> users;
#if defined(_WIN32) || defined(__APPLE__)
    if (failure.issue == AccessIssue::Sharing || failure.issue == AccessIssue::Denied) {
#ifdef _WIN32
        const AppProcessTree apps;
#endif
        for (const auto *resource : {&failure.source, &failure.destination}) {
            if (resource->empty() || stop.stop_requested()) continue;
#ifdef _WIN32
            inspect(*resource, users, stop, apps, update);
#else
            inspect(*resource, users, stop);
#endif
        }
    }
#endif
    return users;
}
}
