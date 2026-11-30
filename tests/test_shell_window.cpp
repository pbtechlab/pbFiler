#include "platform/win/shell_window.h"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;
using pbfiler::platform::ShellWindow;
namespace {
void check(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
void check_hr(HRESULT hr, const char *message) { check(SUCCEEDED(hr), message); }
LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{ return DefWindowProcW(window, message, wparam, lparam); }

ComPtr<IDispatch> find_folder(const std::filesystem::path &folder, HWND expected)
{
    ComPtr<IShellWindows> windows;
    check_hr(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                               IID_PPV_ARGS(&windows)), "ShellWindows unavailable");
    const auto pidl = ILCreateFromPathW(folder.c_str());
    check(pidl != nullptr, "folder PIDL unavailable");
    VARIANT location{}, root{};
    const auto converted = InitVariantFromBuffer(pidl, ILGetSize(pidl), &location);
    CoTaskMemFree(pidl);
    check_hr(converted, "folder VARIANT failed");
    long hwnd = 0;
    ComPtr<IDispatch> result;
    const auto hr = windows->FindWindowSW(&location, &root, SWC_BROWSER, &hwnd,
                                         SWFO_NEEDDISPATCH, &result);
    VariantClear(&location);
    check(hr == S_OK && result, "registered folder was not found");
    if (expected) check(hwnd == static_cast<long>(reinterpret_cast<LONG_PTR>(expected)),
                        "Shell found the wrong window");
    return result;
}

void select_from_another_process(const std::filesystem::path &folder)
{
    const auto dispatch = find_folder(folder, nullptr);
    ComPtr<IWebBrowserApp> application;
    check_hr(dispatch.As(&application), "IWebBrowserApp unavailable");
    ComPtr<IDispatch> document;
    check_hr(application->get_Document(&document), "Document unavailable");
    ComPtr<IServiceProvider> services;
    check_hr(document.As(&services), "Document services unavailable");
    ComPtr<IFolderView> view;
    check_hr(services->QueryService(IID_IFolderView, IID_PPV_ARGS(&view)),
             "IFolderView service unavailable");
    const auto file = ILCreateFromPathW((folder / L"Japanese, audio.wav").c_str());
    check(file != nullptr, "file PIDL unavailable");
    PCUITEMID_CHILD items[]{ILFindLastID(file)};
    check_hr(view->SelectAndPositionItems(1, items, nullptr,
        SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED | SVSI_ENSUREVISIBLE),
        "relative selection failed");
    ComPtr<IShellBrowser> browser;
    check_hr(services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser)),
             "IShellBrowser service unavailable");
    ComPtr<IShellView> legacy_view;
    check_hr(browser->QueryActiveShellView(&legacy_view), "IShellView unavailable");
    check_hr(legacy_view->SelectItem(file, SVSI_SELECT), "absolute selection failed");
    check_hr(legacy_view->SelectItem(nullptr, SVSI_DESELECTOTHERS), "clear selection failed");
    CoTaskMemFree(file);
}
}

int wmain(int argc, wchar_t **argv)
{
    if (FAILED(OleInitialize(nullptr))) return 2;
    HWND window = nullptr;
    std::filesystem::path folder;
    ComPtr<ShellWindow> bridge;
    int result = 1;
    try {
        if (argc == 3 && std::wstring_view(argv[1]) == L"--client") {
            select_from_another_process(argv[2]);
            OleUninitialize();
            return 0;
        }
        wchar_t temp[MAX_PATH]{};
        check(GetTempPathW(MAX_PATH, temp) != 0, "temporary directory unavailable");
        folder = std::filesystem::path(temp) / (L"pbfiler-shell-" + std::to_wstring(GetCurrentProcessId())
            + L"-" + std::to_wstring(GetTickCount64()));
        check(std::filesystem::create_directory(folder), "fixture directory creation failed");
        std::ofstream(folder / L"Japanese, audio.wav") << "fixture";
        WNDCLASSW type{};
        type.lpfnWndProc = window_proc;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"pbFilerShellSelectionTest";
        check(RegisterClassW(&type) != 0, "window class registration failed");
        // The Shell collection is desktop-specific. Keep this test's window
        // hidden on the caller's desktop; never launch a folder or activate it.
        window = CreateWindowExW(WS_EX_NOACTIVATE, type.lpszClassName, L"Shell selection test",
            WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, type.hInstance, nullptr);
        check(window != nullptr, "test window creation failed");
        std::vector<std::pair<std::filesystem::path, UINT>> requests;
        bridge.Attach(new ShellWindow(window, [&](auto path, UINT flags) {
            requests.emplace_back(std::move(path), flags);
        }));
        check_hr(bridge->update(folder), "Shell registration failed");
        check_hr(bridge->update(folder), "idempotent registration failed");
        find_folder(folder, window);
        wchar_t executable[32768]{};
        check(GetModuleFileNameW(nullptr, executable, 32768) != 0, "test executable unavailable");
        auto command = L"\"" + std::wstring(executable) + L"\" --client \"" + folder.wstring() + L"\"";
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION child{};
        check(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &startup, &child), "selection client launch failed");
        CloseHandle(child.hThread);
        const auto deadline = GetTickCount64() + 10000;
        while (WaitForSingleObject(child.hProcess, 0) == WAIT_TIMEOUT && GetTickCount64() < deadline) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            Sleep(2);
        }
        DWORD exit_code = STILL_ACTIVE;
        GetExitCodeProcess(child.hProcess, &exit_code);
        if (exit_code == STILL_ACTIVE) TerminateProcess(child.hProcess, 3);
        CloseHandle(child.hProcess);
        check(exit_code == 0, "cross-process selection client failed");
        check(requests.size() == 3, "selection requests were lost");
        check(requests[0].first == folder / L"Japanese, audio.wav", "relative item path was lost");
        check(requests[1].first == requests[0].first, "absolute item path was lost");
        check(requests[2].first.empty(), "clear selection request was lost");
        check((requests[0].second & (SVSI_SELECT | SVSI_FOCUSED | SVSI_ENSUREVISIBLE))
               == (SVSI_SELECT | SVSI_FOCUSED | SVSI_ENSUREVISIBLE), "selection flags were lost");
        bridge->detach();
        check(bridge->SelectItem(nullptr, SVSI_DESELECTOTHERS) == E_UNEXPECTED,
              "detached window retained its callback");
        check(!IsWindowVisible(window) && GetForegroundWindow() != window,
              "test window became visible or active");
        std::cout << "Cross-process Shell folder discovery, modern/legacy selection, PIDLs, and teardown passed\n";
        result = 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; }
    if (bridge) bridge->detach();
    bridge.Reset();
    if (window) DestroyWindow(window);
    if (!folder.empty()) {
        std::error_code ignored;
        std::filesystem::remove(folder / L"Japanese, audio.wav", ignored);
        std::filesystem::remove(folder, ignored);
    }
    OleUninitialize();
    return result;
}
