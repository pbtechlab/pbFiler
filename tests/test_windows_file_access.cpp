#include "core/path.h"
#include "ops/file_ops.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;
using namespace pbfiler;
using namespace pbfiler::platform;

namespace {
void check(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
struct Handle {
    HANDLE value;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
int hold_items()
{
    Handle file{CreateFileW(L"folder\\held.txt", GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, 0, nullptr)};
    Handle dir{CreateFileW(L"folder", FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
    Handle deep{CreateFileW(L"large\\zzz\\held.txt", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)};
    if (deep.value == INVALID_HANDLE_VALUE) return 2;
    if (file.value == INVALID_HANDLE_VALUE || dir.value == INVALID_HANDLE_VALUE) return 2;
    std::ofstream("ready-" + std::to_string(GetCurrentProcessId())) << "ready";
    for (int i = 0; i < 600 && !fs::exists("done"); ++i) Sleep(100);
    return 0;
}

int own_holder(bool worker_exits_with_owner)
{
    // The runner starts this window on a private desktop.
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Test application", WS_POPUP,
                                  0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return 2;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    wchar_t exe[32768]{};
    GetModuleFileNameW(nullptr, exe, 32768);
    auto command = L"\"" + std::wstring(exe) + L"\" --hold";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION worker{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &worker)) return 3;
    CloseHandle(worker.hThread);
    Handle job{nullptr};
    if (worker_exits_with_owner) {
        job.value = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))
            || !AssignProcessToJobObject(job.value, worker.hProcess)) return 4;
    }
    std::ofstream("worker.pid") << worker.dwProcessId;
    for (int i = 0; i < 600 && !fs::exists("done"); ++i) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(100);
    }
    CloseHandle(worker.hProcess);
    return 0;
}
}

int main(int argc, char **argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--hold") return hold_items();
    if (argc == 2 && std::string_view(argv[1]) == "--own") return own_holder(false);
    if (argc == 2 && std::string_view(argv[1]) == "--own-job") return own_holder(true);
    const bool cascade = argc == 2 && std::string_view(argv[1]) == "--cascade";
    const auto root = fs::temp_directory_path() / ("pbfiler-file-access-" + std::to_string(GetCurrentProcessId())
        + "-" + std::to_string(GetTickCount64()));
    const auto folder = root / "folder", file = folder / "held.txt", dest = root / "dest";
    fs::create_directories(folder);
    fs::create_directory(dest);
    const auto large = root / "large", deep = large / "zzz" / "held.txt";
    fs::create_directories(deep.parent_path());
    for (int i = 0; i < 600; ++i) std::ofstream(large / ("entry-" + std::to_string(i)));
    std::ofstream(deep) << "nested fixture";
    std::ofstream(file) << "locked fixture";
    int status = 0;
    PROCESS_INFORMATION child{}, second{};
    const auto initial_desktop = GetThreadDesktop(GetCurrentThreadId());
    auto desktop_name = L"pbFilerOwnerTest-" + std::to_wstring(GetCurrentProcessId());
    auto desktop = CreateDesktopW(desktop_name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    DWORD worker_pid{};
    Handle worker{nullptr};
    try {
        check(desktop && SetThreadDesktop(desktop), "could not select private desktop");
        wchar_t exe[32768]{};
        check(GetModuleFileNameW(nullptr, exe, 32768) > 0, "missing test executable path");
        for (auto *holder : {&child, &second}) {
            const bool owner = holder == &child;
            auto command = L"\"" + std::wstring(exe) + L"\" " + (owner ? (cascade ? L"--own-job" : L"--own") : L"--hold");
            STARTUPINFOW startup{sizeof(startup)};
            startup.lpDesktop = desktop_name.data();
            check(CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                 nullptr, root.c_str(), &startup, holder), "could not start file holder");
            CloseHandle(holder->hThread);
            if (owner) {
                for (int n = 0; n < 100 && !worker_pid; ++n) {
                    std::ifstream(root / "worker.pid") >> worker_pid;
                    if (!worker_pid) Sleep(50);
                }
                worker.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, worker_pid);
                check(worker.value != nullptr, "missing child of windowed owner");
            }
            const auto ready = root / ("ready-" + std::to_string(owner ? worker_pid : holder->dwProcessId));
            for (int n = 0; n < 100 && !fs::exists(ready); ++n) Sleep(50);
            check(fs::exists(ready), "holder did not open file and directory");
        }
        FileUser observed{};
        for (const auto &source : {file, folder}) {
            fs::path target;
            std::error_code ec;
            std::string error;
            check(!FileOps::rename(source, "new-name", target, error, &ec), "locked item was renamed");
            const auto issue = access_issue(ec);
            check(issue == AccessIssue::Sharing || issue == AccessIssue::Denied, "incorrect lock classification");
            auto users = find_file_users({"history.rename", source, target, error, issue}, {});
            auto found = [&](const fs::path &item) {
                return std::any_of(users.begin(), users.end(), [&](const auto &user) {
                    return user.pid == worker_pid && path::equivalent_lexical(user.executable, exe)
                        && path::equivalent_lexical(user.resource, item);
                });
            };
            check(found(source), "missing holder PID, executable or resource path");
            for (const auto &user : users)
                if (user.pid == worker_pid && user.resource == file) {
                    check(user.owner_pid == child.dwProcessId, "windowed app was not linked to its file holder");
                    observed = user;
                }
            if (source == folder) check(found(file), "missing locked child path");
        }
        fs::path deep_target;
        std::error_code deep_ec;
        std::string deep_message;
        check(!FileOps::rename(large, "attempt", deep_target, deep_message, &deep_ec),
              "nested holder did not block the directory rename");
        bool published = false;
        const auto deep_users = find_file_users({"history.rename", large, deep_target, deep_message, access_issue(deep_ec)}, {},
            [&](const std::vector<FileUser> &users) {
                published = std::any_of(users.begin(), users.end(), [&](const auto &user) {
                    return user.pid == worker_pid && path::equivalent_lexical(user.resource, deep);
                });
            });
        check(published, "nested holder was not published during discovery");
        check(std::any_of(deep_users.begin(), deep_users.end(), [&](const auto &user) {
            return user.pid == worker_pid && path::equivalent_lexical(user.resource, deep)
                && path::equivalent_lexical(user.executable, exe);
        }), "directory scan missed the only locked item beyond 600 siblings");
        const auto moved = FileOps::paste({file}, ClipboardAction::Move, dest, CollisionPolicy::Skip, {});
        check(moved.first_failure && moved.first_failure->source == file
              && moved.first_failure->destination == dest / file.filename()
              && moved.first_failure->issue != AccessIssue::Other, "move lost the lock or paths");
        const auto removed = FileOps::trash({file});
        check(removed.first_failure && removed.first_failure->source == file
              && removed.first_failure->issue != AccessIssue::Other, "delete lost the lock or file path");
        check(find_file_users({"history.rename", file, {}, "invalid name", AccessIssue::Other}, {}).empty(),
              "unrelated errors must not blame the holder");
        const std::error_code denied{ERROR_ACCESS_DENIED, std::system_category()};
        check(observed.quit_outcome(denied) == QuitOutcome::Failed, "access denial against live processes was hidden");
        if (!cascade) {
            check(TerminateProcess(child.hProcess, ERROR_PROCESS_ABORTED) && WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
                  "fixture owner did not exit");
            check(observed.quit_outcome(denied) == QuitOutcome::HolderStillRunning, "partial exit reported as total failure");
        }
        check(observed.force_quit && !observed.force_quit(), "could not force quit the windowless file holder");
        check(WaitForSingleObject(child.hProcess, 0) == WAIT_OBJECT_0, "force quit returned before the holder exited");
        check(WaitForSingleObject(worker.value, 0) == WAIT_OBJECT_0, "file-holding worker survived its app");
        DWORD code{};
        check(GetExitCodeProcess(child.hProcess, &code) && code == ERROR_PROCESS_ABORTED, "unexpected holder exit code");
        check(observed.quit_outcome(denied) == QuitOutcome::Exited, "late access denial masked a confirmed exit");
        check(observed.quit_outcome(observed.force_quit()) == QuitOutcome::AlreadyExited, "stale action failed to identify the exited process");
        const auto remaining = find_file_users(*removed.first_failure, {});
        check(std::none_of(remaining.begin(), remaining.end(), [&](const auto &holder) {
            return holder.pid == worker_pid;
        }), "refreshed list retained the terminated process");
        const auto other = std::find_if(remaining.begin(), remaining.end(), [&](const auto &holder) {
            return holder.pid == second.dwProcessId;
        });
        check(other != remaining.end() && other->force_quit && !other->force_quit(),
              "second holder was not independently actionable after refresh");
        fs::path target;
        std::string error;
        check(FileOps::rename(file, "released.txt", target, error), "rename should succeed after quit");
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; status = 1; }
    std::ofstream(root / "done") << "done";
    for (auto handle : {child.hProcess, second.hProcess})
        if (handle) { WaitForSingleObject(handle, 10000); CloseHandle(handle); }
    if (worker.value) WaitForSingleObject(worker.value, 10000);
    SetThreadDesktop(initial_desktop);
    if (desktop) CloseDesktop(desktop);
    std::error_code ignored;
    fs::remove_all(root, ignored);
    return status;
}
