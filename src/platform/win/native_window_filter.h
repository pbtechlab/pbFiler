#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <shobjidl.h>
#include "native_window_chrome.h"

#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

namespace pbfiler::platform {

// Keep native shell recovery outside winit's window-state mutex, and scale
// wheel input before the Slint backend handles it.
class NativeWindowFilter {
public:
    NativeWindowFilter(HWND window, const int &speed,
                       std::function<void(bool)> menu_mode_changed = {})
        : window_(window), speed_(speed), menu_mode_changed_(std::move(menu_mode_changed))
    {
        if (!SetWindowSubclass(window_, handle_message, reinterpret_cast<UINT_PTR>(this),
                               reinterpret_cast<DWORD_PTR>(this))) window_ = nullptr;
    }
    ~NativeWindowFilter()
    {
        if (window_) RemoveWindowSubclass(window_, handle_message,
                                          reinterpret_cast<UINT_PTR>(this));
    }
    NativeWindowFilter(const NativeWindowFilter &) = delete;
    NativeWindowFilter &operator=(const NativeWindowFilter &) = delete;
    HWND window() const { return window_; }
    bool menu_loop_active() const { return menu_loop_active_; }
    void set_chrome(std::optional<NativeChromeColors> colors)
    {
        if (window_) chrome_.set_colors(window_, colors);
    }

    static void recover_taskbar(const std::vector<HWND> &windows) noexcept
    {
        if (recovering_taskbar_ || !std::exchange(taskbar_refresh_pending_, false)) return;
        recovering_taskbar_ = true;
        const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ITaskbarList *taskbar = nullptr;
        if ((SUCCEEDED(initialized) || initialized == RPC_E_CHANGED_MODE)
            && SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr,
                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&taskbar)))) {
            if (SUCCEEDED(taskbar->HrInit())) {
                for (const auto window : windows) {
                    if (!IsWindow(window)) continue;
                    const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
                    const bool auxiliary = (style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))
                        || GetWindow(window, GW_OWNER) || !IsWindowVisible(window);
                    if (auxiliary) taskbar->DeleteTab(window);
                    else taskbar->AddTab(window);
                }
            }
            taskbar->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
        recovering_taskbar_ = false;
    }
private:
    static LRESULT CALLBACK handle_message(HWND window, UINT message, WPARAM wparam,
                                           LPARAM lparam, UINT_PTR id, DWORD_PTR data)
    {
        auto &self = *reinterpret_cast<NativeWindowFilter *>(data);
        if (self.chrome_.paint(window, message, lparam)) return 0;
        if (message == WM_NCPAINT || message == WM_NCACTIVATE) {
            const auto result = DefSubclassProc(window, message, wparam, lparam);
            self.chrome_.paint_separator(window);
            return result;
        }
        if (taskbar_created_ && message == taskbar_created_) {
            // winit 0.30 handles TaskbarCreated while holding its window-state
            // mutex. ITaskbarList may synchronously deliver more window messages
            // after Explorer reconnects, deadlocking that same mutex. Consume
            // this notification and restore all windows from the UI timer.
            // Ignore notifications pumped by our own COM calls to avoid a loop.
            if (!recovering_taskbar_) taskbar_refresh_pending_ = true;
            return DefWindowProcW(window, message, wparam, lparam);
        } else if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(window, handle_message, id);
            self.window_ = nullptr;
            self.menu_loop_active_ = false;
        } else if (message == WM_ENTERMENULOOP) {
            if (!self.menu_loop_active_) {
                self.menu_loop_active_ = true;
                if (self.menu_mode_changed_) self.menu_mode_changed_(true);
            }
        } else if (message == WM_EXITMENULOOP) {
            const auto result = DefSubclassProc(window, message, wparam, lparam);
            if (self.menu_loop_active_) {
                self.menu_loop_active_ = false;
                if (self.menu_mode_changed_) self.menu_mode_changed_(false);
            }
            return result;
        } else if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
            const int speed = std::clamp(self.speed_, 25, 400);
            auto &remainder = message == WM_MOUSEWHEEL ? self.vertical_remainder_
                                                       : self.horizontal_remainder_;
            if (speed == 100) {
                remainder = 0;
            } else {
                const int delta = static_cast<short>(HIWORD(wparam));
                const int scaled = delta * speed + remainder;
                const int amount = scaled / 100;
                remainder = scaled % 100;
                if (amount == 0) return 0;
                // Keep a wheel tick as one event so Flickable's animated target
                // receives the complete delta instead of replacing partial steps.
                return DefSubclassProc(window, message,
                    MAKEWPARAM(LOWORD(wparam), static_cast<short>(
                        std::clamp(amount, -32768, 32767))), lparam);
            }
        }
        return DefSubclassProc(window, message, wparam, lparam);
    }
    HWND window_ = nullptr;
    const int &speed_;
    int vertical_remainder_ = 0;
    int horizontal_remainder_ = 0;
    bool menu_loop_active_ = false;
    std::function<void(bool)> menu_mode_changed_;
    NativeWindowChrome chrome_;
    inline static const UINT taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
    inline static thread_local bool taskbar_refresh_pending_ = false;
    inline static thread_local bool recovering_taskbar_ = false;
};

} // namespace pbfiler::platform
