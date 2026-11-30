#include "platform/win/native_window_filter.h"

#include <iostream>
#include <atomic>
#include <stdexcept>
#include <vector>

namespace {
UINT taskbar_created;
std::atomic_flag backend_locked = ATOMIC_FLAG_INIT;
int settings_notifications = 0;
int taskbar_notifications = 0;
int wheel_delta = 0;
bool reentrant_lock = false;

void check(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

LRESULT CALLBACK backend_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == taskbar_created) {
        ++taskbar_notifications;
        backend_locked.test_and_set();
        // Model the shell callback that used to re-enter winit under its mutex.
        SendMessageW(window, WM_SETTINGCHANGE, 0, 0);
        backend_locked.clear();
        return 0;
    }
    if (message == WM_SETTINGCHANGE) {
        ++settings_notifications;
        if (backend_locked.test_and_set()) reentrant_lock = true;
        else backend_locked.clear();
        return 0;
    }
    if (message == WM_MOUSEWHEEL) {
        wheel_delta = static_cast<short>(HIWORD(wparam));
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

int main()
{
    HWND main = nullptr;
    HWND popup = nullptr;
    try {
        taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        WNDCLASSW type{};
        type.lpfnWndProc = backend_proc;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"pbFilerWindowMessageTest";
        check(RegisterClassW(&type) != 0, "window class registration failed");
        main = CreateWindowExW(0, type.lpszClassName, L"Window message test",
            WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, type.hInstance, nullptr);
        popup = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            type.lpszClassName, L"Popup test", WS_POPUP, 0, 0, 50, 50,
            main, nullptr, type.hInstance, nullptr);
        check(main && popup, "test window creation failed");
        SendMessageW(main, taskbar_created, 0, 0);
        check(reentrant_lock, "the unguarded backend did not reproduce lock re-entry");
        reentrant_lock = false;
        taskbar_notifications = 0;
        int speed = 200;
        {
            std::vector<bool> menu_mode_changes;
            pbfiler::platform::NativeWindowFilter main_filter(main, speed,
                [&](bool active) { menu_mode_changes.push_back(active); });
            pbfiler::platform::NativeWindowFilter popup_filter(popup, speed);
            check(main_filter.window() && popup_filter.window(), "subclass installation failed");
            SendMessageW(main, WM_ENTERMENULOOP, 0, 0);
            SendMessageW(main, WM_ENTERMENULOOP, 0, 0);
            check(main_filter.menu_loop_active(), "menu loop entry was not tracked");
            check(menu_mode_changes == std::vector<bool>{true},
                "duplicate menu loop entry notification was emitted");
            SendMessageW(main, WM_EXITMENULOOP, 0, 0);
            check(!main_filter.menu_loop_active(), "menu loop exit was not tracked");
            check(menu_mode_changes == std::vector<bool>({true, false}),
                "menu loop transition notifications were not paired");
            const std::vector<HWND> windows{main, popup};
            for (int cycle = 0; cycle < 10; ++cycle) {
                SendMessageW(main, taskbar_created, 0, 0);
                SendMessageW(popup, taskbar_created, 0, 0);
                SendMessageW(main, WM_SETTINGCHANGE, 0, 0);
                pbfiler::platform::NativeWindowFilter::recover_taskbar(windows);
                check(!reentrant_lock && taskbar_notifications == 0,
                    "taskbar recovery re-entered the locked backend");
            }
            SendMessageW(main, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
            check(wheel_delta == 240, "taskbar guard broke wheel scaling");
            speed = 100;
            SendMessageW(main, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
            check(wheel_delta == 120, "normal wheel speed changed");
            check(settings_notifications >= 11, "settings notifications were swallowed");
            DestroyWindow(popup);
            check(!popup_filter.window(), "destroyed popup retained a window handle");
            popup = nullptr;
        }
        taskbar_notifications = 0;
        SendMessageW(main, taskbar_created, 0, 0);
        check(taskbar_notifications == 1, "subclass was not removed on destruction");
        DestroyWindow(main);
        main = nullptr;
        std::cout << "Native taskbar recovery, menu tracking, settings, wheel, and popup lifecycle passed\n";
        return 0;
    } catch (const std::exception &error) {
        if (popup) DestroyWindow(popup);
        if (main) DestroyWindow(main);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
