#include "ui/app_controller.h"

#include "app.h"
#include "core/i18n.h"
#include "core/fs_watcher.h"
#include "core/key_bindings.h"
#include "core/path.h"
#include "core/scan_worker.h"
#include "core/directory_size_worker.h"
#include "ui/lazy_rows.h"
#include "core/settings.h"
#include "core/update_apply.h"
#include "core/update_metadata.h"
#include "core/bookmark_exchange.h"
#include "core/latest_task_worker.h"
#include "core/bundled_icon_catalog.h"
#include "core/icon_library.h"
#include "core/theme.h"
#include "core/thumbnail_worker.h"
#include "core/file_icon_cache.h"
#include "model/pane_model.h"
#include "ops/file_ops.h"
#include "ops/grep_engine.h"
#include "ops/rename_engine.h"
#include "ops/search_engine.h"
#include "platform/file_drag_drop.h"
#include "platform/platform_actions.h"
#include "platform/thumbnail_provider.h"
#if defined(__APPLE__)
#include "platform/mac/application_events.h"
#include "platform/mac/finder_bridge.h"
#endif
#if defined(_WIN32)
#include "platform/win/shell_namespace.h"
#include "platform/win/default_filer.h"
#endif
#include "script/engine_lua.h"
#include "script/engine_python.h"
#include "script/engine_qjs.h"
#include "script/macro_registry.h"
#include "script/object_model.h"
#include "script/script_host.h"

#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellscalingapi.h>
#include "platform/win/native_window_filter.h"
#include "platform/win/shell_window.h"
#endif

namespace pbfiler {
namespace {

using Clock = std::chrono::steady_clock;

bool has_explicit_data_directory()
{
    const char *directory = std::getenv("PBFILER_DATA_DIR");
    return directory && *directory;
}

// Selection flags shared by command-line requests and native Shell views.
constexpr unsigned kSelectItem = 1;
constexpr unsigned kClearOtherItems = 4;
constexpr unsigned kRevealItem = 8;
constexpr unsigned kFocusItem = 16;
#if defined(_WIN32)
using platform::NativeWindowFilter;
static_assert(kSelectItem == SVSI_SELECT && kClearOtherItems == SVSI_DESELECTOTHERS
              && kRevealItem == SVSI_ENSUREVISIBLE && kFocusItem == SVSI_FOCUSED);
#endif

#if defined(_WIN32)
constexpr wchar_t kSingleInstancePipeName[] = L"\\\\.\\pipe\\pbFiler_SingleInstance";
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\pbFiler_SingleInstance_Mutex";

// Best-effort handoff to a running primary instance's pipe server. Returns
// false (caller becomes primary instead) if no server is listening.
bool forward_path_to_existing_instance(const std::string &path_utf8)
{
    for (int attempt = 0; attempt < 10; ++attempt) {
        HANDLE pipe = CreateFileW(kSingleInstancePipeName, GENERIC_WRITE, 0,
            nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            ULONG server_pid = 0;
            if (GetNamedPipeServerProcessId(pipe, &server_pid)) {
                // The newly launched process inherits foreground permission
                // from the launcher; transfer it before notifying the primary.
                AllowSetForegroundWindow(server_pid);
            }
            DWORD written = 0;
            WriteFile(pipe, path_utf8.data(), static_cast<DWORD>(path_utf8.size()),
                &written, nullptr);
            FlushFileBuffers(pipe);
            CloseHandle(pipe);
            return true;
        }
        if (GetLastError() != ERROR_PIPE_BUSY) {
            return false;
        }
        WaitNamedPipeW(kSingleInstancePipeName, 2000);
    }
    return false;
}


class BookmarkDragGhost {
public:
    BookmarkDragGhost() = default;
    BookmarkDragGhost(const BookmarkDragGhost &) = delete;
    BookmarkDragGhost &operator=(const BookmarkDragGhost &) = delete;
    ~BookmarkDragGhost() { reset(); }

    void style(slint::Color background, slint::Color border, slint::Color text,
               float font_size)
    {
        background_ = RGB(background.red(), background.green(), background.blue());
        border_ = RGB(border.red(), border.green(), border.blue());
        text_ = RGB(text.red(), text.green(), text.blue());
        font_size_ = std::max(13.0f, font_size);
    }

    void update(HWND owner, std::string_view utf8_title, int logical_width, int opacity,
                std::string_view action = {}, std::optional<POINT> position = std::nullopt)
    {
        if (!owner) return;
        if (!window_ && !create(owner)) return;
        title_ = widen(utf8_title);
        action_ = widen(action);
        POINT cursor{};
        if (position) cursor = *position;
        else if (!GetCursorPos(&cursor)) return;
        const auto dpi = GetDpiForWindow(owner);
        const auto scale = static_cast<double>(dpi ? dpi : 96u) / 96.0;
        scale_ = scale;
        highlight_ = false;
        filled_ = false;
        const int width = std::clamp(
            static_cast<int>(std::lround(std::max(72, logical_width) * scale)),
            static_cast<int>((action_.empty() ? 96 : 220) * scale),
            static_cast<int>((action_.empty() ? 260 : 380) * scale));
        const int height = static_cast<int>((std::max(30.0f, font_size_ + 12)
            + (action_.empty() ? 0 : font_size_ + 12)) * scale);
        const int gap_x = static_cast<int>(24 * scale);
        const int gap_y = static_cast<int>(18 * scale);
        int x = cursor.x + gap_x;
        int y = cursor.y + gap_y;
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor)) {
            // Flip across the pointer at screen edges rather than clamping
            // the ghost back over the drop location.
            if (x + width > monitor.rcWork.right) x = cursor.x - gap_x - width;
            if (y + height > monitor.rcWork.bottom) y = cursor.y - gap_y - height;
        }
        const auto alpha = static_cast<BYTE>(std::lround(std::clamp(opacity, 0, 100) * 2.55));
        SetLayeredWindowAttributes(window_, 0, alpha, LWA_ALPHA);
        InvalidateRect(window_, nullptr, FALSE);
        SetWindowPos(window_, HWND_TOPMOST, x, y, width, height,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        UpdateWindow(window_);
    }

    void update_highlight(HWND owner, float x, float y, float width, float height,
                          std::string_view group_title = {})
    {
        if (!owner || width <= 0 || height <= 0) { hide(); return; }
        if (!window_ && !create(owner)) return;
        POINT origin{};
        if (!ClientToScreen(owner, &origin)) return;
        const auto dpi = GetDpiForWindow(owner);
        scale_ = static_cast<double>(dpi ? dpi : 96u) / 96.0;
        highlight_ = true;
        title_ = widen(group_title);
        action_.clear();
        filled_ = !title_.empty();
        // A color-keyed interior keeps the destination's text and icon visible.
        SetLayeredWindowAttributes(window_, RGB(255, 0, 255), 255,
            filled_ ? LWA_ALPHA : LWA_COLORKEY);
        InvalidateRect(window_, nullptr, FALSE);
        SetWindowPos(window_, HWND_TOPMOST,
            origin.x + static_cast<int>(std::lround(x * scale_)),
            origin.y + static_cast<int>(std::lround(y * scale_)),
            std::max(1, static_cast<int>(std::lround(width * scale_))),
            std::max(1, static_cast<int>(std::lround(height * scale_))),
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        UpdateWindow(window_);
    }

    void hide()
    {
        if (window_) ShowWindow(window_, SW_HIDE);
    }

    bool visible() const { return window_ && IsWindowVisible(window_); }

private:
    static std::wstring widen(std::string_view value)
    {
        if (value.empty()) return {};
        const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            value.data(), static_cast<int>(value.size()), nullptr, 0);
        if (count <= 0) return L"";
        std::wstring result(static_cast<std::size_t>(count), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), count);
        return result;
    }

    static LRESULT CALLBACK window_proc(HWND window, UINT message,
                                        WPARAM wparam, LPARAM lparam)
    {
        auto *self = reinterpret_cast<BookmarkDragGhost *>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto *create = reinterpret_cast<CREATESTRUCTW *>(lparam);
            self = static_cast<BookmarkDragGhost *>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(self));
        }
        if (message == WM_NCHITTEST) return HTTRANSPARENT;
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message == WM_ERASEBKGND) return 1;
        if ((message == WM_PAINT || message == WM_PRINTCLIENT) && self) {
            PAINTSTRUCT paint{};
            HDC dc = message == WM_PRINTCLIENT ? reinterpret_cast<HDC>(wparam)
                : BeginPaint(window, &paint);
            RECT bounds{};
            GetClientRect(window, &bounds);
            auto background = CreateSolidBrush(self->highlight_ && !self->filled_
                ? RGB(255, 0, 255) : self->background_);
            auto border = CreatePen(PS_SOLID,
                std::max(1, static_cast<int>(std::lround(
                    (self->highlight_ ? 2.0 : 1.0) * self->scale_))), self->border_);
            auto old_brush = SelectObject(dc, background);
            auto old_pen = SelectObject(dc, border);
            if (self->highlight_) {
                FillRect(dc, &bounds, background);
                if (bounds.right <= static_cast<int>(4 * self->scale_)) {
                    auto mark = CreateSolidBrush(self->border_);
                    FillRect(dc, &bounds, mark);
                    DeleteObject(mark);
                } else {
                    Rectangle(dc, 0, 0, bounds.right, bounds.bottom);
                }
            } else {
                FillRect(dc, &bounds, background);
                RoundRect(dc, 0, 0, bounds.right, bounds.bottom, 8, 8);
            }
            SelectObject(dc, old_pen);
            SelectObject(dc, old_brush);
            DeleteObject(border);
            DeleteObject(background);
            bounds.left += 10;
            bounds.right -= 8;
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, self->text_);
            auto font = CreateFontW(-static_cast<int>(std::lround(self->font_size_ * self->scale_)),
                0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH, L"Segoe UI");
            auto old_font = SelectObject(dc, font);
            const RECT text_bounds = bounds;
            if (!self->action_.empty()) {
                const int icon_width = static_cast<int>(24 * self->scale_);
                const int icon_left = bounds.left;
                const int icon_top = static_cast<int>(10 * self->scale_);
                auto icon_pen = CreatePen(PS_SOLID,
                    std::max(1, static_cast<int>(std::lround(self->scale_))), self->text_);
                auto previous_pen = SelectObject(dc, icon_pen);
                auto previous_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
                Rectangle(dc, icon_left, icon_top,
                    icon_left + icon_width * 3 / 4, icon_top + icon_width * 3 / 5);
                Rectangle(dc, icon_left + icon_width / 4, icon_top + icon_width / 4,
                    icon_left + icon_width, icon_top + icon_width * 4 / 5);
                SelectObject(dc, previous_brush);
                SelectObject(dc, previous_pen);
                DeleteObject(icon_pen);
                bounds.left += static_cast<int>(32 * self->scale_);
                bounds.bottom = static_cast<int>((self->font_size_ + 12) * self->scale_);
            }
            if (!self->highlight_ || self->filled_)
            DrawTextW(dc, self->title_.c_str(), static_cast<int>(self->title_.size()),
                      &bounds, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            if (!self->action_.empty()) {
                bounds = text_bounds;
                bounds.top = static_cast<int>((self->font_size_ + 12) * self->scale_);
                DrawTextW(dc, self->action_.c_str(), static_cast<int>(self->action_.size()),
                    &bounds, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
            SelectObject(dc, old_font);
            DeleteObject(font);
            if (message == WM_PAINT) EndPaint(window, &paint);
            return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    bool create(HWND owner)
    {
        static const wchar_t class_name[] = L"pbFilerBookmarkDragGhost";
        static bool registered = [] {
            WNDCLASSEXW value{sizeof(WNDCLASSEXW)};
            value.lpfnWndProc = &BookmarkDragGhost::window_proc;
            value.hInstance = GetModuleHandleW(nullptr);
            value.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            value.lpszClassName = class_name;
            return RegisterClassExW(&value) != 0
                || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }();
        if (!registered) return false;
        window_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW
                | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            class_name, L"", WS_POPUP, 0, 0, 1, 1, owner, nullptr,
            GetModuleHandleW(nullptr), this);
        if (!window_) return false;
        SetLayeredWindowAttributes(window_, 0, 224, LWA_ALPHA);
        return true;
    }

    void reset()
    {
        if (window_) DestroyWindow(window_);
        window_ = nullptr;
    }

    HWND window_ = nullptr;
    std::wstring title_;
    std::wstring action_;
    COLORREF background_ = RGB(248, 250, 253);
    COLORREF border_ = RGB(24, 119, 242);
    COLORREF text_ = RGB(36, 40, 48);
    float font_size_ = 13;
    double scale_ = 1;
    bool highlight_ = false;
    bool filled_ = false;
};
#endif

struct LaunchOptions {
    bool qa_finder_bridge = false;
    std::string finder_bridge_test_endpoint;
    bool new_window = false;
    bool startup_trace = false;
    std::filesystem::path startup_trace_path;
    bool qa_settings = false;
    bool qa_macros = false;
    bool qa_file_manager = false;
    bool qa_update_dialog = false;
    bool qa_update_progress = false;
    bool qa_splash = false;
    std::filesystem::path screenshot;
    std::filesystem::path update_result;
    std::filesystem::path initial_path;
    std::filesystem::path selected_path;
};

// Rough glyph-advance estimate in units of the font's em size. Slint does not
// expose text measurement to C++, so tab widths are pre-sized here using a
// cheap UTF-8 width classifier: fullwidth/CJK glyphs are close to 1em wide,
// halfwidth Latin/digits/punctuation average closer to 0.55em. A single flat
// factor (tuned for Japanese titles) visibly overshoots plain ASCII titles,
// leaving dead space before the close button.
double estimate_text_width_em(const std::string &utf8)
{
    double units = 0.0;
    std::size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char lead = static_cast<unsigned char>(utf8[i]);
        std::uint32_t codepoint = 0;
        std::size_t length = 1;
        if ((lead & 0x80u) == 0x00u) {
            codepoint = lead;
            length = 1;
        } else if ((lead & 0xe0u) == 0xc0u && i + 1 < utf8.size()) {
            codepoint = (static_cast<std::uint32_t>(lead & 0x1fu) << 6)
                | (static_cast<unsigned char>(utf8[i + 1]) & 0x3fu);
            length = 2;
        } else if ((lead & 0xf0u) == 0xe0u && i + 2 < utf8.size()) {
            codepoint = (static_cast<std::uint32_t>(lead & 0x0fu) << 12)
                | (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3fu) << 6)
                | (static_cast<unsigned char>(utf8[i + 2]) & 0x3fu);
            length = 3;
        } else if ((lead & 0xf8u) == 0xf0u && i + 3 < utf8.size()) {
            codepoint = (static_cast<std::uint32_t>(lead & 0x07u) << 18)
                | (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3fu) << 12)
                | (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 2]) & 0x3fu) << 6)
                | (static_cast<unsigned char>(utf8[i + 3]) & 0x3fu);
            length = 4;
        } else {
            codepoint = lead;
            length = 1;
        }
        i += length;

        const bool wide =
            (codepoint >= 0x1100 && codepoint <= 0x115F) ||   // Hangul Jamo
            (codepoint >= 0x2E80 && codepoint <= 0xA4CF) ||   // CJK radicals..Yi
            (codepoint >= 0xAC00 && codepoint <= 0xD7A3) ||   // Hangul syllables
            (codepoint >= 0xF900 && codepoint <= 0xFAFF) ||   // CJK compat ideographs
            (codepoint >= 0xFF00 && codepoint <= 0xFF60) ||   // Fullwidth forms
            (codepoint >= 0xFFE0 && codepoint <= 0xFFE6) ||   // Fullwidth signs
            (codepoint >= 0x20000 && codepoint <= 0x3FFFD);   // CJK extension planes
        units += wide ? 1.0 : 0.55;
    }
    return units;
}

LaunchOptions parse_options(int argc, char **argv)
{
    LaunchOptions result;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--new-window") {
            result.new_window = true;
        } else if (argument == "--startup-trace") {
            result.startup_trace = true;
            result.startup_trace_path = "startup-trace.log";
        } else if (argument == "--startup-trace-file" && i + 1 < argc) {
            result.startup_trace = true;
            result.startup_trace_path = path::from_utf8(argv[++i]);
        } else if (argument == "--qa-finder-bridge") {
            result.qa_finder_bridge = true;
        } else if (argument == "--finder-bridge-test-endpoint" && i + 1 < argc) {
            result.finder_bridge_test_endpoint = argv[++i];
        } else if (argument == "--qa-settings") {
            result.qa_settings = true;
        } else if (argument == "--qa-file-manager") {
            result.qa_file_manager = true;
        } else if (argument == "--qa-macros") {
            result.qa_macros = true;
        } else if (argument == "--qa-update-dialog") {
            result.qa_update_dialog = true;
        } else if (argument == "--qa-update-progress") {
            result.qa_update_progress = true;
        } else if (argument == "--qa-splash") {
            result.qa_splash = true;
        } else if (argument == "--update-result" && i + 1 < argc) {
            result.update_result = path::normalize(path::from_utf8(argv[++i]));
        } else if ((argument == "--shot" || argument == "--screenshot") && i + 1 < argc) {
            result.screenshot = path::from_utf8(argv[++i]);
        } else if ((argument == "--select" || argument == "/select" || argument == "/select,") && i + 1 < argc) {
            result.selected_path = path::normalize(path::from_utf8(argv[++i]));
        } else if (argument.starts_with("/select,") && argument.size() > 8) {
            result.selected_path = path::normalize(path::from_utf8(argument.substr(8)));
        } else if (!argument.starts_with("--") && result.initial_path.empty()) {
            result.initial_path = path::normalize(path::from_utf8(argument));
        }
    }
    if (!result.selected_path.empty()) result.initial_path = result.selected_path.parent_path();
    return result;
}

bool is_browsable_directory(const std::filesystem::path &value)
{
#if defined(_WIN32)
    if (path::is_shell_namespace(value)) return platform::shell_namespace_is_folder(value);
#endif
    if (path::is_unc_server_root(value)) {
        return true;
    }
    std::error_code error;
    return std::filesystem::is_directory(path::for_io(value), error) && !error
        && !platform::is_file_package(value);
}

class StartupTrace {
public:
    explicit StartupTrace(bool enabled, std::filesystem::path output = {})
        : enabled_(enabled), started_(Clock::now())
    {
        if (enabled_ && !output.empty()) {
            output_ = std::make_shared<std::ofstream>(output,
                std::ios::binary | std::ios::trunc);
        }
    }

    void mark(const char *name) const
    {
        if (!enabled_) {
            return;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now() - started_).count() / 1000.0;
        std::fprintf(stderr, "[startup] %-24s %8.3f ms\n", name, elapsed);
        std::fflush(stderr);
        if (output_ && *output_) {
            *output_ << "[startup] " << name << ' ' << elapsed << " ms\n";
            output_->flush();
        }
    }

private:
    bool enabled_;
    Clock::time_point started_;
    std::shared_ptr<std::ofstream> output_;
};

slint::Color parse_color(std::string value)
{
    if ((value.size() != 7 && value.size() != 9) || value.front() != '#'
        || !std::all_of(value.begin() + 1, value.end(), [](unsigned char ch) {
               return std::isxdigit(ch) != 0;
           })) {
        return slint::Color::from_argb_uint8(255, 255, 0, 255);
    }
    auto byte = [&](std::size_t at) {
        return static_cast<std::uint8_t>(std::stoul(value.substr(at, 2), nullptr, 16));
    };
    const auto alpha = value.size() == 9 ? byte(7) : static_cast<std::uint8_t>(255);
    return slint::Color::from_argb_uint8(alpha, byte(1), byte(3), byte(5));
}

slint::Color theme_color(const ThemeData &theme, const char *key,
                         const char *fallback = "#FF00FF")
{
    if (const auto found = theme.colors.find(key); found != theme.colors.end()) {
        return parse_color(found->second);
    }
    return parse_color(fallback);
}

slint::Color theme_color(const ThemeData &theme, const char *key, slint::Color fallback)
{
    const auto found = theme.colors.find(key);
    return found == theme.colors.end() ? fallback : parse_color(found->second);
}

double theme_metric(const ThemeData &theme, const char *key, double fallback)
{
    if (const auto found = theme.metrics.find(key); found != theme.metrics.end()) {
        return found->second;
    }
    return fallback;
}

using SlintDragAction = slint::cbindgen_private::DragAction;

platform::FileDragEffect file_drag_effect(SlintDragAction action) noexcept
{
    switch (action) {
    case SlintDragAction::Copy: return platform::FileDragEffect::Copy;
    case SlintDragAction::Move: return platform::FileDragEffect::Move;
    case SlintDragAction::Link: return platform::FileDragEffect::Link;
    default: return platform::FileDragEffect::None;
    }
}

SlintDragAction slint_drag_action(platform::FileDragEffect effect) noexcept
{
    if (platform::has_file_drag_effect(effect, platform::FileDragEffect::Copy)) {
        return SlintDragAction::Copy;
    }
    if (platform::has_file_drag_effect(effect, platform::FileDragEffect::Move)) {
        return SlintDragAction::Move;
    }
    if (platform::has_file_drag_effect(effect, platform::FileDragEffect::Link)) {
        return SlintDragAction::Link;
    }
    return SlintDragAction::None;
}

bool write_bmp(const std::filesystem::path &target,
               const slint::SharedPixelBuffer<slint::Rgba8Pixel> &buffer)
{
    const int width = static_cast<int>(buffer.width());
    const int height = static_cast<int>(buffer.height());
    const int row_bytes = (width * 3 + 3) & ~3;
    const int data_size = row_bytes * height;
    unsigned char header[54] = {'B', 'M'};
    auto put32 = [&](int offset, unsigned value) {
        header[offset] = value & 0xff;
        header[offset + 1] = (value >> 8) & 0xff;
        header[offset + 2] = (value >> 16) & 0xff;
        header[offset + 3] = (value >> 24) & 0xff;
    };
    put32(2, static_cast<unsigned>(54 + data_size));
    put32(10, 54);
    put32(14, 40);
    put32(18, static_cast<unsigned>(width));
    put32(22, static_cast<unsigned>(height));
    header[26] = 1;
    header[28] = 24;
    put32(34, static_cast<unsigned>(data_size));
    std::ofstream output(target, std::ios::binary);
    if (!output) {
        return false;
    }
    output.write(reinterpret_cast<char *>(header), sizeof(header));
    std::vector<unsigned char> row(static_cast<std::size_t>(row_bytes), 0);
    const auto *pixels = buffer.begin();
    for (int y = height - 1; y >= 0; --y) {
        for (int x = 0; x < width; ++x) {
            const auto &pixel = pixels[static_cast<std::size_t>(y) * width + x];
            row[static_cast<std::size_t>(x) * 3] = pixel.b;
            row[static_cast<std::size_t>(x) * 3 + 1] = pixel.g;
            row[static_cast<std::size_t>(x) * 3 + 2] = pixel.r;
        }
        output.write(reinterpret_cast<const char *>(row.data()), row_bytes);
    }
    return static_cast<bool>(output);
}

bool key_is(const std::string &value, std::u8string_view code)
{
    return value.size() == code.size()
        && std::equal(value.begin(), value.end(),
            reinterpret_cast<const char *>(code.data()));
}

std::string stable_key_name(const std::string &value)
{
    using namespace slint::platform::key_codes;
    if (key_is(value, UpArrow)) return "Up";
    if (key_is(value, DownArrow)) return "Down";
    if (key_is(value, LeftArrow)) return "Left";
    if (key_is(value, RightArrow)) return "Right";
    if (key_is(value, Home)) return "Home";
    if (key_is(value, End)) return "End";
    if (key_is(value, Return) || value == "\r" || value == "\n") return "Enter";
    if (key_is(value, Backspace)) return "Backspace";
    if (key_is(value, Delete)) return "Delete";
    if (key_is(value, Menu)) return "Menu";
    if (key_is(value, slint::platform::key_codes::Escape)) return "Escape";
    if (key_is(value, Tab)) return "Tab";
    if (value == " ") return "Space";
#define PBFILER_FUNCTION_KEY(name) if (key_is(value, name)) return #name;
    PBFILER_FUNCTION_KEY(F1) PBFILER_FUNCTION_KEY(F2) PBFILER_FUNCTION_KEY(F3)
    PBFILER_FUNCTION_KEY(F4) PBFILER_FUNCTION_KEY(F5) PBFILER_FUNCTION_KEY(F6)
    PBFILER_FUNCTION_KEY(F7) PBFILER_FUNCTION_KEY(F8) PBFILER_FUNCTION_KEY(F9)
    PBFILER_FUNCTION_KEY(F10) PBFILER_FUNCTION_KEY(F11) PBFILER_FUNCTION_KEY(F12)
    PBFILER_FUNCTION_KEY(F13) PBFILER_FUNCTION_KEY(F14) PBFILER_FUNCTION_KEY(F15)
    PBFILER_FUNCTION_KEY(F16) PBFILER_FUNCTION_KEY(F17) PBFILER_FUNCTION_KEY(F18)
    PBFILER_FUNCTION_KEY(F19) PBFILER_FUNCTION_KEY(F20) PBFILER_FUNCTION_KEY(F21)
    PBFILER_FUNCTION_KEY(F22) PBFILER_FUNCTION_KEY(F23) PBFILER_FUNCTION_KEY(F24)
#undef PBFILER_FUNCTION_KEY
    if (value.size() == 1 && static_cast<unsigned char>(value.front()) >= 0x21
        && static_cast<unsigned char>(value.front()) <= 0x7E) {
        return std::string(1, static_cast<char>(std::toupper(
            static_cast<unsigned char>(value.front()))));
    }
    return {};
}

struct PendingOperation {
    std::function<platform::OperationResult(std::stop_token)> run;
    std::function<void(platform::OperationResult)> complete;
};

struct TransferJob {
    std::string title;
    bool cancellable = true;
    bool native_progress = false;
    Clock::time_point started = Clock::now();
    std::mutex mutex;
    platform::OperationProgress progress{};
    bool has_progress = false;
    // Destroy/join the worker before its progress state and mutex.
    std::jthread worker;
};

struct ScriptPromptState {
    void finish(bool was_accepted, std::string response = {})
    {
        {
            std::lock_guard lock(mutex);
            if (done) return;
            done = true;
            accepted = was_accepted;
            value = std::move(response);
        }
        ready.notify_all();
    }

    std::mutex mutex;
    std::condition_variable_any ready;
    bool done = false;
    bool accepted = false;
    std::string value;
};

class Controller;

// The language bindings all share this one adapter. It owns no UI object and
// therefore cannot accidentally touch Slint from an operation thread; every
// stateful call is marshalled through Controller::invoke_ui().
class ApplicationServices final : public script::AppObject,
                                  public script::PaneObject,
                                  public script::TabObject,
                                  public script::FileListObject,
                                  public script::FsObject,
                                  public script::UIObject,
                                  public script::ConfigObject,
                                  public script::EventObject {
public:
    explicit ApplicationServices(Controller &controller) noexcept;

    std::string version() const override;
    script::ActionResult execute_command(
        std::string_view command, const script::ValueObject &arguments,
        const script::ExecutionControl &control) override;
    void request_exit() override;

    std::vector<script::ObjectId> ids() const override;
    std::optional<script::ObjectId> focused() const override;
    script::ActionResult create(std::optional<script::ObjectId> split_from,
                                script::PaneSplit split) override;
    script::ActionResult close(script::ObjectId pane) override;
    script::ActionResult focus(script::ObjectId pane) override;

    std::vector<script::ObjectId> ids(script::ObjectId pane) const override;
    std::optional<script::ObjectId> active(script::ObjectId pane) const override;
    script::ActionResult open(script::ObjectId pane, std::string_view path,
                              bool activate) override;
    script::ActionResult activate(script::ObjectId tab) override;
    script::ActionResult move(script::ObjectId tab,
                              script::ObjectId destination_pane,
                              std::size_t destination_index) override;
    std::optional<std::string> path(script::ObjectId tab) const override;
    script::ActionResult navigate(script::ObjectId tab,
                                  std::string_view path) override;

    std::vector<script::FileRecord> entries(script::ObjectId tab) const override;
    std::vector<std::string> selected_paths(script::ObjectId tab) const override;
    script::ActionResult select(script::ObjectId tab,
                                const std::vector<std::string> &paths,
                                bool replace) override;
    script::SortSpec sort(script::ObjectId tab) const override;
    script::ActionResult set_sort(script::ObjectId tab,
                                  const script::SortSpec &sort) override;
    std::string filter(script::ObjectId tab) const override;
    script::ActionResult set_filter(script::ObjectId tab,
                                    std::string_view filter) override;
    script::ActionResult add_custom_column(
        const script::CustomColumn &column) override;
    script::ActionResult set_custom_column_values(
        script::ObjectId tab, std::string_view column,
        const std::map<std::string, script::Value, std::less<>> &values) override;

    bool exists(std::string_view path) const override;
    std::optional<script::FileRecord> stat(std::string_view path) const override;
    script::ActionResult copy(
        const std::vector<std::string> &sources, std::string_view destination,
        const script::ValueObject &options, const script::ProgressCallback &progress,
        const script::ExecutionControl &control) override;
    script::ActionResult move(
        const std::vector<std::string> &sources, std::string_view destination,
        const script::ValueObject &options, const script::ProgressCallback &progress,
        const script::ExecutionControl &control) override;
    script::ActionResult remove(
        const std::vector<std::string> &paths, const script::ValueObject &options,
        const script::ProgressCallback &progress,
        const script::ExecutionControl &control) override;
    script::ActionResult create_directory(std::string_view path) override;
    script::ActionResult write_text(std::string_view path,
                                    std::string_view utf8,
                                    bool overwrite) override;
    script::ActionResult set_attributes(
        std::string_view path, const script::ValueObject &attributes) override;

    void message(std::string_view title, std::string_view text) override;
    std::optional<std::string> input(std::string_view title,
                                     std::string_view prompt,
                                     std::string_view initial) override;
    std::optional<std::size_t> choose(
        std::string_view title, const std::vector<std::string> &items,
        std::optional<std::size_t> initial) override;
    script::ObjectId begin_progress(std::string_view title,
                                    bool cancellable) override;
    bool update_progress(script::ObjectId progress,
                         const script::FsProgress &value) override;
    void end_progress(script::ObjectId progress) override;
    void set_status(std::string_view text) override;
    void toast(std::string_view text) override;

    script::Value get(std::string_view key) const override;
    script::ActionResult set(std::string_view key, script::Value value) override;
    script::ActionResult erase(std::string_view key) override;
    script::ActionResult save() override;
    std::string active_theme() const override;
    script::ActionResult set_active_theme(std::string_view id) override;

    script::ObjectId subscribe(script::EventKind kind,
                               script::EventCallback callback) override;
    void unsubscribe(script::ObjectId subscription) override;
    void emit(script::EventPayload payload);

private:
    script::ActionResult transfer(
        const std::vector<std::string> &sources, std::string_view destination,
        platform::ClipboardAction action, const script::ValueObject &options,
        const script::ProgressCallback &progress,
        const script::ExecutionControl &control);

    Controller &controller_;
    std::atomic<script::ObjectId> next_progress_{1};
    std::atomic<script::ObjectId> active_progress_{0};
    mutable std::mutex event_mutex_;
    script::ObjectId next_subscription_ = 1;
    std::map<script::ObjectId,
             std::pair<script::EventKind, script::EventCallback>> subscriptions_;
};

class Controller {
public:
    Controller(LaunchOptions options, StartupTrace trace)
        : options_(std::move(options)),
          trace_(std::move(trace)),
          executable_directory_(platform::executable_path().parent_path()),
          resource_directory_(platform::resource_directory()),
          user_directory_(platform::user_data_directory()),
#if defined(__APPLE__)
          settings_store_(user_directory_, user_directory_),
#else
          settings_store_(has_explicit_data_directory()
                              ? user_directory_ : executable_directory_,
                          user_directory_),
#endif
          theme_loader_({resource_directory_ / "themes", user_directory_ / "themes"}),
          i18n_({resource_directory_ / "lang", user_directory_ / "lang"}),
          panes_{PaneModel(0), PaneModel(1), PaneModel(2), PaneModel(3)}
    {
        trace_.mark("controller constructed");
        std::string warning;
        settings_ = settings_store_.load(warning);
        directory_sizes_enabled_ = directory_size_column_visible();
        saved_settings_ = settings_;
        key_bindings_.apply_overrides(settings_.key_bindings);
        trace_.mark("settings loaded");
#if defined(_WIN32)
        if (settings_.single_instance && !options_.new_window) {
            single_instance_mutex_ = CreateMutexW(nullptr, TRUE, kSingleInstanceMutexName);
            single_instance_is_primary_ = single_instance_mutex_
                && GetLastError() != ERROR_ALREADY_EXISTS;
            if (!single_instance_is_primary_) {
                const std::string forward_path = !options_.initial_path.empty()
                    ? path::to_utf8(options_.initial_path) : std::string();
                const auto message = !options_.update_result.empty()
                    ? "pbFiler:update-result:1\n" + path::to_utf8(options_.update_result)
                    : options_.selected_path.empty() ? forward_path
                    : "pbFiler:open:1\n" + nlohmann::json{
                        {"folder", forward_path}, {"select", path::to_utf8(options_.selected_path)}}.dump();
                forward_path_to_existing_instance(message);
                single_instance_should_exit_ = true;
                return;
            }
            start_single_instance_server();
        }
#elif defined(__APPLE__)
        if (settings_.single_instance && !options_.new_window) {
            std::vector<std::filesystem::path> paths;
            if (!options_.selected_path.empty()) paths.push_back(options_.selected_path);
            else if (!options_.initial_path.empty()) paths.push_back(options_.initial_path);
            if (platform::forward_to_running_application(paths)) {
                single_instance_should_exit_ = true;
                return;
            }
        }
#endif
        if (options_.new_window) {
            settings_.panes.clear();
            settings_.pane_count = 1;
        }
        std::string language_error;
        i18n_.load(settings_.language, language_error);
        settings_.language = i18n_.language();
        trace_.mark("language loaded");
        load_theme();
#if defined(_WIN32)
        platform::apply_native_window_theme(nullptr,
                                            current_theme_.appearance == "dark");
#endif
        configure_renderer(settings_.renderer);
        settings_warning_ = std::move(warning);
    }

    ~Controller()
    {
        file_error_alive_->store(false);
        file_error_worker_.reset();
        directory_size_timer_.stop();
        directory_size_worker_.reset();
#if defined(__APPLE__)
        finder_bridge_alive_->store(false);
        finder_bridge_timer_.stop();
        finder_open_server_.reset();
        finder_service_worker_.reset();
        for (auto &pending : pending_finder_opens_) pending.completion(false);
        pending_finder_opens_.clear();
        platform::set_open_paths_handler({});
#endif
        native_drop_timer_.stop();
        modifier_timer_.stop();
        native_drop_targets_.clear();
        { std::lock_guard lock(*bookmark_async_dispatch_mutex_); bookmark_async_alive_->store(false); }
        update_check_worker_.reset();
        bookmark_import_worker_.reset();
        bookmark_metadata_worker_.reset();
        drive_metadata_worker_.reset();
        for (auto &worker : sidebar_workers_) worker.reset();
        for (auto &worker : navigation_workers_) worker.reset();
        folder_icon_update_timer_.stop();
        folder_icon_worker_.reset();
        file_type_icon_worker_.reset();
        icon_download_stop_.request_stop();
        icon_download_worker_.reset();
        cancel_script_prompt();
        ui_available_.store(false, std::memory_order_release);
        if (script_host_) {
            script_host_->cancel_all();
        }
        operation_stop_source_.request_stop();
        transfer_timer_.stop();
        for (auto &[id, job] : transfer_jobs_) job->worker.request_stop();
        transfer_jobs_.clear();
        operation_thread_.request_stop();
        operation_ready_.notify_all();
        if (operation_thread_.joinable()) {
            operation_thread_.join();
        }
        for (auto &scanner : scanners_) {
            scanner.cancel();
        }
        for (auto &search : searches_) {
            search.cancel();
        }
        for (auto &grep : greps_) {
            grep.cancel();
        }
        for (auto &history : parked_watches_) history.clear();
        for (auto &watcher : watchers_) watcher.reset();
        thumbnail_worker_.reset();
#if defined(_WIN32)
        default_filer_refresh_timer_.stop();
        default_filer_status_worker_.reset();
        shell_window_timer_.stop();
        for (auto &worker : shell_location_workers_) worker.reset();
        for (auto &window : shell_windows_) {
            if (window) window->detach();
            window.Reset();
        }
        single_instance_server_.request_stop();
        if (single_instance_server_.joinable()) {
            // ConnectNamedPipe() does not observe stop_token by itself; the
            // stop_callback below wakes it by connecting to our own pipe.
            single_instance_server_.join();
        }
        if (single_instance_mutex_) {
            CloseHandle(single_instance_mutex_);
        }
#endif
    }

#if defined(_WIN32)
    void refresh_default_filer_status()
    {
        if (default_filer_change_pending_) return;
        if (!default_filer_status_worker_)
            default_filer_status_worker_ = std::make_unique<LatestTaskWorker>();
        const auto status = default_filer_status_;
        const auto generation = default_filer_status_generation_;
        const auto request = generation->fetch_add(1, std::memory_order_acq_rel) + 1;
        default_filer_status_worker_->submit([status, generation, request](std::stop_token stop) {
            if (stop.stop_requested()) return;
            const bool enabled = platform::is_default_filer();
            if (!stop.stop_requested()
                && generation->load(std::memory_order_acquire) == request)
                status->store(enabled, std::memory_order_release);
        });
    }

    void synchronize_shell_windows()
    {
        const auto hwnd = app_ ? static_cast<HWND>((*app_)->window().win32_hwnd()) : nullptr;
        if (!hwnd) return;
        const bool enabled = default_filer_status_->load(std::memory_order_acquire);
        for (int pane = 0; pane < 4; ++pane) {
            const auto *tab = pane < settings_.pane_count ? active_tab(pane) : nullptr;
            const bool eligible = enabled && tab && !tab->search_mode
                && !path::is_shell_namespace(tab->directory);
            if (!eligible || shell_window_tab_ids_[pane] != tab->id
                || shell_window_folders_[pane] != tab->directory) {
                if (shell_windows_[pane]) shell_windows_[pane]->detach();
                shell_windows_[pane].Reset();
                shell_window_tab_ids_[pane] = 0;
                shell_location_requests_[pane].clear();
                ++shell_location_generations_[pane];
                if (shell_location_workers_[pane]) shell_location_workers_[pane]->cancel();
            }
            if (!eligible) continue;
            if (!shell_windows_[pane]) {
                const auto id = tab->id;
                const auto folder = tab->directory;
                const auto alive = bookmark_async_alive_;
                shell_windows_[pane].Attach(new platform::ShellWindow(hwnd,
                    [this, alive, pane, id, folder](std::filesystem::path item, UINT flags) {
                        // COM can re-enter while the native backend is locked.
                        // Apply the request only after returning to the UI loop.
                        slint::invoke_from_event_loop([this, alive, pane, id, folder,
                                                       item = std::move(item), flags] {
                            if (alive->load()) request_shell_selection(pane, id, folder, item, flags);
                        });
                    }));
                shell_window_tab_ids_[pane] = id;
                shell_window_folders_[pane] = folder;
            }
            if (shell_location_requests_[pane] == tab->directory) continue;
            shell_location_requests_[pane] = tab->directory;
            const auto folder = tab->directory;
            const auto id = tab->id;
            const auto generation = ++shell_location_generations_[pane];
            const auto alive = bookmark_async_alive_;
            const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
            if (!shell_location_workers_[pane]) shell_location_workers_[pane] = std::make_unique<LatestTaskWorker>(2);
            shell_location_workers_[pane]->submit([this, pane, folder, id, generation, alive, dispatch_mutex](std::stop_token stop) {
                if (stop.stop_requested() || !alive->load()) return;
                struct Apartment {
                    HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                    ~Apartment() { if (SUCCEEDED(status)) CoUninitialize(); }
                } apartment;
                const auto pidl = ILCreateFromPathW(folder.c_str());
                std::vector<unsigned char> location;
                if (pidl) {
                    const auto *bytes = reinterpret_cast<const unsigned char *>(pidl);
                    location.assign(bytes, bytes + ILGetSize(pidl));
                    CoTaskMemFree(pidl);
                }
                if (stop.stop_requested() || !alive->load() || location.empty()) return;
                std::lock_guard lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, pane, folder, id, generation, alive, location = std::move(location)] {
                    if (!alive->load() || shell_location_generations_[pane] != generation) return;
                    const auto *current = active_tab(pane);
                    if (!current || current->id != id || current->directory != folder || !shell_windows_[pane]) return;
                    shell_windows_[pane]->update(folder, reinterpret_cast<PCIDLIST_ABSOLUTE>(location.data()));
                });
            });
        }
    }
#endif

    void request_shell_selection(int pane, std::uint64_t id,
                                 const std::filesystem::path &folder,
                                 const std::filesystem::path &item, unsigned flags)
    {
        if (!valid_pane(pane) || pane >= settings_.pane_count) return;
        auto &tabs = panes_[pane].tabs();
        const auto it = std::find_if(tabs.begin(), tabs.end(), [id, &folder](const auto &tab) {
            return tab.id == id && !tab.search_mode && path::equivalent_lexical(tab.directory, folder);
        });
        if (it == tabs.end()) return;
        // Folder association arguments and saved tabs may retain a trailing
        // separator; a selected file's parent_path() usually has none.
        if (!item.empty() && !path::equivalent_lexical(item.parent_path() / "", folder / "")) return;
        cancel_pending_inline_rename();
        const auto index = static_cast<std::size_t>(it - tabs.begin());
        if (panes_[pane].active_index() != index) activate_tab(pane, static_cast<int>(index));
        active_pane_ = pane;
        auto &pending = pending_shell_selections_[pane];
        if (pending.tab_id != id || pending.folder != folder) pending.items.clear();
        pending.tab_id = id;
        pending.folder = folder;
        pending.items.emplace_back(item, flags);
        apply_shell_selection(pane);
    }

    void apply_shell_selection(int pane)
    {
        auto *tab = active_tab(pane);
        auto &pending = pending_shell_selections_[pane];
        if (!tab || tab->id != pending.tab_id || tab->directory != pending.folder) {
            pending.items.clear(); return;
        }
        if (tab->loading || pending.items.empty()) return;
        const auto items = std::exchange(pending.items, {});
        bool reveal = false;
        for (const auto &[item, flags] : items) {
            if (flags & kClearOtherItems) tab->files.clear_selection();
            if (item.empty()) continue;
            // An external reveal must also work when an incremental filter
            // would otherwise hide the requested file.
            if (!tab->filter.empty()) { tab->filter.clear(); tab->files.set_filter(""); }
            for (std::size_t row = 0; row < tab->files.visible_count(); ++row) {
                if (!path::equivalent_lexical(tab->files.visible_entry(row)->path, item)) continue;
                if (tab->files.is_selected(row) != bool(flags & kSelectItem)) tab->files.toggle_selection(row);
                if (flags & kFocusItem) tab->files.set_focus_row(static_cast<int>(row));
                if (flags & (kRevealItem | kFocusItem | kSelectItem)) reveal = true;
                break;
            }
        }
        if (reveal) ++file_reveal_tokens_[pane];
        update_pane_view(pane);
        push_shell_state();
    }

#if defined(_WIN32)
    void start_single_instance_server()
    {
        single_instance_server_ = std::jthread([this](std::stop_token stop) {
            std::stop_callback wake(stop, [] {
                HANDLE wake_pipe = CreateFileW(kSingleInstancePipeName, GENERIC_WRITE,
                    0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (wake_pipe != INVALID_HANDLE_VALUE) {
                    CloseHandle(wake_pipe);
                }
            });
            while (!stop.stop_requested()) {
                HANDLE pipe = CreateNamedPipeW(kSingleInstancePipeName,
                    PIPE_ACCESS_INBOUND,
                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                    PIPE_UNLIMITED_INSTANCES, 0, 4096, 0, nullptr);
                if (pipe == INVALID_HANDLE_VALUE) {
                    return;
                }
                const bool connected = ConnectNamedPipe(pipe, nullptr)
                    ? true : (GetLastError() == ERROR_PIPE_CONNECTED);
                if (connected && !stop.stop_requested()) {
                    std::string received;
                    char buffer[4096];
                    DWORD read_bytes = 0;
                    while (ReadFile(pipe, buffer, sizeof(buffer), &read_bytes, nullptr)
                            && read_bytes > 0) {
                        received.append(buffer, read_bytes);
                    }
                    slint::invoke_from_event_loop([this, received] {
                        handle_single_instance_forward(received);
                    });
                }
                DisconnectNamedPipe(pipe);
                CloseHandle(pipe);
            }
        });
    }

    void handle_single_instance_forward(const std::string &path_utf8)
    {
        if (!ui_available_.load(std::memory_order_acquire)) {
            return;
        }
        constexpr std::string_view update_prefix = "pbFiler:update-result:1\n";
        if (path_utf8.starts_with(update_prefix)) {
            load_update_result(path::from_utf8(path_utf8.substr(update_prefix.size())));
            show_pending_update_result();
            return;
        }
        std::filesystem::path selected;
        std::string folder_utf8 = path_utf8;
        constexpr std::string_view prefix = "pbFiler:open:1\n";
        if (path_utf8.starts_with(prefix)) {
            const auto request = nlohmann::json::parse(path_utf8.substr(prefix.size()), nullptr, false);
            if (!request.is_object() || !request.contains("folder") || !request["folder"].is_string()
                || !request.contains("select") || !request["select"].is_string()) return;
            folder_utf8 = request["folder"].get<std::string>();
            selected = path::normalize(path::from_utf8(request["select"].get<std::string>()));
        }
        auto directory = !folder_utf8.empty()
            ? path::from_utf8(folder_utf8) : platform::home_directory();
        if (directory.empty()) directory = platform::home_directory();
        const int pane = valid_pane(active_pane_) ? active_pane_ : 0;
        if (!reuse_folder_tab(pane, directory)) {
            if (panes_[pane].full()) {
                show_toast(i18n_.text("tab.limit"));
            } else {
                panes_[pane].new_tab(directory);
                scan_active_tab(pane);
                update_pane_view(pane);
                push_shell_state();
            }
        }
        if (!selected.empty()) {
            if (const auto *tab = active_tab(active_pane_))
                request_shell_selection(active_pane_, tab->id, tab->directory, selected,
                    SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED | SVSI_ENSUREVISIBLE);
        }
        if (app_) {
            const auto hwnd = static_cast<HWND>((*app_)->window().win32_hwnd());
            if (hwnd) {
                if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                else if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
                auto target = GetLastActivePopup(hwnd);
                if (!target || !IsWindowVisible(target)) target = hwnd;
                SetForegroundWindow(target);
                SetActiveWindow(target);
            }
        }
    }
#endif

    bool should_show_startup_splash() const
    {
        const bool qa = options_.qa_settings || options_.qa_macros
            || options_.qa_file_manager || options_.qa_finder_bridge
            || options_.qa_update_dialog || options_.qa_update_progress
            || (!options_.screenshot.empty() && !options_.qa_splash);
        return (settings_.show_splash_screen || options_.qa_splash) && !qa;
    }

    void initialize_startup_stage(int stage)
    {
        switch (stage) {
        case 0:
            update::cleanup_update_work(user_directory_ / "updates");
            if (!options_.update_result.empty()) load_update_result(options_.update_result);
#if defined(_WIN32)
            {
                // Extend an existing pbFiler association on upgrade. Leave a
                // user who selected Explorer or another manager in control.
                const auto exe = platform::executable_path().wstring();
                const bool is_default = platform::is_default_filer();
                default_filer_status_->store(is_default, std::memory_order_release);
                if (platform::default_filer::filesystem_registered(HKEY_CLASSES_ROOT, exe)
                    && !is_default) {
                    platform::set_default_filer(true,
                        [this](bool success, std::string error) {
                            default_filer_status_generation_->fetch_add(
                                1, std::memory_order_acq_rel);
                            if (success) {
                                default_filer_status_->store(true, std::memory_order_release);
                            } else {
                                show_toast(std::move(error));
                            }
                        });
                }
            }
#endif
            break;
        case 1:
            initialize_models();
            break;
        case 2:
            initialize_shell_icons();
            trace_.mark("shell folder icon loaded");
            break;
        case 3:
            initialize_scripting();
            break;
        case 4:
            initialize_window();
            break;
        case 5:
            refresh_drive_bar();
            trace_.mark("shell icon requests queued");
            request_bookmark_metadata();
            if (!settings_warning_.empty()) show_toast(i18n_.text(settings_warning_));
            start_operation_worker();
            break;
        default:
            throw std::logic_error("invalid startup stage");
        }
    }

    void initialize_application()
    {
        for (int stage = 0; stage < 6; ++stage) initialize_startup_stage(stage);
    }

    std::string startup_remaining_text(float progress) const
    {
        if (progress >= 0.92f) return i18n_.text("startup.remaining_soon");
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - startup_started_).count();
        const double fraction = std::max(0.08, static_cast<double>(progress));
        const double observed_remaining = elapsed * (1.0 - fraction) / fraction;
        const double baseline_remaining = 1800.0 * (1.0 - fraction);
        const int seconds = std::clamp(static_cast<int>(std::ceil(
            std::max(observed_remaining, baseline_remaining) / 1000.0)), 1, 99);
        return i18n_.format("startup.remaining", {std::to_string(seconds)});
    }

    void update_startup_splash(const char *status_key, const char *detail_key,
                               float progress)
    {
        if (!splash_) return;
        (*splash_)->set_status_text(slint::SharedString(i18n_.text(status_key)));
        (*splash_)->set_detail_text(slint::SharedString(i18n_.text(detail_key)));
        (*splash_)->set_progress(progress);
        (*splash_)->set_remaining_text(slint::SharedString(
            startup_remaining_text(progress)));
    }

    void schedule_startup_stage(int stage, std::chrono::milliseconds delay)
    {
        static constexpr std::array<const char *, 6> status_keys{
            "startup.status.preparing", "startup.status.models",
            "startup.status.icons", "startup.status.scripting",
            "startup.status.windows", "startup.status.finishing"};
        static constexpr std::array<const char *, 6> detail_keys{
            "startup.detail.preparing", "startup.detail.models",
            "startup.detail.icons", "startup.detail.scripting",
            "startup.detail.windows", "startup.detail.finishing"};
        static constexpr std::array<float, 6> completed_progress{
            0.18f, 0.34f, 0.50f, 0.66f, 0.83f, 0.94f};

        if (stage < 0 || stage >= static_cast<int>(status_keys.size())) return;
        update_startup_splash(status_keys[stage], detail_keys[stage],
                              stage == 0 ? 0.05f : completed_progress[stage - 1]);
        startup_stage_timer_.start(slint::TimerMode::SingleShot, delay,
            [this, stage] {
                try {
                    initialize_startup_stage(stage);
                    const float progress = completed_progress[stage];
                    if (splash_) {
                        (*splash_)->set_progress(progress);
                        (*splash_)->set_remaining_text(slint::SharedString(
                            startup_remaining_text(progress)));
                    }
                    if (stage + 1 < static_cast<int>(status_keys.size())) {
                        schedule_startup_stage(stage + 1, options_.qa_splash
                            ? std::chrono::milliseconds(2000)
                            : std::chrono::milliseconds(1));
                        return;
                    }

                    update_startup_splash("startup.status.opening",
                                          "startup.detail.opening", 0.97f);
                    run_main_window(false);
                    if (splash_) {
                        (*splash_)->set_progress(1.0f);
                        (*splash_)->set_remaining_text(slint::SharedString(
                            i18n_.text("startup.remaining_soon")));
                    }
                    splash_hide_timer_.start(slint::TimerMode::SingleShot,
                        options_.qa_splash ? std::chrono::milliseconds(500)
                                           : std::chrono::milliseconds(90), [this] {
                            if (!splash_) return;
                            (*splash_)->hide();
                            splash_.reset();
                        });
                } catch (...) {
                    startup_error_ = std::current_exception();
                    if (splash_) (*splash_)->hide();
                    splash_.reset();
                    slint::quit_event_loop();
                }
            });
    }

    void center_startup_splash()
    {
        if (!splash_) return;
#if defined(_WIN32)
        platform::center_window_on_primary_display(
            static_cast<void *>((*splash_)->window().win32_hwnd()));
#elif defined(__APPLE__)
        platform::center_window_on_primary_display((*splash_)->window().appkit_view());
#endif
    }

    int run_with_splash()
    {
        splash_.emplace(SplashWindow::create());
        (*splash_)->set_version_text(slint::SharedString("v" PBFILER_VERSION));
        startup_started_ = Clock::now();
        update_startup_splash("startup.status.preparing",
                              "startup.detail.preparing", 0.03f);
        (*splash_)->show();
        center_startup_splash();
        // Slint may create the native window only after the event loop begins.
        // Re-center on the first turn so the primary-display placement is reliable.
        splash_position_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(30), [this] { center_startup_splash(); });
        schedule_startup_stage(0, options_.qa_splash
            ? std::chrono::milliseconds(2000) : std::chrono::milliseconds(60));
        slint::run_event_loop();
        if (startup_error_) std::rethrow_exception(startup_error_);
        return finish_run();
    }

    int run()
    {
        if (single_instance_should_exit_) return 0;
        if (!should_show_startup_splash()) {
            initialize_application();
            return run_main_window(true);
        }
        return run_with_splash();
    }

    // Slint's own Window::size()/position() getters were found to disagree
    // with the OS's actual window bounds on Windows under per-monitor DPI
    // scaling (verified: they kept reporting a transient/inflated value
    // instead of where the window settled). Reading the OS directly via
    // GetWindowRect keeps what gets saved to settings.json consistent with
    // what the user actually sees, regardless of that internal quirk.
    std::optional<std::pair<slint::PhysicalSize, slint::PhysicalPosition>>
    native_window_bounds()
    {
        if (!app_) return std::nullopt;
#if defined(_WIN32)
        const auto native = static_cast<HWND>((*app_)->window().win32_hwnd());
        // GetWindowRect on a minimized window reports its icon bounds, not
        // the user's normal size/position. Keep the saved geometry intact.
        if (!native || IsIconic(native)) return std::nullopt;
        RECT rect{};
        if (!GetWindowRect(native, &rect)) return std::nullopt;
        slint::PhysicalSize size;
        size.width = static_cast<std::uint32_t>(std::max<LONG>(0, rect.right - rect.left));
        size.height = static_cast<std::uint32_t>(std::max<LONG>(0, rect.bottom - rect.top));
        slint::PhysicalPosition position;
        position.x = rect.left;
        position.y = rect.top;
        return std::make_pair(size, position);
#else
        return std::make_pair((*app_)->window().size(), (*app_)->window().position());
#endif
    }

    int run_main_window(bool enter_event_loop)
    {
        auto app = *app_;
        // Window::size() returns physical pixels, and that is what settings
        // stores. On a scaled display, Slint's set_size() was found
        // (verified against a raw screen-capture, not just another
        // DPI-sensitive API) to place the window 1.5x too large — it
        // silently applies the monitor scale on top of an already-physical
        // value. Dividing the stored physical figure by the target
        // monitor's scale before calling it compensates for that.
        const int startup_width = settings_.remember_window_size
            ? settings_.window_width : 1280;
        const int startup_height = settings_.remember_window_size
            ? settings_.window_height : 780;
        const bool has_position = settings_.remember_window_position
            && settings_.window_x >= 0 && settings_.window_y >= 0;
#if defined(_WIN32)
        POINT target_point{settings_.window_x, settings_.window_y};
        const HMONITOR target_monitor = MonitorFromPoint(
            has_position ? target_point : POINT{0, 0}, MONITOR_DEFAULTTONEAREST);
        UINT dpi_x = 96, dpi_y = 96;
        GetDpiForMonitor(target_monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y);
        const float scale = dpi_x > 0 ? dpi_x / 96.0f : 1.0f;
#else
        const float scale = 1.0f;
#endif
        slint::PhysicalSize initial_size;
        initial_size.width = static_cast<std::uint32_t>(
            std::lround(std::max(760, startup_width) / scale));
        initial_size.height = static_cast<std::uint32_t>(
            std::lround(std::max(500, startup_height) / scale));
        app->window().set_size(initial_size);
        if (has_position) {
            // Unlike size, position does not need scale compensation: an
            // earlier reading that suggested otherwise came from a caller
            // (PowerShell) whose own GetWindowRect result was itself
            // DPI-virtualized, not from a real inflation here.
            slint::PhysicalPosition requested_position;
            requested_position.x = settings_.window_x;
            requested_position.y = settings_.window_y;
            app->window().set_position(requested_position);
        }
        app->show();
#if defined(__APPLE__)
        const auto alive = bookmark_async_alive_;
        platform::set_open_paths_handler([this, alive](std::vector<std::filesystem::path> paths) {
            slint::invoke_from_event_loop([this, alive, paths = std::move(paths)] {
                if (alive->load()) open_external_paths(paths);
            });
        });
        initialize_finder_integration();
#endif
        {
            const auto bounds = native_window_bounds();
            last_observed_window_size_ = bounds ? std::optional(bounds->first) : app->window().size();
            last_observed_window_position_ = bounds
                ? std::optional(bounds->second) : app->window().position();
        }
        last_saved_window_size_ = last_observed_window_size_;
        window_size_changed_at_ = Clock::now();
        last_saved_window_position_ = last_observed_window_position_;
        window_position_changed_at_ = Clock::now();
#if defined(_WIN32)
        // Settings store native outer bounds, while Slint's set_size() sets
        // the client area and completes that request shortly after show().
        // Correct the settled HWND once, then treat the requested outer size
        // as the already-saved value so startup cannot grow the window by its
        // non-client frame or rewrite an otherwise unchanged settings file.
        if (settings_.remember_window_size) {
            slint::PhysicalSize requested_outer;
            requested_outer.width = static_cast<std::uint32_t>(std::max(760, startup_width));
            requested_outer.height = static_cast<std::uint32_t>(std::max(500, startup_height));
            last_saved_window_size_ = requested_outer;
            startup_window_size_timer_.start(slint::TimerMode::SingleShot,
                std::chrono::milliseconds(100), [this, requested_outer] {
                    if (!app_) return;
                    const auto native = static_cast<HWND>((*app_)->window().win32_hwnd());
                    if (!native || IsIconic(native)) return;
                    SetWindowPos(native, nullptr, 0, 0,
                        static_cast<int>(requested_outer.width),
                        static_cast<int>(requested_outer.height),
                        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                    if (const auto bounds = native_window_bounds()) {
                        last_observed_window_size_ = bounds->first;
                        window_size_changed_at_ = Clock::now();
                    }
                });
        }
#endif
        window_size_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(250), [this] {
                if (!app_) return;
                const auto bounds = native_window_bounds();
                if (!bounds) return;
                const auto current = bounds->first;
                const auto current_position = bounds->second;
                const auto differs = [](const slint::PhysicalSize &left,
                                        const slint::PhysicalSize &right) {
                    return left.width != right.width || left.height != right.height;
                };
                const auto position_differs = [](const slint::PhysicalPosition &left,
                                                  const slint::PhysicalPosition &right) {
                    return left.x != right.x || left.y != right.y;
                };
                bool changed = false;
                if (!last_observed_window_size_
                    || differs(current, *last_observed_window_size_)) {
                    last_observed_window_size_ = current;
                    window_size_changed_at_ = Clock::now();
                    changed = true;
                }
                if (!last_observed_window_position_
                    || position_differs(current_position, *last_observed_window_position_)) {
                    last_observed_window_position_ = current_position;
                    window_position_changed_at_ = Clock::now();
                    changed = true;
                }
                if (changed) return;
                const bool size_needs_save = !last_saved_window_size_
                    || differs(current, *last_saved_window_size_);
                const bool position_needs_save = !last_saved_window_position_
                    || position_differs(current_position, *last_saved_window_position_);
                if (!size_needs_save && !position_needs_save) return;
                if (Clock::now() - window_size_changed_at_ < std::chrono::milliseconds(600)
                    || Clock::now() - window_position_changed_at_ < std::chrono::milliseconds(600)) {
                    return;
                }
                std::string ignored_error;
                if (save_settings(&ignored_error)) {
                    last_saved_window_size_ = current;
                    last_saved_window_position_ = current_position;
                }
            });
#if defined(_WIN32)
        const auto native_window = static_cast<HWND>(app->window().win32_hwnd());
        install_native_window_filters();
        platform::apply_native_window_theme(native_window,
                                            current_theme_.appearance == "dark");
        update_native_window_chrome(native_window, current_theme_);
        if (native_window) {
            const auto module = GetModuleHandleW(nullptr);
            const auto large_icon = static_cast<HICON>(LoadImageW(module,
                MAKEINTRESOURCEW(101), IMAGE_ICON,
                GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
                LR_SHARED));
            const auto small_icon = static_cast<HICON>(LoadImageW(module,
                MAKEINTRESOURCEW(101), IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                LR_SHARED));
            if (large_icon) SendMessageW(native_window, WM_SETICON,
                                         ICON_BIG,
                                         reinterpret_cast<LPARAM>(large_icon));
            if (small_icon) SendMessageW(native_window, WM_SETICON,
                                         ICON_SMALL,
                                         reinterpret_cast<LPARAM>(small_icon));
        }
#elif defined(__APPLE__)
        platform::apply_native_window_theme(app->window().appkit_view(),
                                            current_theme_.appearance == "dark");
#endif
        trace_.mark("window shown");
        modifier_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(40), [this] {
                if (app_) (*app_)->global<AppBridge>().set_shift_pressed(platform::shift_key_pressed());
                update_history_state();
            });
#if defined(_WIN32)
        wheel_speed_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(50), [this] {
                install_native_window_filters();
                if (!app_) return;
                const auto window = static_cast<HWND>((*app_)->window().win32_hwnd());
                if (!window || window == icon_window_) return;
                const auto module = GetModuleHandleW(nullptr);
                const auto set_icon = [window, module](WPARAM kind, int width, int height) {
                    const auto icon = static_cast<HICON>(LoadImageW(module, MAKEINTRESOURCEW(101),
                        IMAGE_ICON, width, height, LR_SHARED));
                    if (icon) SendMessageW(window, WM_SETICON, kind, reinterpret_cast<LPARAM>(icon));
                    return icon != nullptr;
                };
                const bool big = set_icon(ICON_BIG, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
                const bool small_set = set_icon(ICON_SMALL, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
                if (big && small_set) icon_window_ = window;
            });
        synchronize_shell_windows();
        shell_window_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(100), [this] { synchronize_shell_windows(); });
        default_filer_refresh_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(5000), [this] { refresh_default_filer_status(); });
#endif
        native_drop_attempts_ = 0;
        native_drop_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(100), [this] {
                void *native_window = nullptr;
#if defined(_WIN32)
                if (app_) native_window = (*app_)->window().win32_hwnd();
#elif defined(__APPLE__)
                if (app_) native_window = (*app_)->window().appkit_view();
#endif
                if (native_window && native_window != native_drop_window_) {
                    native_drop_attempts_ = 0;
                    native_drop_targets_.clear();
                    if (register_native_file_drop_target(native_window)) {
                        native_drop_window_ = native_window;
                    }
                } else if (!native_window && ++native_drop_attempts_ >= 40) {
                    native_drop_timer_.stop();
                    trace_.mark("native file drop target unavailable");
                }
            });
        emit_script_event(script::EventKind::AppStarted);
        if (pending_update_result_) {
            show_pending_update_result();
        } else if (options_.qa_update_dialog) {
            update_prompt_qa_ = true;
            show_dialog("update-available", active_pane_, i18n_.text("update.available_title"),
                i18n_.format("update.available_message", {PBFILER_VERSION, "9.9.9"}), "", false);
        } else if (options_.qa_settings) {
            show_settings();
        } else if (options_.qa_macros) {
            show_macros();
        }

        if (options_.qa_update_progress) {
            queue_operation(i18n_.text("update.downloading"), true,
                [this](std::stop_token stop) {
                    platform::OperationResult result;
                    result.total = 1;
                    for (std::uint64_t step = 0; step <= 100 && !stop.stop_requested(); step += 2) {
                        report_update_download_progress(step * 1024 * 1024,
                            100ULL * 1024 * 1024, "pbFiler-9.9.9-win-x64.zip");
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    result.cancelled = stop.stop_requested();
                    result.succeeded = result.cancelled ? 0 : 1;
                    return result;
                }, [](platform::OperationResult) {});
        } else if (settings_.check_updates_on_startup && options_.update_result.empty()
                   && !options_.qa_settings && !options_.qa_macros
                   && !options_.qa_file_manager && !options_.qa_finder_bridge && !options_.qa_update_dialog
                   && !options_.qa_splash
                   && options_.screenshot.empty()) {
            update_start_timer_.start(slint::TimerMode::SingleShot,
                std::chrono::milliseconds(250), [this] { start_update_check(); });
        }

        initial_scan_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(0), [this] {
                for (int pane = 0; pane < settings_.pane_count; ++pane) {
                    scan_active_tab(pane);
                }
                if (!options_.selected_path.empty()) {
                    if (const auto *tab = active_tab(active_pane_))
                        request_shell_selection(active_pane_, tab->id, tab->directory, options_.selected_path,
                            kSelectItem | kClearOtherItems | kFocusItem | kRevealItem);
                }
                trace_.mark("initial scans queued");
            });
        hot_reload_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(1000), [this] {
                check_hot_reload();
                synchronize_cut_clipboard();
            });
        drive_refresh_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(5000), [this] {
#if defined(_WIN32)
                // The Tools menu also consumes this model when the drive bar
                // is hidden, so Windows keeps the removable list current.
                refresh_drive_bar();
#else
                if (settings_.drive_bar_visible) refresh_drive_bar();
#endif
            });

        if (!options_.screenshot.empty()) {
            screenshot_timer_.start(slint::TimerMode::SingleShot,
                std::chrono::milliseconds(1600), [this, app, target = options_.screenshot] {
                    std::error_code ec;
                    if (!target.parent_path().empty()) {
                        std::filesystem::create_directories(target.parent_path(), ec);
                    }
                    const auto snapshot = options_.qa_settings && settings_window_
                        ? (*settings_window_)->window().take_snapshot()
                        : app->window().take_snapshot();
                    if (snapshot) {
                        write_bmp(target, *snapshot);
                    }
                    slint::quit_event_loop();
                });
        }

        if (options_.qa_file_manager) {
            qa_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(50), [this] {
                try { check_file_manager_ui(); }
                catch (const std::exception &error) {
                    std::fprintf(stderr, "UI parity failed: %s\n", error.what());
                    qa_exit_code_ = 1;
                    qa_timer_.stop();
                    slint::quit_event_loop();
                }
            });
        }
        if (!enter_event_loop) return qa_exit_code_;
        app->run();
        return finish_run();
    }

    int finish_run()
    {
        emit_script_event(script::EventKind::AppExiting);
        cancel_script_prompt();
        ui_available_.store(false, std::memory_order_release);
        if (script_host_) {
            script_host_->cancel_all();
        }
        trace_.mark("event loop ended");
        save_settings();
        return qa_exit_code_;
    }

private:
    friend class ApplicationServices;

    template <typename Function>
    auto invoke_ui(Function &&function) const
        -> std::invoke_result_t<std::decay_t<Function>>
    {
        using Result = std::invoke_result_t<std::decay_t<Function>>;
        if (std::this_thread::get_id() == ui_thread_id_) {
            if constexpr (std::is_void_v<Result>) {
                std::forward<Function>(function)();
                return;
            } else {
                return std::forward<Function>(function)();
            }
        }
        if (!ui_available_.load(std::memory_order_acquire)) {
            throw std::runtime_error("the UI event loop is not available");
        }

        auto promise = std::make_shared<std::promise<Result>>();
        auto future = promise->get_future();
        slint::invoke_from_event_loop(
            [promise, task = std::decay_t<Function>(
                          std::forward<Function>(function))]() mutable {
                try {
                    if constexpr (std::is_void_v<Result>) {
                        task();
                        promise->set_value();
                    } else {
                        promise->set_value(task());
                    }
                } catch (...) {
                    promise->set_exception(std::current_exception());
                }
            });
        while (future.wait_for(std::chrono::milliseconds(20))
               != std::future_status::ready) {
            if (!ui_available_.load(std::memory_order_acquire)) {
                throw std::runtime_error("the UI event loop stopped");
            }
        }
        if constexpr (std::is_void_v<Result>) {
            future.get();
        } else {
            return future.get();
        }
    }

    struct ScanState {
        std::uint64_t generation = 0;
        std::uint64_t tab_id = 0;
    };

    struct SidebarState {
        bool visible = true;
        std::string mode = "tree";
        int width = 220;
        std::unordered_set<std::string> expanded;
        std::unordered_set<std::string> collapsed;
        int focus_token = 0;
        int search_focus_token = 0;
        int selected_index = -1;
    };

    struct WatchDispatch;

    struct ParkedWatch {
        std::filesystem::path directory;
        std::shared_ptr<WatchDispatch> dispatch;
        std::unique_ptr<FsWatcher> watcher;
    };
    struct WatchState {
        FsWatchGeneration generation = 0;
        std::uint64_t tab_id = 0;
        std::filesystem::path directory;
        std::vector<FileEntry> updates;
        std::vector<std::filesystem::path> removed;
        bool rescan = false;
        bool recursive = false;
        std::unordered_set<std::filesystem::path> size_dirty;
        std::shared_ptr<WatchDispatch> dispatch;
    };

    struct ThumbnailRange {
        int first = 0;
        int last = -1;
        std::uint64_t tab_id = 0;
    };

    struct DirectorySizeRequestRange {
        std::size_t first = 0;
        std::size_t last = 0; // exclusive
        std::uint64_t tab_id = 0;
        bool all = false;
    };

    struct ViewAccess {
        std::function<void()> push;
        std::function<void()> push_native_menu;
        std::function<void(int)> update_folder_icons;
        std::function<void(const ThemeData &)> apply_theme;
    };

    template <typename Window>
    void wire_view(slint::ComponentHandle<Window> window)
    {
        auto &app_bridge = window->template global<AppBridge>();
#if defined(_WIN32)
        // The Japanese font draws U+005C as a yen sign while editing and
        // copying retain the actual Windows path separators.
        app_bridge.set_path_font_family("Meiryo UI");
        // Slint rebuilds the native menu bar when an item changes. Keep its
        // history entries stable and update the existing Windows menu below.
        app_bridge.set_native_history_menu(true);
#endif
        app_bridge.set_panes(pane_view_model_);
        app_bridge.set_icon_picker_rows(icon_picker_rows_model_);
        app_bridge.set_settings_rows(settings_rows_model_);
        app_bridge.on_settings_category_count([this](slint::SharedString category) {
            const auto found = settings_category_counts_.find(std::string(category));
            return found == settings_category_counts_.end() ? 0 : found->second;
        });
        app_bridge.set_macros(macro_rows_model_);
        app_bridge.set_macro_menu_flat_items(macro_menu_flat_model_);
        app_bridge.set_macro_menu_groups(macro_menu_group_model_);
        app_bridge.set_native_menu_macro_flat_items(native_menu_macro_flat_model_);
        app_bridge.set_native_menu_macro_groups(native_menu_macro_group_model_);
        app_bridge.set_native_menu_removable_drives(native_menu_removable_drive_model_);
        app_bridge.set_macro_menu_edit(macro_menu_edit_model_);
        app_bridge.set_macro_menu_tree_rows(macro_menu_tree_model_);
        app_bridge.set_column_settings_columns(column_settings_model_);
        app_bridge.set_bookmark_organizer_rows(bookmark_organizer_model_);
        const slint::ComponentWeakHandle<Window> drag_window(window);
        app_bridge.on_navigate([this](int pane, slint::SharedString value) {
            // TextInput::accepted is still dispatching while this callback runs.
            // Navigating synchronously replaces the model-bound address value
            // and can invalidate Slint text-input state during that dispatch.
            // Network paths make the window larger because their filesystem
            // probes may also complete re-entrantly through shell components.
            auto target = std::string(value);
            slint::invoke_from_event_loop(
                [this, pane, target = std::move(target)]() mutable {
                    navigate_address(pane, std::move(target));
                });
        });
        app_bridge.on_back([this](int pane) { history_back(pane); });
        app_bridge.on_forward([this](int pane) { history_forward(pane); });
        app_bridge.on_up([this](int pane) { go_up(pane); });
        app_bridge.on_refresh([this](int pane) { refresh(pane); });
        app_bridge.on_filter([this](int pane, slint::SharedString value) {
            set_filter(pane, std::string(value));
        });
        app_bridge.on_sort([this](int pane, int column) { sort(pane, column); });
        app_bridge.on_column_toggle([this](int, slint::SharedString id, bool visible) {
            toggle_column(std::string(id), visible);
        });
        app_bridge.on_column_move([this](int, int from, int to) {
            move_visible_column(from, to);
        });
        app_bridge.on_column_resize([this](int, slint::SharedString id, int width) {
            for (auto &column : settings_.columns) {
                if (column.id == std::string(id)) {
                    column.width = std::clamp(width, 48, 600);
                    refresh_columns();
                    break;
                }
            }
        });
        app_bridge.on_column_autofit([this](int pane, slint::SharedString id) {
            auto_fit_column(pane, std::string(id));
        });
        app_bridge.on_column_settings_open([this](int pane) {
            open_column_settings(pane);
        });
        app_bridge.on_column_settings_select([this](int index) {
            if (!column_settings_draft_ || index < 0
                || index >= static_cast<int>(column_settings_draft_->size())) return;
            column_settings_selected_ = index;
            push_shell_state();
        });
        app_bridge.on_column_settings_move([this](int from, int to) {
            if (!column_settings_draft_ || from < 0 || to < 0
                || from >= static_cast<int>(column_settings_draft_->size())
                || to >= static_cast<int>(column_settings_draft_->size()) || from == to) return;
            auto value = (*column_settings_draft_)[static_cast<std::size_t>(from)];
            column_settings_draft_->erase(column_settings_draft_->begin() + from);
            column_settings_draft_->insert(column_settings_draft_->begin() + to,
                                           std::move(value));
            column_settings_selected_ = to;
            update_column_settings_model();
        });
        app_bridge.on_column_settings_toggle([this](int index, bool visible) {
            if (!column_settings_draft_ || index < 0
                || index >= static_cast<int>(column_settings_draft_->size())) return;
            auto &column = (*column_settings_draft_)[static_cast<std::size_t>(index)];
            column.visible = column.id == "name" ? true : visible;
            update_column_settings_model();
        });
        app_bridge.on_column_settings_width([this](int index, int width) {
            if (!column_settings_draft_ || index < 0
                || index >= static_cast<int>(column_settings_draft_->size())) return;
            (*column_settings_draft_)[static_cast<std::size_t>(index)].width =
                std::clamp(width, 48, 600);
            update_column_settings_model();
        });
        app_bridge.on_column_settings_all([this](bool visible) {
            if (!column_settings_draft_) return;
            for (auto &column : *column_settings_draft_) {
                column.visible = column.id == "name" ? true : visible;
            }
            update_column_settings_model();
        });
        app_bridge.on_column_settings_copy([this] {
            if (column_settings_draft_) column_settings_clipboard_ = *column_settings_draft_;
        });
        app_bridge.on_column_settings_paste([this] {
            if (!column_settings_clipboard_) return;
            column_settings_draft_ = *column_settings_clipboard_;
            column_settings_selected_ = column_settings_draft_->empty() ? -1 : 0;
            update_column_settings_model();
        });
        app_bridge.on_column_settings_reset([this] {
            Settings defaults;
            column_settings_draft_ = defaults.columns;
            column_settings_selected_ = 0;
            update_column_settings_model();
        });
        app_bridge.on_column_settings_close([this](bool accepted) {
            close_column_settings(accepted);
        });
        app_bridge.on_row_click([this](int pane, int row, bool control, bool shift, bool on_name, float x, float y, bool had_focus) {
            if (valid_pane(pane)) sidebar_action_path_[pane].reset();
            row_click(pane, row, control, shift, on_name, x, y, had_focus);
        });
        app_bridge.on_row_release(
            [this](int pane, int row, bool control, bool shift, bool on_name) {
                row_click_release(pane, row, control, shift, on_name);
            });
        app_bridge.on_file_pointer_active([this](int pane, slint::SharedString identity) {
            if (!valid_pane(pane)) return;
            if (identity.empty()) {
                end_file_pointer(pane);
                update_pane_view(pane);
            } else {
                pointer_identity_[pane] = std::string(identity);
            }
        });
        app_bridge.on_rename_edit_menu([this]() -> slint::SharedString {
#if defined(_WIN32) || defined(__APPLE__)
            if (!app_ || inline_rename_pane_ < 0) return {};
            const auto token = inline_rename_token_;
            constexpr const char *actions[] = {"action.undo", "action.redo", nullptr,
                "action.cut", "action.copy", "action.paste", nullptr, "action.select_all"};
            std::vector<platform::PopupMenuItem> items;
            for (const auto *key : actions) {
                if (key) items.push_back({static_cast<int>(items.size()) + 1, i18n_.text(key)});
                else items.push_back({0, {}, false, true});
            }
#if defined(_WIN32)
            auto *owner = (*app_)->window().win32_hwnd();
#else
            auto *owner = appkit_view();
#endif
            const int id = platform::show_popup_menu(owner, items);
            if (inline_rename_token_ == token && inline_rename_pane_ >= 0
                && id > 0 && id <= static_cast<int>(std::size(actions)) && actions[id - 1])
                return slint::SharedString(actions[id - 1]);
#endif
            return {};
        });
        app_bridge.on_rename_edited([this](int pane, int token, slint::SharedString value) {
            if (inline_rename_pane_ == pane && inline_rename_token_ == token
                && !inline_rename_submitted_) inline_rename_draft_ = std::string(value);
        });
        app_bridge.on_rename_submit([this](int pane, int token, slint::SharedString value) {
            if (inline_rename_token_ != token) return true;
            // An OS error ends this editing session and opens its own dialog.
            // Only correctable input errors should return focus to the TextInput.
            return submit_inline_rename(pane, std::string(value)) || inline_rename_submitted_;
        });
        app_bridge.on_rename_cancel([this](int pane, int token) {
            slint::invoke_from_event_loop([this, pane, token] {
                if (inline_rename_token_ == token) cancel_inline_rename(pane);
            });
        });
        app_bridge.on_rename_click_cancel([this] { cancel_pending_inline_rename(); });
        app_bridge.on_marquee_begin([this](int pane, bool additive) {
                if (!finish_inline_rename(pane)) return;
                auto *tab = active_tab(pane);
                if (!tab || !valid_pane(pane)) return;
                sidebar_action_path_[pane].reset();
                active_pane_ = pane;
                marquee_selection_timers_[pane].stop();
                tab->files.begin_marquee_selection(additive);
                publish_marquee_selection(pane);
            });
        app_bridge.on_marquee_item([this](int pane, int row, bool intersects_name) {
                auto *tab = active_tab(pane);
                if (!tab || !valid_pane(pane) || row < 0) return;
                if (tab->files.update_marquee_selection(
                        static_cast<std::size_t>(row), intersects_name)
                    && !marquee_selection_timers_[pane].running()) {
                    // Delegates report independent names; publish once per
                    // frame instead of rebuilding the view for every hit.
                    const auto id = tab->id;
                    marquee_selection_timers_[pane].start(slint::TimerMode::SingleShot,
                        std::chrono::milliseconds(16), [this, pane, id] {
                            const auto *current = active_tab(pane);
                            if (current && current->id == id) publish_marquee_selection(pane);
                        });
                }
            });
        app_bridge.on_marquee_end([this](int pane) {
                auto *tab = active_tab(pane);
                if (!tab || !valid_pane(pane)) return;
                marquee_selection_timers_[pane].stop();
                tab->files.end_marquee_selection();
                publish_marquee_selection(pane);
            });
        app_bridge.on_row_context([this](int pane, int row, bool extended) {
            if (!valid_pane(pane)) return;
            if (!pointer_identity_[pane].empty()) {
                row = pressed_file_row(pane, row);
                if (row < 0) return;
            }
            row_context(pane, row, extended);
        });
        app_bridge.on_background_context([this](int pane, bool extended) {
            auto *tab = active_tab(pane);
            if (!tab) return;
            sidebar_action_path_[pane].reset();
            active_pane_ = pane;
            tab->files.clear_selection();
            update_pane_view(pane);
            std::string error;
            platform::FolderBackgroundAction action =
                platform::FolderBackgroundAction::None;
#if defined(__APPLE__)
            action = mac_background_context_menu(pane);
#else
            if (!platform::show_folder_background_context_menu(
                    tab->directory, extended, action, error, nullptr) && !error.empty()) {
                show_toast(error);
            }
#endif
            perform_background_action(pane, action);
        });
        app_bridge.on_file_drag_start([this, drag_window](int pane, int row,
                                                          bool right_drag) {
            if (!valid_pane(pane) || pointer_identity_[pane].empty()) return;
            const auto identity = pointer_identity_[pane];
            const auto tab_id = displayed_file_tabs_[pane];
            slint::invoke_from_event_loop([this, drag_window, pane, row,
                                           right_drag, identity, tab_id] {
                if (displayed_file_tabs_[pane] != tab_id || pointer_identity_[pane] != identity)
                    return;
                void *native_window = nullptr;
                if (auto locked = drag_window.lock()) {
#if defined(_WIN32)
                    native_window = (*locked)->window().win32_hwnd();
#elif defined(__APPLE__)
                    native_window = (*locked)->window().appkit_view();
#endif
                }
                start_file_drag(pane, row, native_window, right_drag);
                if (auto locked = drag_window.lock()) {
                    (*locked)->template global<AppBridge>()
                        .set_native_drag_active(false);
                }
            });
        });
        app_bridge.on_sidebar_file_drag_start(
            [this, drag_window](int pane, slint::SharedString target,
                               bool right_drag) {
                slint::invoke_from_event_loop(
                    [this, drag_window, pane, target = std::string(target),
                     right_drag] {
                        void *native_window = nullptr;
                        if (auto locked = drag_window.lock()) {
#if defined(_WIN32)
                            native_window = (*locked)->window().win32_hwnd();
#elif defined(__APPLE__)
                            native_window = (*locked)->window().appkit_view();
#endif
                        }
                        start_file_drag_paths(pane,
                            {path::from_utf8(target)}, native_window,
                            right_drag);
                        if (auto locked = drag_window.lock()) {
                            (*locked)->template global<AppBridge>()
                                .set_native_drag_active(false);
                        }
                    });
            });
        app_bridge.on_tab_file_drag_start([this, drag_window](int pane, int index) {
            if (!valid_pane(pane) || index < 0
                || static_cast<std::size_t>(index) >= panes_[pane].tabs().size()) return;
            const auto directory = panes_[pane].tabs()[index].directory;
            const auto tab_id = panes_[pane].tabs()[index].id;
            // Let the cancelled reorder preview repaint before OLE takes over
            // the event loop; otherwise its last frame remains underneath.
            if (app_) (*app_)->window().request_redraw();
            slint::Timer::single_shot(std::chrono::milliseconds(32), [this, drag_window, pane, directory, tab_id] {
                void *native_window = nullptr;
                if (auto locked = drag_window.lock()) {
#if defined(_WIN32)
                    native_window = (*locked)->window().win32_hwnd();
#elif defined(__APPLE__)
                    native_window = (*locked)->window().appkit_view();
#endif
                }
                const auto location = locate_tab(tab_id);
                if (location && location->first == pane)
                    start_file_drag_paths(pane, {directory}, native_window, false, true, tab_id);
                if (auto locked = drag_window.lock()) {
                    auto &bridge = (*locked)->template global<AppBridge>();
                    bridge.set_native_drag_active(false);
                    bridge.set_native_bookmark_dragging(false);
                }
            });
        });
        app_bridge.on_file_drop_can(
            [this](int pane, int row, slint::DataTransfer data,
                   SlintDragAction action) {
                return can_file_drop(pane, row, data, action);
            });
        app_bridge.on_file_drop(
            [this](int pane, int row, slint::DataTransfer data,
                   SlintDragAction action) {
                return accept_file_drop(pane, row, data, action);
            });
        app_bridge.on_mouse_gesture([this](int pane, slint::SharedString gesture) {
            handle_mouse_gesture(pane, std::string(gesture));
        });
        app_bridge.on_thumbnail_range([this](int pane, int first, int last) {
            thumbnail_range_changed(pane, first, last);
        });
        app_bridge.on_row_open([this](int pane, int row) { row_open(pane, row); });
        app_bridge.on_key([this](int pane, slint::SharedString key,
                                 bool control, bool shift, bool alt) {
            return handle_key(pane, std::string(key), control, shift, alt);
        });
        app_bridge.on_file_viewport([this](int pane, slint::SharedString id, float x, float y) {
            auto *tab = active_tab(pane);
            if (tab && std::to_string(tab->id) == std::string(id)) {
                tab->scroll_x = std::min(0.0f, x);
                tab->scroll_y = std::min(0.0f, y);
            }
        });
        app_bridge.on_tab_new([this](int pane) { new_tab(pane); });
        app_bridge.on_tab_close([this](int pane, int tab) { close_tab(pane, tab); });
        app_bridge.on_tab_activate([this](int pane, int tab) { activate_tab(pane, tab); });
        app_bridge.on_tab_drop_index([this](int pane, float x) {
            if (!valid_pane(pane) || !tab_models_[pane]) return -1;
            for (std::size_t index = 0; index < tab_models_[pane]->row_count(); ++index) {
                const auto info = tab_models_[pane]->row_data(index);
                if (info && x >= info->offset_px && x < info->offset_px + info->content_width)
                    return static_cast<int>(index);
            }
            return -1;
        });
        app_bridge.on_tab_move([this](int pane, int from, int to) {
            move_tab(pane, from, to);
        });
        app_bridge.on_tab_pin([this](int pane, int tab, bool pinned) {
            set_tab_pinned(pane, tab, pinned);
        });
        app_bridge.on_tab_context([this](int pane, int tab) {
            show_tab_color_dialog(pane, tab);
        });
        app_bridge.on_action([this](int pane, slint::SharedString action) {
            perform_action(pane, std::string(action));
        });
        app_bridge.on_safely_remove_drive([this](slint::SharedString drive) {
            safely_remove_drive(path::from_utf8(std::string(drive)));
        });
        app_bridge.on_map_network_drive([this] {
            show_network_drive_dialog(true);
        });
        app_bridge.on_disconnect_network_drive([this] {
            show_network_drive_dialog(false);
        });
        app_bridge.on_folder_options_change([this](slint::SharedString id, bool value) {
            if (!folder_options_draft_) return;
            const std::string key(id);
            if (key == "hidden") (*folder_options_draft_)[0] = value;
            else if (key == "extensions") (*folder_options_draft_)[1] = value;
            else if (key == "folders-first") (*folder_options_draft_)[2] = value;
            push_shell_state();
        });
        app_bridge.on_folder_options_apply([this] { apply_folder_options(); });
        app_bridge.on_folder_options_close([this](bool accepted) {
            close_folder_options(accepted);
        });
        app_bridge.on_command([this](int pane, slint::SharedString command) {
            if (!valid_pane(pane) || pane >= settings_.pane_count) return;
            const std::string requested(command);
            if (!dispatch_command(pane, requested) && requested.starts_with("app.")) {
                perform_action(pane, requested);
            }
        });
        app_bridge.on_set_active_pane([this](int pane) {
            if (inline_rename_pane_ >= 0 && !finish_inline_rename(inline_rename_pane_)) return;
            cancel_pending_inline_rename();
            active_pane_ = valid_pane(pane) ? pane : 0;
            push_shell_state();
        });
        app_bridge.on_set_pane_count([this](int count) { set_pane_count(count); });
        app_bridge.on_sidebar_mode([this](int pane, slint::SharedString mode) {
            set_sidebar_mode(pane, std::string(mode));
        });
        app_bridge.on_sidebar_focus_current([this](int pane) {
            focus_sidebar_current(pane);
        });
        app_bridge.on_sidebar_click([this](int pane, slint::SharedString id,
                                           slint::SharedString target) {
            const std::string value(id);
            if (valid_pane(pane) && !target.empty()) {
                sidebar_action_path_[pane] =
                    path::from_utf8(std::string(target));
            }
            if (value.starts_with("bookmark:")) {
                open_bookmark(pane, value.substr(9));
            } else {
                navigate(pane, path::from_utf8(std::string(target)));
            }
        });
        app_bridge.on_sidebar_toggle([this](int pane, slint::SharedString id) {
            toggle_sidebar_node(pane, std::string(id));
        });
        app_bridge.on_sidebar_context([this](int pane, slint::SharedString id) {
            const std::string value(id);
            if (value.starts_with("bookmark:")) {
                remove_bookmark_dialog(pane, value.substr(9));
                return;
            }
            if (!valid_pane(pane) || !sidebar_models_[pane]) return;
            const auto count = sidebar_models_[pane]->row_count();
            for (std::size_t row = 0; row < count; ++row) {
                const auto entry = sidebar_models_[pane]->row_data(row);
                if (!entry || std::string(entry->id) != value
                    || entry->path.empty()) continue;
#if defined(__APPLE__)
                mac_sidebar_context_menu(path::from_utf8(std::string(entry->path)));
#else
                std::string error;
                platform::FileContextAction action=platform::FileContextAction::None;
                const std::vector<std::filesystem::path> paths{path::from_utf8(std::string(entry->path))};
                if (!platform::show_shell_context_menu(
                        paths, false, error, &action)
                    && !error.empty()) show_toast(error);
                perform_shell_file_action(pane,action,paths);
                refresh(pane);
#endif
                return;
            }
        });
        app_bridge.on_sidebar_search(
            [this](int pane, slint::SharedString name, slint::SharedString content,
                   bool name_regex, bool content_regex, bool recursive, bool hidden,
                   bool files, bool directories) {
                SearchRequest request;
                if (const auto *tab = active_tab(pane)) request.root = tab->directory;
                request.name_regular_expression = name_regex;
                request.content_regular_expression = content_regex;
                request.name_filter = std::string(name);
                request.content = std::string(content);
                request.recursive = recursive;
                request.include_hidden = hidden;
                request.include_files = files;
                request.include_directories = directories;
                start_search(pane, std::move(request), true);
            });
        app_bridge.on_sidebar_search_cancel([this](int pane) {
            if (!valid_pane(pane)) return;
            searches_[pane].cancel();
            search_states_[pane] = {};
            if (auto *tab = active_tab(pane); tab && tab->search_mode) {
                tab->loading = false;
                tab->search_cancelled = true;
                update_pane_view(pane);
            }
        });
        app_bridge.on_sidebar_search_clear([this](int pane) { return_to_folder(pane); });
        app_bridge.on_sidebar_resize([this](int pane, float width) {
            if (!valid_pane(pane)) return;
            const int clamped = std::clamp(static_cast<int>(width), 120, 480);
            if (sidebar_states_[pane].width == clamped) return;
            sidebar_states_[pane].width = clamped;
            update_pane_view(pane);
        });
        app_bridge.on_sidebar_visible([this](int pane, bool visible) {
            if (!valid_pane(pane)) return;
            if (sidebar_states_[pane].visible == visible) return;
            sidebar_states_[pane].visible = visible;
            update_pane_view(pane);
        });
        app_bridge.on_bookmark_open([this](int pane, slint::SharedString id) {
            open_bookmark(pane, std::string(id));
        });
        app_bridge.on_bookmark_add([this](int pane, slint::SharedString parent) {
            add_current_bookmark(pane, std::string(parent));
        });
        app_bridge.on_bookmark_target_at([this](int pane, float x, float bar_x,
                                              float bar_y, float bar_width, float bar_height) {
            FileDropHit hit{};
            hit.valid = valid_pane(pane);
            hit.pane = pane;
            hit.row = -1;
            hit.bookmark = true;
            hit.bookmark_x = bar_x + 1;
            hit.bookmark_y = bar_y + 1;
            hit.bookmark_width = bar_width - 2;
            hit.bookmark_height = bar_height - 2;
            float left = 4.0f;
            for (std::size_t index = 0; index < bookmark_model_->row_count(); ++index) {
                const auto item = bookmark_model_->row_data(index);
                if (!item || !item->parent_id.empty()) continue;
                const float right = left + item->bar_width;
                if (x >= left - 1.0f && x < right + 1.0f) {
                    hit.bookmark_y = bar_y + 3;
                    hit.bookmark_height = bar_height - 6;
                    if (item->kind == "group"
                        && x >= left + item->bar_width * 0.25f
                        && x < right - item->bar_width * 0.25f) {
                        hit.bookmark_parent = item->id;
                        hit.bookmark_x = bar_x + left + 1;
                        hit.bookmark_width = item->bar_width - 2;
                    }
                    else {
                        hit.bookmark_target = item->id;
                        hit.bookmark_after = x >= (left + right) / 2.0f;
                        hit.bookmark_x = bar_x + (hit.bookmark_after ? right : left - 2);
                        hit.bookmark_width = 2;
                    }
                    break;
                }
                left = right + 2.0f;
            }
            return hit;
        });
        app_bridge.on_bookmark_add_folder([this](int pane, slint::SharedString parent,
                                                 slint::SharedString target,
                                                 bool insert_after) {
            auto *tab = active_tab(pane);
            if (!tab) return;
            std::string parent_value(parent);
            // Guard against a stale/removed group id from the drop descriptor.
            if (!parent_value.empty() && !bookmark_index(parent_value)) parent_value.clear();
            const auto created = add_bookmark_target(pane, tab->directory, parent_value);
            if (created.empty()) return;
            reorder_bookmark_near(created, std::string(target), insert_after);
        });
        app_bridge.on_bookmark_new_group([this](int pane, slint::SharedString parent) {
            pending_bookmark_parent_ = std::string(parent);
            show_dialog("bookmark-group", pane, i18n_.text("bookmark.new_group"),
                        "", i18n_.text("bookmark.group_default"), true);
        });
        app_bridge.on_bookmark_rename([this](int pane, slint::SharedString id) {
            const auto index = bookmark_index(std::string(id));
            if (!index) return;
            dialog_bookmark_id_ = std::string(id);
            show_dialog("bookmark-rename", pane, i18n_.text("bookmark.rename"),
                        "", settings_.bookmarks[*index].title, true);
        });
        app_bridge.on_bookmark_remove([this](int pane, slint::SharedString id) {
            remove_bookmark_dialog(pane, std::string(id));
        });
        app_bridge.on_bookmark_move([this](int, slint::SharedString id,
                                           slint::SharedString parent) {
            if (const auto index = bookmark_index(std::string(id))) {
                settings_.bookmarks[*index].parent_id = std::string(parent);
                refresh_bookmarks();
            }
        });
        app_bridge.on_bookmark_bar_move([this](int, int from, int to) {
            std::vector<std::string> roots;
            for (const auto &bookmark : settings_.bookmarks) {
                if (bookmark.parent_id.empty()) roots.push_back(bookmark.id);
            }
            if (from < 0 || to < 0 || from >= static_cast<int>(roots.size())
                || to >= static_cast<int>(roots.size()) || from == to) return;
            const auto source = bookmark_index(roots[static_cast<std::size_t>(from)]);
            const auto target = bookmark_index(roots[static_cast<std::size_t>(to)]);
            if (!source || !target) return;
            auto moved = settings_.bookmarks[*source];
            settings_.bookmarks.erase(settings_.bookmarks.begin()
                + static_cast<std::ptrdiff_t>(*source));
            const auto adjusted = bookmark_index(roots[static_cast<std::size_t>(to)]);
            const auto insertion = adjusted
                ? std::min(settings_.bookmarks.size(), *adjusted + (from < to ? 1u : 0u))
                : settings_.bookmarks.size();
            settings_.bookmarks.insert(settings_.bookmarks.begin()
                + static_cast<std::ptrdiff_t>(insertion), std::move(moved));
            refresh_bookmarks();
        });
        app_bridge.on_bookmark_children([](std::shared_ptr<slint::Model<BookmarkInfo>> model,
                slint::SharedString parent) -> std::shared_ptr<slint::Model<BookmarkInfo>> {
            if (!model) return std::make_shared<slint::VectorModel<BookmarkInfo>>();
            return std::make_shared<slint::FilterModel<BookmarkInfo>>(model,
                [parent](const BookmarkInfo &row) { return row.parent_id == parent; });
        });
        app_bridge.on_bookmark_bar_drop([this](int, slint::SharedString source,
                slint::SharedString target, bool into_group, bool after) {
            relocate_bookmark(std::string(source), std::string(target), into_group, after);
        });
        app_bridge.on_bookmark_drag_visual(
            [this](bool active, slint::SharedString title, int width) {
#if defined(_WIN32)
                if (!active) {
                    bookmark_drag_ghost_.hide();
                    if (app_) (*app_)->global<AppBridge>().set_native_drag_ghost_visible(false);
                    return;
                }
                if (!app_) return;
                const auto &palette = (*app_)->global<Pal>();
                bookmark_drag_ghost_.style(palette.get_surface(), palette.get_border(),
                    palette.get_text_primary(), settings_.font_size);
                bookmark_drag_ghost_.update(
                    (*app_)->window().win32_hwnd(), std::string(title), width,
                    settings_.ghost_opacity);
                (*app_)->global<AppBridge>().set_native_drag_ghost_visible(bookmark_drag_ghost_.visible());
#else
                (void)active;
                (void)title;
                (void)width;
#endif
            });
        app_bridge.on_bookmark_properties([this](int pane, slint::SharedString id) {
            const auto index = bookmark_index(std::string(id));
            if (!index) return;
            const auto &bookmark = settings_.bookmarks[*index];
            bookmark_properties_id_ = std::string(id);
            bookmark_properties_pane_ = pane;
            bookmark_properties_name_ = bookmark.title;
            bookmark_properties_show_name_ = bookmark.show_name;
            bookmark_properties_icon_ = bookmark.icon;
            bookmark_properties_path_ = bookmark.path;
            bookmark_properties_arguments_ = bookmark.arguments;
            bookmark_properties_administrator_ = bookmark.run_as_administrator;
            bookmark_properties_type_ = bookmark_display_kind(bookmark);
            bookmark_properties_preview_icon_ = folder_icon_;
            if (bookmark.kind != "group" && BundledIconCatalog::is_reference(bookmark.icon)) {
                bookmark_properties_preview_icon_ = custom_icon(bookmark.icon, 32);
            } else if (const auto *metadata = bookmark_metadata(bookmark); metadata && metadata->pixels.valid()) {
                const auto &pixels = metadata->pixels;
                bookmark_properties_preview_icon_ = slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(pixels.width, pixels.height,
                    reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data())));
            }
            bookmark_properties_visible_ = true;
            push_shell_state();
        });
        app_bridge.on_bookmark_properties_close([this](bool accepted,
            slint::SharedString name, slint::SharedString icon,
            slint::SharedString type, slint::SharedString target,
            slint::SharedString arguments, bool administrator, bool show_name) {
            if (accepted) apply_bookmark_properties(std::string(name),
                std::string(icon), std::string(type), std::string(target),
                std::string(arguments), administrator, show_name);
            bookmark_properties_visible_ = false;
            push_shell_state();
        });
        app_bridge.on_bookmark_properties_browse([this](slint::SharedString current) {
            void *owner = nullptr;
#if defined(_WIN32)
            if (bookmark_properties_window_) owner = (*bookmark_properties_window_)->window().win32_hwnd();
#endif
            std::string error;
            const auto selected = platform::pick_file(platform::FilePickerKind::BookmarkIcon,
                owner, i18n_.text("bookmark.choose_icon"), BundledIconCatalog::is_reference(std::string(current))
                    ? std::filesystem::path{} : path::from_utf8(std::string(current)), error);
            if (!selected) {
                if (!error.empty()) show_toast(i18n_.text(error));
                return current;
            }
            std::stop_source stop;
            const auto pixels = platform::load_bookmark_icon(*selected, {32, 32}, stop.get_token());
            if (!pixels.valid()) {
                show_toast(i18n_.text("bookmark.invalid_icon"));
                return current;
            }
            const auto *raw = reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data());
            slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer(pixels.width, pixels.height, raw);
            bookmark_properties_preview_icon_ = slint::Image(std::move(buffer));
            bookmark_properties_icon_ = path::to_utf8(*selected);
            push_shell_state();
            return slint::SharedString(bookmark_properties_icon_);
        });
        app_bridge.on_bookmark_properties_material([this](slint::SharedString current) {
            open_icon_picker(false, -1, std::string(current));
        });
        app_bridge.on_bookmark_properties_icon_reset([this] {
            set_bookmark_icon_draft("");
            return slint::SharedString{};
        });
        app_bridge.on_icon_picker_filter([this](slint::SharedString query, int category, int variant, int sort) {
            icon_picker_query_ = std::string(query);
            icon_picker_category_ = std::clamp(category, 0, static_cast<int>(icon_categories().size()) - 1);
            icon_picker_variant_ = std::clamp(variant, 0, icon_picker_collection_ == 0 ? 4 : 2);
            icon_picker_sort_ = std::clamp(sort, 0, 1);
            rebuild_icon_picker();
            push_shell_state();
        });
        app_bridge.on_icon_picker_collection_change([this](int collection) {
            icon_picker_collection_ = std::clamp(collection, 0, 1);
            icon_picker_category_ = icon_picker_variant_ = 0;
            icon_picker_query_.clear();
            const auto &catalog = icon_picker_catalog();
            if (!catalog.find(icon_picker_selected_)) icon_picker_selected_.clear();
            rebuild_icon_picker();
            push_shell_state();
        });
        app_bridge.on_item_icon([this](slint::SharedString name, int) {
            return native_item_icon(path::from_utf8(std::string(name)));
        });
        app_bridge.on_icon_picker_image([this](slint::SharedString reference) {
            return custom_icon(std::string(reference), 32);
        });
        app_bridge.on_icon_picker_select([this](slint::SharedString reference) {
            if (find_bundled_icon(std::string(reference))) {
                icon_picker_selected_ = std::string(reference);
                push_shell_state();
            }
        });
        app_bridge.on_icon_picker_close([this](bool accepted) { close_icon_picker(accepted); });
        app_bridge.on_macro_choose_icon([this](int index, bool material) {
            if (index < 0 || static_cast<std::size_t>(index) >= macro_snapshot_.macros.size()) return;
            const auto *entry = find_macro_menu_override(path::to_utf8(macro_snapshot_.macros[index].path));
            const auto current = entry ? entry->icon_path : std::string();
            if (material) { open_icon_picker(true, index, current); return; }
            void *owner = nullptr;
#if defined(_WIN32)
            if (macro_window_) owner = (*macro_window_)->window().win32_hwnd();
#endif
            std::string error;
            const auto selected = platform::pick_file(platform::FilePickerKind::BookmarkIcon, owner,
                i18n_.text("bookmark.choose_icon"), BundledIconCatalog::is_reference(current)
                    ? std::filesystem::path{} : path::from_utf8(current), error);
            if (!selected) { if (!error.empty()) show_toast(error); return; }
            const auto icon = path::to_utf8(*selected);
            if (custom_icon(icon, 32).size().width == 0) {
                show_toast(i18n_.text("bookmark.invalid_icon")); return;
            }
            apply_macro_menu_change(index, [&](MacroMenuOverride &entry) { entry.icon_path = icon; });
        });
        app_bridge.on_bookmark_measured([this](slint::SharedString id, float width) {
            if (!bookmark_model_ || !std::isfinite(width)) return;
            width = std::clamp(width, 10.0f, 180.0f);
            for (std::size_t index = 0; index < bookmark_model_->row_count(); ++index) {
                auto item = bookmark_model_->row_data(index);
                if (item && item->id == id && std::abs(item->bar_width - width) > 0.25f) {
                    item->bar_width = width;
                    bookmark_model_->set_row_data(index, *item);
                    return;
                }
            }
        });
        app_bridge.on_bookmark_organize([this](int pane) {
            begin_bookmark_organizer(pane);
        });
        app_bridge.on_bookmark_organizer_select([this](int index) {
            bookmark_organizer_selected_ = index;
            push_shell_state();
        });
        app_bridge.on_bookmark_organizer_drop([this](slint::SharedString source,
                slint::SharedString target, bool into_group, bool after) {
            drop_organizer_bookmark(std::string(source), std::string(target), into_group, after);
        });
        app_bridge.on_bookmark_organizer_move([this](int from, int to) {
            move_organizer_bookmark(from, to);
        });
        app_bridge.on_bookmark_organizer_indent([this](int direction) {
            indent_selected_bookmark(direction);
        });
        app_bridge.on_bookmark_organizer_add([this](slint::SharedString kind) {
            add_organizer_bookmark(std::string(kind));
        });
        app_bridge.on_bookmark_organizer_new_separator([this](slint::SharedString parent) {
            BookmarkSettings separator;
            separator.id = next_bookmark_id();
            separator.kind = "separator";
            separator.parent_id = std::string(parent);
            settings_.bookmarks.push_back(std::move(separator));
            refresh_bookmarks();
            rebuild_bookmark_organizer_model();
        });
        app_bridge.on_bookmark_organizer_remove([this] {
            remove_selected_organizer_bookmark();
        });
        app_bridge.on_bookmark_organizer_remove_all([this] {
            settings_.bookmarks.clear();
            refresh_bookmarks();
            rebuild_bookmark_organizer_model();
        });
        app_bridge.on_bookmark_organizer_save([this] {
            slint::invoke_from_event_loop([this] { transfer_bookmarks(true); });
        });
        app_bridge.on_bookmark_organizer_load([this] {
            slint::invoke_from_event_loop([this] { transfer_bookmarks(false); });
        });
        app_bridge.on_bookmark_organizer_close([this](bool accepted) {
            close_bookmark_organizer(accepted);
        });
        app_bridge.on_quit_file_user([this](int row) { quit_file_user(row); });
        app_bridge.on_reveal_error_path([this](slint::SharedString text) {
            const auto target = path::from_utf8(std::string(text));
            if (target.empty()) return;
            std::string error;
            if (platform::reveal_item(target, error)) return;
            dialog_message_ += "\n" + i18n_.text(error);
            push_shell_state();
        });
        app_bridge.on_dialog_result([this](bool accepted, slint::SharedString value,
                                           slint::SharedString secondary, bool option) {
            finish_dialog(accepted, std::string(value), std::string(secondary), option);
        });
        app_bridge.on_setting_change([this](slint::SharedString id,
                                            slint::SharedString value) {
            change_setting(std::string(id), std::string(value));
        });
        app_bridge.on_settings_close([this](bool save) { close_settings(save); });
        app_bridge.on_macro_select([this](int index) {
            if (index >= 0
                && static_cast<std::size_t>(index) < macro_snapshot_.macros.size()) {
                macro_selected_ = index;
                rebuild_macro_menu_edit();
                push_shell_state();
            }
        });
        app_bridge.on_macro_set_menu_visible([this](int index, bool visible) {
            apply_macro_menu_change(index,
                [visible](MacroMenuOverride &entry) { entry.visible = visible; });
        });
        app_bridge.on_macro_set_menu_order([this](int index, int direction) {
            move_macro_in_menu(index, direction);
        });
        app_bridge.on_macro_set_menu_category([this](int index,
                                                     slint::SharedString category) {
            apply_macro_menu_change(index, [&](MacroMenuOverride &entry) {
                entry.category = std::string(category);
            });
        });
        app_bridge.on_macro_set_menu_icon([this](int index, slint::SharedString icon) {
            apply_macro_menu_change(index, [&](MacroMenuOverride &entry) {
                entry.icon_path = std::string(icon);
            });
        });
        app_bridge.on_macro_bindings_warning([this](int index, slint::SharedString key, slint::SharedString gesture) {
            return slint::SharedString(macro_binding_warning(index, std::string(key), std::string(gesture)));
        });
        app_bridge.on_macro_shortcut_capture([](slint::SharedString key, bool control, bool shift, bool alt) {
            const auto name = stable_key_name(std::string(key));
            const auto normalized = format_key_stroke({name, control, shift, alt});
            return slint::SharedString(parse_key_stroke(normalized) ? normalized : std::string());
        });
        app_bridge.on_macro_bindings_apply([this](int index, slint::SharedString key, slint::SharedString gesture) {
            const auto warning = macro_binding_warning(index, std::string(key), std::string(gesture));
            if (!warning.empty()) { show_toast(warning); return; }
            const auto parsed_key = parse_key_stroke(std::string(key));
            const auto parsed_gesture = normalize_mouse_gesture(std::string(gesture));
            apply_macro_menu_change(index, [&](MacroMenuOverride &entry) {
                entry.shortcut = parsed_key ? format_key_stroke(*parsed_key) : std::string();
                entry.gesture = parsed_gesture.value_or("");
            });
            refresh_macros(false);
            push_shell_state();
        });
        app_bridge.on_macro_set_menu_description([this](int index,
                                                        slint::SharedString text) {
            apply_macro_menu_change(index, [&](MacroMenuOverride &entry) {
                entry.description_override = std::string(text);
            });
        });
        app_bridge.on_macro_menu_tree_select([this](int index) {
            select_macro_menu_row(index);
        });
        app_bridge.on_macro_menu_tree_move([this](int from, int to) {
            move_macro_menu_row(from, to);
        });
        app_bridge.on_macro_menu_tree_indent([this](int direction) {
            indent_macro_menu_row(direction);
        });
        app_bridge.on_macro_menu_tree_toggle([this](int index) {
            toggle_macro_menu_row(index);
        });
        app_bridge.on_macro_menu_tree_add_category([this] {
            add_macro_menu_category();
        });
        app_bridge.on_macro_menu_tree_rename([this](int index,
                                                    slint::SharedString name) {
            rename_macro_menu_category(index, std::string(name));
        });
        app_bridge.on_macro_run([this](int index) { execute_macro(index); });
        app_bridge.on_macro_rescan([this] { rescan_macros(); });
        app_bridge.on_macro_close([this] {
            icon_picker_visible_ = false;
            macro_visible_ = false;
            push_shell_state();
        });
        app_bridge.on_macro_cancel([this] { cancel_operation(); });
        app_bridge.on_operation_cancel([this] { cancel_operation(); });
        app_bridge.on_transfer_cancel([this](slint::SharedString id) {
            for (auto &[number, job] : transfer_jobs_)
                if (std::to_string(number) == std::string(id)) job->worker.request_stop();
            update_transfer_view();
        });

        auto &tr = window->template global<Tr>();
        tr.on_lookup([this](slint::SharedString key) {
            return slint::SharedString(i18n_.text(std::string(key)));
        });

        const slint::ComponentWeakHandle<Window> weak(window);
        ViewAccess access;
        access.update_folder_icons = [weak](int revision) {
            if (auto locked = weak.lock()) (*locked)->template global<AppBridge>().set_icon_revision(revision);
        };
        access.push = [this, weak] {
            if (auto locked = weak.lock()) {
                auto &bridge = (*locked)->template global<AppBridge>();
                bridge.set_panes(pane_view_model_);
                bridge.set_active_pane(active_pane_);
                bridge.set_pane_count(settings_.pane_count);
                bridge.set_dark_theme(current_theme_.appearance == "dark");
                std::string title = "pbFiler (" PBFILER_VERSION ")";
                if (const auto *tab = active_tab(active_pane_);
                    tab && !tab->directory.empty()) {
                    title += " : " + (path::is_shell_namespace(tab->directory)
                        ? tab->title : path::to_utf8(tab->directory));
                }
                bridge.set_window_title(slint::SharedString(title));
                bridge.set_folder_icon(folder_icon_);
                bridge.set_drives(drive_model_);
                bridge.set_removable_drives(removable_drive_model_);
#if defined(_WIN32)
                bridge.set_windows_platform(true);
#else
                bridge.set_windows_platform(false);
#endif
                bridge.set_drive_bar_visible(settings_.drive_bar_visible);
                bridge.set_bookmark_bar_visible(settings_.bookmark_bar_visible);
                bridge.set_folder_options_visible(folder_options_draft_.has_value());
                bridge.set_folder_options_title(slint::SharedString(i18n_.text("folder_options.title")));
                bridge.set_folder_show_hidden(folder_options_draft_
                    ? (*folder_options_draft_)[0] : settings_.show_hidden_files);
                bridge.set_folder_show_extensions(folder_options_draft_
                    ? (*folder_options_draft_)[1] : settings_.show_file_extensions);
                bridge.set_folder_folders_first(folder_options_draft_
                    ? (*folder_options_draft_)[2] : settings_.folders_first);
                bridge.set_folder_options_revision(folder_options_revision_);
                bridge.set_tab_overflow_mode(
                    slint::SharedString(settings_.tab_overflow_mode));
                bridge.set_tab_width_mode(
                    slint::SharedString(settings_.tab_width_mode));
                bridge.set_reverse_tab_buttons(settings_.reverse_tab_buttons);
                bridge.set_hide_tab_pin(settings_.hide_tab_pin);
                bridge.set_ghost_opacity(settings_.ghost_opacity / 100.0f);
                bridge.set_dialog_visible(dialog_visible_);
                bridge.set_dialog_kind(slint::SharedString(dialog_kind_));
                bridge.set_dialog_title(slint::SharedString(dialog_title_));
                bridge.set_file_error_details(file_error_model_);
                bridge.set_file_quit_pending(file_quit_pending_);
                bridge.set_dialog_message(slint::SharedString(dialog_message_));
                bridge.set_dialog_input(slint::SharedString(dialog_input_));
                bridge.set_dialog_input_visible(dialog_input_visible_);
                bridge.set_dialog_secondary_input(slint::SharedString(dialog_secondary_input_));
                bridge.set_dialog_secondary_visible(dialog_secondary_visible_);
                bridge.set_dialog_secondary_placeholder(
                    slint::SharedString(dialog_secondary_placeholder_));
                bridge.set_dialog_option_label(slint::SharedString(dialog_option_label_));
                bridge.set_dialog_option_visible(dialog_option_visible_);
                bridge.set_dialog_option_checked(dialog_option_checked_);
                bridge.set_settings_visible(settings_visible_);
                bridge.set_settings_title(slint::SharedString(settings_title_));
                bridge.set_settings_rows(settings_rows_model_);
                bridge.set_column_settings_visible(column_settings_visible_);
                bridge.set_column_settings_title(slint::SharedString(
                    i18n_.text("column.settings_title")));
                bridge.set_column_settings_columns(column_settings_model_);
                bridge.set_column_settings_selected(column_settings_selected_);
                bridge.set_bookmark_organizer_visible(bookmark_organizer_visible_);
                bridge.set_bookmark_transfer_status(slint::SharedString(bookmark_transfer_status_));
                bridge.set_bookmark_import_busy(bookmark_import_busy_);
                bridge.set_bookmark_organizer_title(slint::SharedString(
                    i18n_.text("bookmark.organize")));
                bridge.set_bookmark_organizer_rows(bookmark_organizer_model_);
                bridge.set_bookmark_organizer_selected(bookmark_organizer_selected_);
                bridge.set_bookmark_properties_visible(bookmark_properties_visible_);
                bridge.set_bookmark_properties_title(slint::SharedString(
                    i18n_.text("bookmark.properties")));
                bridge.set_bookmark_properties_name(slint::SharedString(bookmark_properties_name_));
                bridge.set_bookmark_properties_show_name(bookmark_properties_show_name_);
                bridge.set_bookmark_properties_icon(slint::SharedString(bookmark_properties_icon_));
                bridge.set_bookmark_properties_type(slint::SharedString(bookmark_properties_type_));
                bridge.set_bookmark_properties_path(slint::SharedString(bookmark_properties_path_));
                bridge.set_bookmark_properties_arguments(slint::SharedString(bookmark_properties_arguments_));
                bridge.set_bookmark_properties_administrator(bookmark_properties_administrator_);
                bridge.set_bookmark_properties_preview_icon(bookmark_properties_preview_icon_);
                bridge.set_icon_picker_visible(icon_picker_visible_);
                bridge.set_icon_picker_rows(icon_picker_rows_model_);
                bridge.set_icon_picker_selected(slint::SharedString(icon_picker_selected_));
                bridge.set_icon_picker_status(slint::SharedString(icon_picker_status_));
                bridge.set_icon_picker_query(slint::SharedString(icon_picker_query_));
                bridge.set_icon_picker_category(icon_picker_category_);
                bridge.set_icon_picker_variant(icon_picker_variant_);
                bridge.set_icon_picker_sort(icon_picker_sort_);
                bridge.set_icon_picker_collection(icon_picker_collection_);

                bridge.set_macros(macro_rows_model_);
                bridge.set_macro_menu_flat_items(macro_menu_flat_model_);
                bridge.set_macro_menu_groups(macro_menu_group_model_);
                bridge.set_macro_menu_edit(macro_menu_edit_model_);
                bridge.set_macro_menu_tree_rows(macro_menu_tree_model_);
                bridge.set_macro_menu_tree_selected(macro_menu_tree_selected_);
                bridge.set_macro_visible(macro_visible_);
                bridge.set_macro_title(slint::SharedString(macro_title_));
                bridge.set_macro_status(slint::SharedString(macro_status_));
                bridge.set_macro_selected(macro_selected_);
                bridge.set_macro_running(macro_running_);
                bridge.set_macro_can_run(macro_can_run());
                bridge.set_operation_visible(operation_visible_);
                bridge.set_operation_title(slint::SharedString(operation_title_));
                bridge.set_operation_message(slint::SharedString(operation_message_));
                bridge.set_operation_progress(operation_progress_);
                bridge.set_operation_indeterminate(operation_indeterminate_);
                bridge.set_operation_cancellable(operation_cancellable_);
                bridge.set_transfers(transfer_model_);
                bridge.set_toast_text(slint::SharedString(toast_text_));
                bridge.set_toast_visible(toast_visible_);
                if (!native_menu_loop_active_) {
                    auto &translation = (*locked)->template global<Tr>();
                    translation.set_revision(translation_revision_);
                }
            }
        };
        access.push_native_menu = [this, weak] {
            if (auto locked = weak.lock()) {
                auto &bridge = (*locked)->template global<AppBridge>();
                bridge.set_native_menu_pane_count(native_menu_pane_count_);
                bridge.set_native_menu_drive_bar_visible(
                    native_menu_drive_bar_visible_);
                bridge.set_native_menu_bookmark_bar_visible(
                    native_menu_bookmark_bar_visible_);
                bridge.set_native_menu_macro_flat_items(
                    native_menu_macro_flat_model_);
                bridge.set_native_menu_macro_groups(
                    native_menu_macro_group_model_);
                bridge.set_native_menu_removable_drives(
                    native_menu_removable_drive_model_);
                auto &translation = (*locked)->template global<Tr>();
                translation.set_revision(native_menu_translation_revision_);
            }
        };
        access.apply_theme = [this, weak](const ThemeData &theme) {
            if (auto locked = weak.lock()) {
                apply_theme_to(*locked, theme);
            }
        };
        views_.push_back(std::move(access));
        views_.back().apply_theme(current_theme_);
        views_.back().push();
        if (native_menu_applied_revision_ == 0) sync_native_menu_state(true);
        else if (views_.back().push_native_menu) views_.back().push_native_menu();
    }

    template <typename Window>
    void apply_theme_to(slint::ComponentHandle<Window> window, const ThemeData &theme)
    {
        auto &palette = window->template global<Pal>();
        palette.set_window_bg(theme_color(theme, "window.bg"));
        palette.set_surface(theme_color(theme, "surface"));
        palette.set_surface_sunken(theme_color(theme, "surface.sunken"));
        palette.set_sidebar_bg(theme_color(theme, "sidebar.bg"));
        palette.set_toolbar_bg(theme_color(theme, "toolbar.bg"));
        palette.set_input_bg(theme_color(theme, "input.bg"));
        palette.set_border(theme_color(theme, "border"));
        palette.set_border_strong(theme_color(theme, "border.strong"));
        palette.set_accent_line(theme_color(theme, "accent.line",
            theme.appearance == "dark" ? "#639ED8" : "#3479BD"));
        palette.set_selected_border(theme_color(theme, "selected.border",
            theme.appearance == "dark" ? "#F2F4F7" : "#202329"));
        palette.set_text_primary(theme_color(theme, "text.primary"));
        palette.set_text_secondary(theme_color(theme, "text.secondary"));
        palette.set_text_muted(theme_color(theme, "text.muted"));
        palette.set_accent(theme_color(theme, "accent"));
        palette.set_accent_hover(theme_color(theme, "accent.hover"));
        palette.set_list_bg(theme_color(theme, "list.bg"));
        palette.set_file_list_bg(theme_color(theme, "file-list.bg",
            theme_color(theme, "list.bg")));
        palette.set_list_text(theme_color(theme, "list.text"));
        palette.set_list_secondary(theme_color(theme, "list.text.secondary",
            theme_color(theme, "text.secondary")));
        palette.set_list_muted(theme_color(theme, "list.text.muted",
            theme_color(theme, "text.muted")));
        palette.set_row_alt(theme_color(theme, "list.row.alt"));
        palette.set_row_hover(theme_color(theme, "list.row.hover"));
        palette.set_file_row_hover(theme_color(theme, "file-list.row.hover",
            theme_color(theme, "list.row.hover")));
        palette.set_selected(theme_color(theme, "list.selected"));
        palette.set_selected_text(theme_color(theme, "list.selected.text"));
        palette.set_danger(theme_color(theme, "danger"));
        palette.set_warning(theme_color(theme, "warning"));
        palette.set_success(theme_color(theme, "success"));
        palette.set_shadow(theme_color(theme, "shadow"));
        palette.set_clear(theme_color(theme, "clear", "#00000000"));

        auto &metrics = window->template global<Metrics>();
        const float font_size = static_cast<float>(std::max(13.0,
            std::max<double>(settings_.font_size, theme_metric(theme, "font.size", 13))));
        float density_delta = settings_.density == "compact" ? -2.0f
            : settings_.density == "relaxed" ? 6.0f : 0.0f;
        metrics.set_font_size(font_size);
        metrics.set_row_height(static_cast<float>(std::max(24.0,
            theme_metric(theme, "row.height", 28) + density_delta)));
        metrics.set_toolbar_height(static_cast<float>(theme_metric(theme, "toolbar.height", 42)));
        metrics.set_tab_height(static_cast<float>(theme_metric(theme, "tab.height", 32)));
        metrics.set_status_height(static_cast<float>(theme_metric(theme, "status.height", 26)));
        metrics.set_sidebar_width(static_cast<float>(theme_metric(theme, "sidebar.width", 220)));
        metrics.set_radius(static_cast<float>(theme_metric(theme, "radius", 7)));
        metrics.set_spacing(static_cast<float>(theme_metric(theme, "spacing", 8)));
        metrics.set_border_width(static_cast<float>(theme_metric(theme, "border.width", 1)));
        if (const auto font = theme.fonts.find("ui"); font != theme.fonts.end()) {
            metrics.set_font_family(slint::SharedString(font->second));
        }

#if defined(_WIN32)
        platform::apply_native_window_theme(window->window().win32_hwnd(),
                                            theme.appearance == "dark");
        update_native_window_chrome(static_cast<HWND>(window->window().win32_hwnd()), theme);
#elif defined(__APPLE__)
        platform::apply_native_window_theme(window->window().appkit_view(),
                                            theme.appearance == "dark");
#endif

    }

    bool valid_pane(int pane) const { return pane >= 0 && pane < 4; }

    void emit_script_event(script::EventKind kind,
                           std::optional<script::ObjectId> pane = std::nullopt,
                           std::optional<script::ObjectId> tab = std::nullopt,
                           script::ValueObject data = {})
    {
        if (!application_services_) return;
        script::EventPayload payload;
        payload.kind = kind;
        payload.pane = pane;
        payload.tab = tab;
        payload.data = std::move(data);
        application_services_->emit(std::move(payload));
    }

    TabState *active_tab(int pane)
    {
        return valid_pane(pane) ? panes_[pane].active_tab() : nullptr;
    }

    std::optional<std::pair<int, std::size_t>> locate_tab(
        script::ObjectId id) const
    {
        for (int pane = 0; pane < 4; ++pane) {
            const auto &tabs = panes_[pane].tabs();
            for (std::size_t index = 0; index < tabs.size(); ++index) {
                if (tabs[index].id == id) return std::pair{pane, index};
            }
        }
        return std::nullopt;
    }

    void initialize_models()
    {
        pane_view_model_ = std::make_shared<slint::VectorModel<PaneData>>();
        settings_rows_model_ = std::make_shared<slint::VectorModel<SettingRow>>();
        macro_rows_model_ = std::make_shared<slint::VectorModel<MacroRow>>();
        macro_menu_flat_model_ = std::make_shared<slint::VectorModel<MacroMenuItem>>();
        macro_menu_group_model_ = std::make_shared<slint::VectorModel<MacroMenuGroup>>();
        native_menu_macro_flat_model_ =
            std::make_shared<slint::VectorModel<MacroMenuItem>>();
        native_menu_macro_group_model_ =
            std::make_shared<slint::VectorModel<MacroMenuGroup>>();
        macro_menu_edit_model_ = std::make_shared<slint::VectorModel<MacroMenuEdit>>();
        macro_menu_tree_model_ =
            std::make_shared<slint::VectorModel<MacroMenuTreeRow>>();
        bookmark_model_ = std::make_shared<slint::VectorModel<BookmarkInfo>>();
        drive_model_ = std::make_shared<slint::VectorModel<DriveInfo>>();
        removable_drive_model_ = std::make_shared<slint::VectorModel<DriveInfo>>();
        native_menu_removable_drive_model_ =
            std::make_shared<slint::VectorModel<DriveInfo>>();
        column_model_ = std::make_shared<slint::VectorModel<ColumnInfo>>();
        column_settings_model_ = std::make_shared<slint::VectorModel<ColumnInfo>>();
        bookmark_organizer_model_ =
            std::make_shared<slint::VectorModel<BookmarkOrganizerRow>>();
        for (auto &bookmark : settings_.bookmarks) {
            if (bookmark.id.empty()) bookmark.id = "bookmark-" + std::to_string(++bookmark_sequence_);
        }
        // Seed the sequence from the highest numeric suffix actually in use,
        // not just the bookmark count: after enough add/delete cycles across
        // sessions the count can fall behind an id still present in the
        // list, and a freshly generated id would collide with it (making an
        // unrelated bookmark or group vanish alongside whatever the new id
        // was meant to name).
        for (const auto &bookmark : settings_.bookmarks) {
            if (!bookmark.id.starts_with("bookmark-")) continue;
            try {
                const auto suffix = std::stoull(bookmark.id.substr(9));
                bookmark_sequence_ = std::max(bookmark_sequence_,
                    static_cast<std::size_t>(suffix));
            } catch (...) {
            }
        }
        // Repair any duplicate ids already baked into settings.json from a
        // past run of the collision above: the first bookmark with a given
        // id keeps it, every later one is reassigned a fresh id (and, if it
        // was some other bookmark's parent, its children are repointed).
        {
            std::unordered_set<std::string> seen_ids;
            std::unordered_map<std::string, std::string> reassigned;
            for (auto &bookmark : settings_.bookmarks) {
                if (seen_ids.insert(bookmark.id).second) continue;
                const auto fresh_id = "bookmark-" + std::to_string(++bookmark_sequence_);
                reassigned[bookmark.id] = fresh_id;
                bookmark.id = fresh_id;
                seen_ids.insert(fresh_id);
            }
            if (!reassigned.empty()) {
                for (auto &bookmark : settings_.bookmarks) {
                    if (const auto found = reassigned.find(bookmark.parent_id);
                        found != reassigned.end()) {
                        bookmark.parent_id = found->second;
                    }
                }
            }
        }
        rebuild_bookmark_model();
        rebuild_column_model(settings_.columns, column_model_);
        for (int pane = 0; pane < 4; ++pane) {
            row_models_[pane] = make_file_row_model(pane);
            tab_models_[pane] = std::make_shared<slint::VectorModel<TabInfo>>();
            crumb_models_[pane] = std::make_shared<slint::VectorModel<Crumb>>();
            sidebar_models_[pane] = std::make_shared<slint::VectorModel<SidebarEntry>>();

            if (pane < static_cast<int>(settings_.panes.size())) {
                sidebar_states_[pane].visible = settings_.panes[pane].sidebar_visible;
                sidebar_states_[pane].mode = settings_.panes[pane].sidebar_mode;
                sidebar_states_[pane].width = settings_.panes[pane].sidebar_width;
            }
            if (settings_.startup_sidebar_mode == "show") {
                sidebar_states_[pane].visible = true;
            } else if (settings_.startup_sidebar_mode == "hide") {
                sidebar_states_[pane].visible = false;
            }

            // "none"/"fixed_split" intentionally skip restoring saved tabs;
            // "locked"/"last_split" restore them as before. A true
            // fixed-split snapshot (distinct from "last_split") is not
            // captured anywhere yet, so both aliases currently share the
            // nearest existing behavior.
            const bool restore_saved_tabs = settings_.startup_tab_mode != "none"
                && settings_.startup_tab_mode != "fixed_split";
            bool restored = false;
            if (restore_saved_tabs && pane < static_cast<int>(settings_.panes.size())) {
                const auto &saved = settings_.panes[pane];
                for (const auto &tab : saved.tabs) {
                    auto directory = path::from_utf8(tab.path);
                    if (!directory.empty()) {
                        auto &created = panes_[pane].new_tab(directory);
                        created.filter = tab.filter;
                        created.pinned = tab.pinned;
                        created.color = tab.color;
                        created.files.set_filter(tab.filter);
                        restored = true;
                    }
                }
                if (restored) {
                    panes_[pane].activate(static_cast<std::size_t>(std::clamp(
                        saved.active_tab, 0, static_cast<int>(panes_[pane].tabs().size()) - 1)));
                }
            }
            if (!restored) {
                std::filesystem::path initial;
                if (pane == 0 && !options_.initial_path.empty()) {
                    initial = options_.initial_path;
                } else if (settings_.startup_folder_mode == "fixed_folder"
                    && !settings_.startup_folder_path.empty()
                    ) {
                    initial = path::from_utf8(settings_.startup_folder_path);
                } else if (pane < static_cast<int>(settings_.panes.size())
                    && !settings_.panes[pane].tabs.empty()) {
                    const auto last_closed = path::from_utf8(
                        settings_.panes[pane].tabs.back().path);
                    initial = !last_closed.empty() ? last_closed : platform::home_directory();
                } else {
                    initial = platform::home_directory();
                }
                panes_[pane].new_tab(initial);
            }
            PaneData data{};
            data.index = pane;
            data.rows = row_models_[pane];
            data.columns = column_model_;
            data.tabs = tab_models_[pane];
            data.crumbs = crumb_models_[pane];
            data.bookmarks = bookmark_model_;
            pane_view_model_->push_back(data);
            update_pane_view(pane);
        }
        // Explicit launch targets take precedence over the restored session.
        // Preserve the other tabs, but display the folder requested by Shell.
        if (!options_.initial_path.empty()) {
            if (const auto found = find_folder_tab(
                    std::span<const PaneModel>(panes_.data(), settings_.pane_count), 0, options_.initial_path)) {
                active_pane_ = found->first;
                panes_[active_pane_].activate(found->second);
            } else if (!panes_[0].full()) {
                panes_[0].new_tab(options_.initial_path);
            } else if (auto *tab = active_tab(0)) {
                tab->navigate(options_.initial_path);
            }
            update_pane_view(active_pane_);
        }
    }

    static std::optional<script::EngineFactory> optional_python_factory(
        std::string configured_runtime)
    {
        return script::EngineFactory(
            [configured_runtime = std::move(configured_runtime)]() mutable {
                script::PythonEngineOptions options;
                if (!configured_runtime.empty()) {
                    options.configured_runtime = configured_runtime;
                }
                return script::make_python_engine(std::move(options));
            });
    }

    void register_python_factory()
    {
        if (!script_host_) return;
        if (auto factory = optional_python_factory(settings_.python_runtime)) {
            // A running/initialized interpreter intentionally keeps its
            // original runtime. A changed explicit path applies before the
            // first Python macro, or on the next application start.
            script_host_->register_engine(script::ScriptLanguage::Python,
                                          std::move(*factory));
        }
    }

    bool macro_is_from_user_root(const std::filesystem::path &macro) const
    {
        std::error_code error;
        auto candidate = std::filesystem::weakly_canonical(macro, error);
        if (error) candidate = std::filesystem::absolute(macro, error).lexically_normal();
        error.clear();
        auto root = std::filesystem::weakly_canonical(user_directory_ / "macros", error);
        if (error) root = std::filesystem::absolute(
            user_directory_ / "macros", error).lexically_normal();
        auto relative = candidate.lexically_relative(root);
        return !relative.empty() && *relative.begin() != "..";
    }

    static std::string macro_diagnostics_text(
        const script::MacroDescriptor &descriptor)
    {
        std::string result;
        for (const auto &diagnostic : descriptor.diagnostics) {
            if (!result.empty()) result += "\n";
            if (diagnostic.line) {
                result += std::to_string(diagnostic.line) + ": ";
            }
            result += diagnostic.message;
        }
        return result;
    }

    void refresh_macros(bool notify)
    {
        if (!macro_registry_) return;
        macro_snapshot_ = macro_registry_->scan();
        macro_shortcuts_.clear();
        macro_gesture_lookup_.clear();
        std::vector<MacroRow> rows;
        rows.reserve(macro_snapshot_.macros.size());
        for (const auto &macro : macro_snapshot_.macros) {
            MacroRow row{};
            row.name = slint::SharedString(macro.name);
            row.description = slint::SharedString(macro.description);
            row.language = slint::SharedString(script::language_name(macro.language));
            row.menu = slint::SharedString(macro.menu);
            row.path = slint::SharedString(path::to_utf8(macro.path));
            row.enabled = macro.enabled && script_host_
                && script_host_->has_engine(macro.language)
                && !(macro.language == script::ScriptLanguage::Python
                     && python_unavailable_);
            row.user_macro = macro_is_from_user_root(macro.path);
            auto diagnostic = macro_diagnostics_text(macro);
            if (macro.language == script::ScriptLanguage::Python
                && python_unavailable_) {
                if (!diagnostic.empty()) diagnostic += "\n";
                diagnostic += i18n_.format("macro.python_unavailable",
                    {python_unavailable_error_});
            }
            const auto *override = find_macro_menu_override(path::to_utf8(macro.path));
            const auto key = override && override->shortcut ? *override->shortcut : macro.key;
            std::optional<KeyStroke> shortcut;
            if (!key.empty()) {
                shortcut = parse_key_stroke(key);
                if (shortcut) {
                    row.shortcut = slint::SharedString(format_key_stroke(*shortcut));
                } else {
                    row.shortcut = slint::SharedString(key);
                    if (!diagnostic.empty()) diagnostic += "\n";
                    diagnostic += i18n_.text("macro.invalid_shortcut");
                }
            }
            if (override && !override->gesture.empty() && row.enabled) {
                if (const auto gesture = normalize_mouse_gesture(override->gesture); gesture && !gesture->empty())
                    macro_gesture_lookup_.try_emplace(*gesture, rows.size());
            }
            row.diagnostic = slint::SharedString(diagnostic);
            macro_shortcuts_.push_back(std::move(shortcut));
            rows.push_back(std::move(row));
        }
        macro_rows_model_->set_vector(std::move(rows));

        macro_shortcut_lookup_.clear();
        for (std::size_t index = 0; index < macro_shortcuts_.size(); ++index) {
            if (!macro_shortcuts_[index]
                || !macro_snapshot_.macros[index].enabled
                || (macro_snapshot_.macros[index].language
                        == script::ScriptLanguage::Python
                    && python_unavailable_)) {
                continue;
            }
            const auto key = format_key_stroke(*macro_shortcuts_[index]);
            const auto found = macro_shortcut_lookup_.find(key);
            if (found == macro_shortcut_lookup_.end()
                || (macro_is_from_user_root(macro_snapshot_.macros[index].path)
                    && !macro_is_from_user_root(
                        macro_snapshot_.macros[found->second].path))) {
                macro_shortcut_lookup_[key] = index;
            }
        }
        if (macro_selected_ >= static_cast<int>(macro_snapshot_.macros.size())) {
            macro_selected_ = macro_snapshot_.macros.empty() ? -1 : 0;
        } else if (macro_selected_ < 0 && !macro_snapshot_.macros.empty()) {
            macro_selected_ = 0;
        }
        macro_status_ = i18n_.format("macro.scan_summary",
            {std::to_string(macro_snapshot_.macros.size()),
             std::to_string(macro_snapshot_.diagnostics.size())});
        if (notify) {
            show_toast(macro_status_);
        }
        rebuild_macro_menu_groups();
        push_shell_state();
    }

    // --- Macro dropdown menu configuration -------------------------------

    MacroMenuOverride *find_macro_menu_override(const std::string &path)
    {
        for (auto &entry : settings_.macro_menu_overrides) {
            if (entry.path == path) return &entry;
        }
        return nullptr;
    }

    const MacroMenuOverride *find_macro_menu_override(const std::string &path) const
    {
        for (const auto &entry : settings_.macro_menu_overrides) {
            if (entry.path == path) return &entry;
        }
        return nullptr;
    }

    MacroMenuOverride &macro_menu_override_for(std::size_t index)
    {
        const auto key = path::to_utf8(macro_snapshot_.macros[index].path);
        if (auto *existing = find_macro_menu_override(key)) return *existing;
        MacroMenuOverride created;
        created.path = key;
        created.order = static_cast<int>(index);
        settings_.macro_menu_overrides.push_back(std::move(created));
        return settings_.macro_menu_overrides.back();
    }

    // Category of a macro: the override wins, otherwise the first segment of
    // the macro's own "@menu" tag ("Tools/Diagnostics" -> "Tools").
    std::string macro_menu_category(std::size_t index) const
    {
        const auto &macro = macro_snapshot_.macros[index];
        if (const auto *entry = find_macro_menu_override(path::to_utf8(macro.path))) {
            // The sentinel records "the user deliberately moved this to the top
            // level"; a plain empty string still falls through to the "@menu"
            // tag so freshly created rows keep the default behaviour.
            if (entry->category == macro_menu_root_sentinel()) return {};
            if (!entry->category.empty()) return entry->category;
        }
        return macro_menu_tag_category(index);
    }

    static const char *macro_menu_root_sentinel() { return "$root"; }
    static const char *macro_menu_category_prefix() { return "$category:"; }

    // Empty categories have no macro to hang off, so each category owns a
    // placeholder override row keyed by "$category:<name>". Its `order` is the
    // category's position in the menu, and because it is a normal override it
    // is persisted verbatim and survives a restart.
    static bool is_macro_category_entry(const MacroMenuOverride &entry)
    {
        return entry.path.rfind(macro_menu_category_prefix(), 0) == 0;
    }

    static std::string macro_category_entry_name(const MacroMenuOverride &entry)
    {
        return entry.path.substr(std::string(macro_menu_category_prefix()).size());
    }

    MacroMenuOverride &macro_menu_category_override(const std::string &name)
    {
        const auto key = std::string(macro_menu_category_prefix()) + name;
        if (auto *existing = find_macro_menu_override(key)) return *existing;
        MacroMenuOverride created;
        created.path = key;
        created.category = name;
        created.order = static_cast<int>(settings_.macro_menu_overrides.size());
        settings_.macro_menu_overrides.push_back(std::move(created));
        return settings_.macro_menu_overrides.back();
    }

    // Every category that exists, in menu order. Categories that only a macro's
    // "@menu" tag mentions get a placeholder created on the spot so ordering is
    // uniform no matter where the category came from.
    std::vector<std::string> macro_menu_categories()
    {
        for (std::size_t index = 0; index < macro_snapshot_.macros.size(); ++index) {
            const auto category = macro_menu_category(index);
            if (!category.empty()) macro_menu_category_override(category);
        }
        std::vector<const MacroMenuOverride *> entries;
        for (const auto &entry : settings_.macro_menu_overrides) {
            if (is_macro_category_entry(entry)) entries.push_back(&entry);
        }
        std::stable_sort(entries.begin(), entries.end(),
            [](const MacroMenuOverride *left, const MacroMenuOverride *right) {
                return left->order < right->order;
            });
        std::vector<std::string> names;
        names.reserve(entries.size());
        for (const auto *entry : entries) {
            names.push_back(macro_category_entry_name(*entry));
        }
        return names;
    }

    std::string macro_menu_tag_category(std::size_t index) const
    {
        const auto &menu = macro_snapshot_.macros[index].menu;
        const auto slash = menu.find('/');
        return slash == std::string::npos ? menu : menu.substr(0, slash);
    }

    int macro_menu_order(std::size_t index) const
    {
        const auto &macro = macro_snapshot_.macros[index];
        if (const auto *entry = find_macro_menu_override(path::to_utf8(macro.path))) {
            return entry->order;
        }
        return static_cast<int>(index);
    }

    bool macro_menu_visible(std::size_t index) const
    {
        const auto &macro = macro_snapshot_.macros[index];
        if (const auto *entry = find_macro_menu_override(path::to_utf8(macro.path))) {
            return entry->visible;
        }
        return true;
    }

    // Indices (into macro_snapshot_.macros) that belong to `category`, ordered
    // the same way the dropdown menu orders them.
    std::vector<std::size_t> macro_menu_category_members(
        const std::string &category) const
    {
        std::vector<std::size_t> members;
        for (std::size_t index = 0; index < macro_snapshot_.macros.size(); ++index) {
            if (macro_menu_category(index) == category) members.push_back(index);
        }
        std::stable_sort(members.begin(), members.end(),
            [this](std::size_t left, std::size_t right) {
                return macro_menu_order(left) < macro_menu_order(right);
            });
        return members;
    }

    MacroMenuItem make_macro_menu_item(std::size_t index) const
    {
        const auto &macro = macro_snapshot_.macros[index];
        const auto *entry = find_macro_menu_override(path::to_utf8(macro.path));
        MacroMenuItem item;
        item.label = slint::SharedString(macro.name);
        std::string description = macro.description;
        if (entry && !entry->description_override.empty()) {
            description = entry->description_override;
        }
        item.description = slint::SharedString(description);
        item.has_icon = false;
        if (entry && !entry->icon_path.empty()) {
            auto image = custom_icon(entry->icon_path, 20);
            if (image.size().width > 0 && image.size().height > 0) {
                item.icon = std::move(image);
                item.has_icon = true;
            }
        }
        item.macro_index = static_cast<int>(index);
        item.enabled = index < static_cast<std::size_t>(macro_rows_model_->row_count())
            ? macro_rows_model_->row_data(index)->enabled : macro.enabled;
        return item;
    }

    void rebuild_macro_menu_groups()
    {
        if (!macro_menu_flat_model_ || !macro_menu_group_model_) return;

        // The tree editor owns the category order (one placeholder override per
        // category), so the live menu simply follows it.
        const auto categories = macro_menu_categories();
        std::vector<MacroMenuItem> flat;

        for (const auto index : macro_menu_category_members("")) {
            if (macro_menu_visible(index)) flat.push_back(make_macro_menu_item(index));
        }

        std::vector<MacroMenuGroup> groups;
        groups.reserve(categories.size());
        for (const auto &category : categories) {
            std::vector<MacroMenuItem> items;
            for (const auto index : macro_menu_category_members(category)) {
                if (macro_menu_visible(index)) {
                    items.push_back(make_macro_menu_item(index));
                }
            }
            if (items.empty()) continue;
            MacroMenuGroup group;
            group.label = slint::SharedString(category);
            group.items = std::make_shared<slint::VectorModel<MacroMenuItem>>(
                std::move(items));
            groups.push_back(std::move(group));
        }

        macro_menu_flat_model_->set_vector(std::move(flat));
        macro_menu_group_model_->set_vector(std::move(groups));
        mark_native_menu_models_changed();
        rebuild_macro_menu_edit();
        rebuild_macro_menu_tree();
    }

    // --- Macro menu tree editor (drag & drop) ----------------------------
    // Mirrors the bookmark organizer: a flat row list carrying a `depth`, moved
    // around with bookmark-organizer-style from/to indices.

    void rebuild_macro_menu_tree()
    {
        if (!macro_menu_tree_model_) return;
        std::vector<MacroMenuTreeRow> rows;
        macro_menu_tree_ids_.clear();
        const auto append_macro = [&](std::size_t index, int depth) {
            const auto &macro = macro_snapshot_.macros[index];
            MacroMenuTreeRow row;
            row.id = slint::SharedString("macro:" + path::to_utf8(macro.path));
            row.title = slint::SharedString(macro.name);
            row.kind = slint::SharedString("macro");
            row.depth = depth;
            row.visible = macro_menu_visible(index);
            row.macro_index = static_cast<int>(index);
            macro_menu_tree_ids_.push_back(std::string(row.id));
            rows.push_back(std::move(row));
        };
        for (const auto index : macro_menu_category_members("")) append_macro(index, 0);
        for (const auto &category : macro_menu_categories()) {
            MacroMenuTreeRow row;
            row.id = slint::SharedString("category:" + category);
            row.title = slint::SharedString(category);
            row.kind = slint::SharedString("category");
            row.depth = 0;
            row.visible = true;
            row.macro_index = -1;
            macro_menu_tree_ids_.push_back(std::string(row.id));
            rows.push_back(std::move(row));
            for (const auto index : macro_menu_category_members(category)) {
                append_macro(index, 1);
            }
        }
        macro_menu_tree_model_->set_vector(std::move(rows));

        // Selection follows the row identity, not its position.
        const auto found = std::find(macro_menu_tree_ids_.begin(),
            macro_menu_tree_ids_.end(), macro_menu_tree_selected_id_);
        macro_menu_tree_selected_ = found == macro_menu_tree_ids_.end() ? -1
            : static_cast<int>(found - macro_menu_tree_ids_.begin());
    }

    std::optional<MacroMenuTreeRow> macro_menu_tree_row(int index) const
    {
        if (!macro_menu_tree_model_ || index < 0
            || index >= static_cast<int>(macro_menu_tree_model_->row_count())) {
            return std::nullopt;
        }
        return macro_menu_tree_model_->row_data(index);
    }

    void select_macro_menu_row(int index)
    {
        const auto row = macro_menu_tree_row(index);
        if (!row) return;
        macro_menu_tree_selected_ = index;
        macro_menu_tree_selected_id_ = macro_menu_tree_ids_[
            static_cast<std::size_t>(index)];
        if (row->macro_index >= 0) {
            macro_selected_ = row->macro_index;
            rebuild_macro_menu_edit();
        }
        push_shell_state();
    }

    void toggle_macro_menu_row(int index)
    {
        const auto row = macro_menu_tree_row(index);
        if (!row || row->macro_index < 0) return;
        const bool next = !macro_menu_visible(static_cast<std::size_t>(row->macro_index));
        apply_macro_menu_change(row->macro_index,
            [next](MacroMenuOverride &entry) { entry.visible = next; });
    }

    // Dropping onto a category row makes the macro a child of that category;
    // dropping onto a macro row reorders inside that macro's category.
    void move_macro_menu_row(int from, int to)
    {
        const auto source = macro_menu_tree_row(from);
        const auto target = macro_menu_tree_row(to);
        if (!source || !target || from == to) return;
        const std::string target_category = target->kind == "category"
            ? std::string(target->title)
            : (target->macro_index >= 0
                ? macro_menu_category(static_cast<std::size_t>(target->macro_index))
                : std::string());

        if (source->kind == "category") {
            const std::string name(source->title);
            if (target_category.empty() || target_category == name) return;
            auto names = macro_menu_categories();
            const auto old_position = std::find(names.begin(), names.end(), name);
            if (old_position == names.end()) return;
            names.erase(old_position);
            const auto insertion = std::find(names.begin(), names.end(), target_category);
            names.insert(insertion, name);
            for (std::size_t slot = 0; slot < names.size(); ++slot) {
                macro_menu_category_override(names[slot]).order =
                    static_cast<int>(slot);
            }
        } else {
            if (source->macro_index < 0) return;
            const auto index = static_cast<std::size_t>(source->macro_index);
            const auto old_category = macro_menu_category(index);
            auto members = macro_menu_category_members(target_category);
            members.erase(std::remove(members.begin(), members.end(), index),
                          members.end());
            std::size_t insertion = members.size();
            if (target->kind == "category") {
                insertion = 0;
            } else if (target->macro_index >= 0) {
                const auto position = std::find(members.begin(), members.end(),
                    static_cast<std::size_t>(target->macro_index));
                if (position != members.end()) {
                    insertion = static_cast<std::size_t>(position - members.begin());
                }
            }
            members.insert(members.begin()
                + static_cast<std::ptrdiff_t>(insertion), index);
            macro_menu_override_for(index).category = target_category.empty()
                ? std::string(macro_menu_root_sentinel()) : target_category;
            for (std::size_t slot = 0; slot < members.size(); ++slot) {
                macro_menu_override_for(members[slot]).order =
                    static_cast<int>(slot);
            }
            if (old_category != target_category) {
                normalize_macro_menu_orders(old_category);
            }
        }

        macro_menu_tree_selected_id_ = std::string(source->id);
        rebuild_macro_menu_groups();
        save_settings();
        push_shell_state();
    }

    // "→" adopts the nearest category above, "←" returns to the top level.
    void indent_macro_menu_row(int direction)
    {
        const auto row = macro_menu_tree_row(macro_menu_tree_selected_);
        if (!row || row->macro_index < 0 || direction == 0) return;
        const auto index = static_cast<std::size_t>(row->macro_index);
        const auto old_category = macro_menu_category(index);
        std::string target_category;
        if (direction < 0) {
            if (old_category.empty()) return;
        } else {
            for (int scan = macro_menu_tree_selected_ - 1; scan >= 0; --scan) {
                const auto candidate = macro_menu_tree_row(scan);
                if (candidate && candidate->kind == "category") {
                    target_category = std::string(candidate->title);
                    break;
                }
            }
            if (target_category.empty() || target_category == old_category) return;
        }
        macro_menu_override_for(index).category = target_category.empty()
            ? std::string(macro_menu_root_sentinel()) : target_category;
        normalize_macro_menu_orders(old_category);
        normalize_macro_menu_orders(target_category);
        macro_menu_tree_selected_id_ = std::string(row->id);
        rebuild_macro_menu_groups();
        save_settings();
        push_shell_state();
    }

    void add_macro_menu_category()
    {
        const auto existing = macro_menu_categories();
        const auto base = i18n_.text("macro.menu_new_category");
        std::string name = base;
        for (int suffix = 2;
             std::find(existing.begin(), existing.end(), name) != existing.end();
             ++suffix) {
            name = base + " " + std::to_string(suffix);
        }
        macro_menu_category_override(name).order = static_cast<int>(existing.size());
        if (const auto row = macro_menu_tree_row(macro_menu_tree_selected_);
            row && row->macro_index >= 0) {
            auto &entry = macro_menu_override_for(
                static_cast<std::size_t>(row->macro_index));
            entry.category = name;
            entry.order = 0;
        }
        macro_menu_tree_selected_id_ = "category:" + name;
        rebuild_macro_menu_groups();
        save_settings();
        push_shell_state();
    }

    void rename_macro_menu_category(int index, const std::string &name)
    {
        const auto row = macro_menu_tree_row(index);
        if (!row || row->kind != "category" || name.empty()) return;
        const std::string previous(row->title);
        if (previous == name) return;
        const auto existing = macro_menu_categories();
        if (std::find(existing.begin(), existing.end(), name) != existing.end()) return;
        const int order = macro_menu_category_override(previous).order;
        for (std::size_t macro = 0; macro < macro_snapshot_.macros.size(); ++macro) {
            if (macro_menu_category(macro) == previous) {
                macro_menu_override_for(macro).category = name;
            }
        }
        settings_.macro_menu_overrides.erase(
            std::remove_if(settings_.macro_menu_overrides.begin(),
                settings_.macro_menu_overrides.end(),
                [&](const MacroMenuOverride &entry) {
                    return is_macro_category_entry(entry)
                        && macro_category_entry_name(entry) == previous;
                }),
            settings_.macro_menu_overrides.end());
        macro_menu_category_override(name).order = order;
        macro_menu_tree_selected_id_ = "category:" + name;
        rebuild_macro_menu_groups();
        save_settings();
        push_shell_state();
    }

    void rebuild_macro_menu_edit()
    {
        if (!macro_menu_edit_model_) return;
        std::vector<MacroMenuEdit> rows;
        if (macro_selected_ >= 0
            && static_cast<std::size_t>(macro_selected_) < macro_snapshot_.macros.size()) {
            const auto index = static_cast<std::size_t>(macro_selected_);
            const auto &macro = macro_snapshot_.macros[index];
            const auto *entry = find_macro_menu_override(path::to_utf8(macro.path));
            MacroMenuEdit row;
            row.name = slint::SharedString(macro.name);
            row.path = slint::SharedString(path::to_utf8(macro.path));
            row.visible = macro_menu_visible(index);
            row.category = slint::SharedString(
                entry && entry->category != macro_menu_root_sentinel()
                    ? entry->category : std::string());
            const auto tag_category = macro_menu_tag_category(index);
            row.category_placeholder = slint::SharedString(tag_category.empty()
                ? i18n_.text("macro.menu_category_root") : tag_category);
            row.icon_path = slint::SharedString(
                entry ? entry->icon_path : std::string());
            row.description = slint::SharedString(
                entry ? entry->description_override : std::string());
            row.description_placeholder = slint::SharedString(macro.description.empty()
                ? i18n_.text("macro.menu_description_none") : macro.description);
            row.shortcut = entry && entry->shortcut ? *entry->shortcut : macro.key;
            row.gesture = entry ? entry->gesture : std::string();
            const auto members = macro_menu_category_members(macro_menu_category(index));
            const auto position = std::find(members.begin(), members.end(), index);
            row.can_move_up = position != members.begin() && position != members.end();
            row.can_move_down = position != members.end()
                && std::next(position) != members.end();
            rows.push_back(std::move(row));
        }
        macro_menu_edit_model_->set_vector(std::move(rows));
    }

    // Renumber every member of a category to 0..n-1 so subsequent moves are
    // well defined regardless of what the scan order was.
    void normalize_macro_menu_orders(const std::string &category)
    {
        const auto members = macro_menu_category_members(category);
        for (std::size_t position = 0; position < members.size(); ++position) {
            macro_menu_override_for(members[position]).order =
                static_cast<int>(position);
        }
    }

    std::string macro_binding_warning(int index, const std::string &key, const std::string &gesture) const
    {
        if (index < 0 || static_cast<std::size_t>(index) >= macro_snapshot_.macros.size()) return {};
        const auto parsed_key = parse_key_stroke(key);
        if (!key.empty() && !parsed_key) return i18n_.text("macro.invalid_shortcut");
        const auto parsed_gesture = normalize_mouse_gesture(gesture);
        if (!parsed_gesture) return i18n_.text("macro.invalid_gesture");
        if (parsed_key) {
            auto command = key_bindings_.command_for(*parsed_key);
            // These native menu accelerators remain active outside file-list focus.
            if (!command) {
                const KeyBindings defaults;
                if (const auto native = defaults.command_for(*parsed_key); native
                    && (*native == "tab.new" || *native == "tab.close" || *native == "bookmark.add"
                        || *native == "file.rename" || *native == "file.bulk-rename"
                        || *native == "file.refresh" || *native == "file.search" || *native == "file.grep"))
                    command = native;
            }
            if (command) return i18n_.format("macro.binding_conflict",
                {format_key_stroke(*parsed_key), i18n_.text("command." + *command)});
        }
        if (!parsed_gesture->empty()) {
            if (const auto command = settings_.mouse_gestures.find(*parsed_gesture);
                command != settings_.mouse_gestures.end() && !command->second.empty())
                return i18n_.format("macro.binding_conflict", {*parsed_gesture,
                    i18n_.text("command." + command->second)});
        }
        for (std::size_t other = 0; other < macro_snapshot_.macros.size(); ++other) {
            if (other == static_cast<std::size_t>(index)) continue;
            const auto &macro = macro_snapshot_.macros[other];
            const auto *entry = find_macro_menu_override(path::to_utf8(macro.path));
            const auto other_key = parse_key_stroke(entry && entry->shortcut ? *entry->shortcut : macro.key);
            const auto other_gesture = normalize_mouse_gesture(entry ? entry->gesture : "");
            if ((parsed_key && other_key && *parsed_key == *other_key)
                || (!parsed_gesture->empty() && other_gesture && *parsed_gesture == *other_gesture))
                return i18n_.format("macro.binding_conflict", {
                    parsed_key && other_key && *parsed_key == *other_key
                        ? format_key_stroke(*parsed_key) : *parsed_gesture, macro.name});
        }
        return {};
    }

    void apply_macro_menu_change(int index, const std::function<
        void(MacroMenuOverride &)> &mutate)
    {
        if (index < 0
            || static_cast<std::size_t>(index) >= macro_snapshot_.macros.size()) {
            return;
        }
        mutate(macro_menu_override_for(static_cast<std::size_t>(index)));
        rebuild_macro_menu_groups();
        save_settings();
        push_shell_state();
    }

    void move_macro_in_menu(int index, int direction)
    {
        if (index < 0
            || static_cast<std::size_t>(index) >= macro_snapshot_.macros.size()
            || direction == 0) {
            return;
        }
        const auto target = static_cast<std::size_t>(index);
        const auto category = macro_menu_category(target);
        normalize_macro_menu_orders(category);
        const auto members = macro_menu_category_members(category);
        const auto position = std::find(members.begin(), members.end(), target);
        if (position == members.end()) return;
        const auto offset = static_cast<std::size_t>(position - members.begin());
        const auto swap_with = direction < 0 ? offset - 1 : offset + 1;
        if (direction < 0 ? offset == 0 : swap_with >= members.size()) return;
        auto &lhs = macro_menu_override_for(members[offset]);
        auto &rhs = macro_menu_override_for(members[swap_with]);
        std::swap(lhs.order, rhs.order);
        rebuild_macro_menu_groups();
        save_settings();
        push_shell_state();
    }

    void initialize_scripting()
    {
        application_services_ = std::make_shared<ApplicationServices>(*this);
        script::ObjectServices services;
        services.app = application_services_;
        services.pane = application_services_;
        services.tab = application_services_;
        services.file_list = application_services_;
        services.fs = application_services_;
        services.ui = application_services_;
        services.config = application_services_;
        services.event = application_services_;
        script_objects_ = std::make_shared<script::ObjectModel>(std::move(services));
        script_host_ = std::make_unique<script::ScriptHost>(script_objects_);
        script_host_->register_engine(script::ScriptLanguage::Lua,
            [] { return script::make_lua_engine(); });
        script_host_->register_engine(script::ScriptLanguage::JavaScript,
            [] { return script::make_quickjs_engine(); });
        register_python_factory();

        macro_registry_ = std::make_unique<script::MacroRegistry>(
            std::vector<std::filesystem::path>{
                resource_directory_ / "macros", user_directory_ / "macros"});
        refresh_macros(false);
        trace_.mark("macro metadata scanned");
        const bool deferred = !script_host_->is_initialized(script::ScriptLanguage::Lua)
            && !script_host_->is_initialized(script::ScriptLanguage::JavaScript)
            && !script_host_->is_initialized(script::ScriptLanguage::Python);
        trace_.mark(deferred ? "script VMs deferred" : "script VM eager ERROR");
    }

    void rescan_macros()
    {
        python_unavailable_ = false;
        python_unavailable_error_.clear();
        refresh_macros(true);
    }

    void initialize_window()
    {
        app_.emplace(MainWindow::create());
        wire_view(*app_);
        column_settings_window_.emplace(ColumnSettingsDialog::create());
        wire_view(*column_settings_window_);
        (*column_settings_window_)->window().on_close_requested([this] {
            close_column_settings(false);
            return slint::CloseRequestResponse::HideWindow;
        });
        settings_window_.emplace(SettingsDialog::create());
        wire_view(*settings_window_);
        (*settings_window_)->window().on_close_requested([this] {
            close_settings(false);
            return slint::CloseRequestResponse::HideWindow;
        });
        folder_options_window_.emplace(FolderOptionsDialog::create());
        wire_view(*folder_options_window_);
        (*folder_options_window_)->window().on_close_requested([this] {
            close_folder_options(false);
            return slint::CloseRequestResponse::HideWindow;
        });
        macro_window_.emplace(MacroDialog::create());
        wire_view(*macro_window_);
        (*macro_window_)->window().on_close_requested([this] {
            macro_visible_ = false;
            push_shell_state();
            return slint::CloseRequestResponse::HideWindow;
        });
        bookmark_organizer_window_.emplace(BookmarkOrganizerDialog::create());
        wire_view(*bookmark_organizer_window_);
        (*bookmark_organizer_window_)->window().on_close_requested([this] {
            close_bookmark_organizer(false);
            return slint::CloseRequestResponse::HideWindow;
        });
        bookmark_properties_window_.emplace(BookmarkPropertiesDialog::create());
        wire_view(*bookmark_properties_window_);
        (*bookmark_properties_window_)->window().on_close_requested([this] {
            icon_picker_visible_ = false;
            bookmark_properties_visible_ = false;
            push_shell_state();
            return slint::CloseRequestResponse::HideWindow;
        });
        icon_picker_window_.emplace(IconPickerDialog::create());
        wire_view(*icon_picker_window_);
        (*icon_picker_window_)->window().on_close_requested([this] {
            close_icon_picker(false);
            return slint::CloseRequestResponse::HideWindow;
        });
        dialog_window_.emplace(DialogOverlay::create());
        wire_view(*dialog_window_);
        (*dialog_window_)->window().on_close_requested([this] {
            finish_dialog(false, dialog_input_, dialog_secondary_input_,
                          dialog_option_checked_);
            return slint::CloseRequestResponse::HideWindow;
        });
        operation_window_.emplace(OperationOverlay::create());
        wire_view(*operation_window_);
        (*operation_window_)->window().on_close_requested([this] {
            if (operation_cancellable_) cancel_operation();
            for (auto &[id, job] : transfer_jobs_)
                if (job->cancellable) job->worker.request_stop();
            update_transfer_view();
            return slint::CloseRequestResponse::KeepWindowShown;
        });
        trace_.mark("window component ready");
    }

    static void configure_renderer(const std::string &renderer)
    {
#if !defined(_WIN32)
        if (renderer == "auto") return;
#endif
        // On Windows, FemtoVG/OpenGL can retain the drawable size from before
        // HMENU was attached, shifting the content and leaving a black strip.
        // Use Skia for automatic selection as well as the explicit GPU mode.
        const char *backend = renderer == "software"
            ? "winit-software" : "winit-skia";
#ifdef _WIN32
        _putenv_s("SLINT_BACKEND", backend);
#else
        setenv("SLINT_BACKEND", backend, 1);
#endif
    }

    void load_theme()
    {
        try {
            std::string selected = settings_.follow_system_theme
                ? (platform::system_uses_dark_theme() ? "dark" : "light")
                : settings_.theme;
            current_theme_ = theme_loader_.load(selected);
        } catch (...) {
            current_theme_ = theme_loader_.load("light");
            settings_.theme = "light";
        }
        std::error_code ec;
        theme_mtime_ = std::filesystem::last_write_time(current_theme_.source, ec);
        language_mtime_ = std::filesystem::last_write_time(i18n_.source(), ec);
        trace_.mark("theme loaded");
    }

    void set_pane_count(int count)
    {
        count = std::clamp(count, 1, 4);
        settings_.pane_count = count;
        for (int pane = count; pane < 4; ++pane) {
            cancel_directory_sizes(pane);
            stop_directory_watch(pane);
            parked_watches_[pane].clear();
            watch_refresh_timers_[pane].stop();
        }
        if (active_pane_ >= count) {
            active_pane_ = 0;
        }
        push_shell_state();
        for (int pane = 0; pane < count; ++pane) {
            if (const auto *tab = active_tab(pane)) watch_active_directory(pane, *tab);
            if (const auto *tab = active_tab(pane); tab && tab->files.all_entries().empty()) {
                scan_active_tab(pane);
            }
            update_pane_view(pane);
        }
    }

    std::vector<Crumb> make_crumbs(const std::filesystem::path &directory) const
    {
        std::vector<Crumb> result;
#if defined(_WIN32)
        if (path::is_shell_namespace(directory)) {
            Crumb crumb{};
            crumb.label = platform::shell_namespace_name(directory);
            crumb.path = path::to_utf8(directory);
            result.push_back(std::move(crumb));
            return result;
        }
#endif
        const auto normalized = path::normalize(directory);
        auto current = normalized.root_path();
        if (!current.empty()) {
            Crumb root{};
            root.label = path::to_utf8(current);
            root.path = path::to_utf8(current);
            result.push_back(std::move(root));
        }
        for (const auto &part : normalized.relative_path()) {
            current /= part;
            auto label = path::to_utf8(part);
            if (label == "\\" || label == "/") {
                continue;
            }
            if (label.empty()) {
                label = path::to_utf8(current);
            }
            Crumb crumb{};
            crumb.label = label;
            crumb.path = path::to_utf8(current);
            result.push_back(std::move(crumb));
        }
        if (result.empty()) {
            Crumb crumb{};
            crumb.label = slint::SharedString(path::to_utf8(directory));
            crumb.path = slint::SharedString(path::to_utf8(directory));
            result.push_back(std::move(crumb));
        }
        return result;
    }

    std::optional<std::size_t> bookmark_index(const std::string &id) const
    {
        for (std::size_t index = 0; index < settings_.bookmarks.size(); ++index) {
            if (settings_.bookmarks[index].id == id) return index;
        }
        return std::nullopt;
    }

    static int column_sort_index(std::string_view id)
    {
        if (id == "name") return 0;
        if (id == "type") return 1;
        if (id == "size") return 2;
        if (id == "modified") return 3;
        if (id == "size_all") return 4;
        return -1;
    }

    std::string column_label(std::string_view id) const
    {
        return i18n_.text("column." + std::string(id));
    }

    void rebuild_column_model(
        const std::vector<ColumnSettings> &columns,
        const std::shared_ptr<slint::VectorModel<ColumnInfo>> &model)
    {
        if (!model) return;
        std::vector<ColumnInfo> rows;
        rows.reserve(columns.size());
        for (const auto &column : columns) {
            ColumnInfo row{};
            row.id = column.id;
            row.label = column_label(column.id);
            row.width = static_cast<float>(std::clamp(column.width, 48, 600));
            row.visible = column.id == "name" ? true : column.visible;
            row.sort_index = column_sort_index(column.id);
            rows.push_back(std::move(row));
        }
        model->set_vector(std::move(rows));
    }

    void refresh_columns()
    {
        const bool enabled = directory_size_column_visible();
        if (enabled != directory_sizes_enabled_) {
            directory_sizes_enabled_ = enabled;
            for (int pane = 0; pane < 4; ++pane) {
                cancel_directory_sizes(pane);
                parked_watches_[pane].clear();
                for (auto &tab : panes_[pane].tabs()) tab.files.clear_directory_sizes();
                if (const auto *tab = active_tab(pane); tab && pane < settings_.pane_count) {
                    watch_active_directory(pane, *tab);
                }
            }
            if (!enabled) directory_size_timer_.stop();
        }
        rebuild_column_model(settings_.columns, column_model_);
        for (int pane = 0; pane < 4; ++pane) update_pane_view(pane);
        push_shell_state();
    }

    void toggle_column(const std::string &id, bool visible)
    {
        for (auto &column : settings_.columns) {
            if (column.id != id) continue;
            column.visible = column.id == "name" ? true : visible;
            refresh_columns();
            return;
        }
    }

    static std::size_t approximate_text_units(std::string_view text)
    {
        std::size_t units = 0;
        for (std::size_t index = 0; index < text.size();) {
            const auto byte = static_cast<unsigned char>(text[index]);
            std::size_t count = 1;
            if ((byte & 0x80u) == 0) count = 1;
            else if ((byte & 0xe0u) == 0xc0u) count = 2;
            else if ((byte & 0xf0u) == 0xe0u) count = 3;
            else if ((byte & 0xf8u) == 0xf0u) count = 4;
            units += count == 1 ? 1 : 2;
            index += std::min(count, text.size() - index);
        }
        return units;
    }

    void auto_fit_column(int pane, const std::string &id)
    {
        auto *tab = active_tab(pane);
        if (!tab) return;
        std::size_t max_units = approximate_text_units(column_label(id));
        for (std::size_t row = 0; row < tab->files.visible_count(); ++row) {
            const auto *entry = tab->files.visible_entry(row);
            if (!entry) continue;
            std::string value;
            if (id == "name") value = entry->name;
            else if (id == "type") value = entry->directory
                ? i18n_.text("type.folder")
                : (entry->extension.empty() ? "—" : entry->extension.substr(1));
            else if (id == "size") value = entry->directory
                ? std::string{}
                : format_file_size(entry->size);
            else if (id == "size_all") value = format_total_size(*entry);
            else if (id == "modified") value = format_file_time(entry->modified);
            max_units = std::max(max_units, approximate_text_units(value));
        }
        const auto text_pixels = static_cast<int>(std::ceil(
            static_cast<double>(max_units) * settings_.font_size * 0.62));
        const int fitted = std::clamp(text_pixels + (id == "name" ? 46 : 22),
                                      48, 600);
        for (auto &column : settings_.columns) {
            if (column.id != id) continue;
            column.width = fitted;
            refresh_columns();
            return;
        }
    }

    void move_visible_column(int from, int to)
    {
        std::vector<std::size_t> visible;
        for (std::size_t index = 0; index < settings_.columns.size(); ++index) {
            if (settings_.columns[index].visible || settings_.columns[index].id == "name") {
                visible.push_back(index);
            }
        }
        if (from < 0 || to < 0 || from >= static_cast<int>(visible.size())
            || to >= static_cast<int>(visible.size()) || from == to) return;
        const auto source = visible[static_cast<std::size_t>(from)];
        auto value = settings_.columns[source];
        settings_.columns.erase(settings_.columns.begin() + static_cast<std::ptrdiff_t>(source));
        visible.clear();
        for (std::size_t index = 0; index < settings_.columns.size(); ++index) {
            if (settings_.columns[index].visible || settings_.columns[index].id == "name") {
                visible.push_back(index);
            }
        }
        std::size_t destination = to >= static_cast<int>(visible.size())
            ? settings_.columns.size() : visible[static_cast<std::size_t>(to)];
        settings_.columns.insert(settings_.columns.begin()
            + static_cast<std::ptrdiff_t>(destination), std::move(value));
        refresh_columns();
    }

    void open_column_settings(int pane)
    {
        column_settings_pane_ = valid_pane(pane) ? pane : active_pane_;
        column_settings_draft_ = settings_.columns;
        column_settings_selected_ = 0;
        column_settings_visible_ = true;
        rebuild_column_model(*column_settings_draft_, column_settings_model_);
        push_shell_state();
    }

    void update_column_settings_model()
    {
        if (!column_settings_draft_) return;
        if (column_settings_draft_->empty()) column_settings_selected_ = -1;
        else column_settings_selected_ = std::clamp(column_settings_selected_, 0,
            static_cast<int>(column_settings_draft_->size()) - 1);
        rebuild_column_model(*column_settings_draft_, column_settings_model_);
        push_shell_state();
    }

    void close_column_settings(bool accepted)
    {
        if (accepted && column_settings_draft_) {
            settings_.columns = *column_settings_draft_;
            refresh_columns();
        }
        column_settings_draft_.reset();
        column_settings_visible_ = false;
        column_settings_selected_ = -1;
        push_shell_state();
    }

    void transfer_bookmarks(bool exporting)
    {
        if (!bookmark_organizer_visible_) return;
        if (!exporting && bookmark_import_busy_) { cancel_bookmark_import(); return; }
        if (bookmark_import_busy_) return;
        const auto report = [this](std::string message) {
            bookmark_transfer_status_ = std::move(message);
            push_shell_state();
        };
        void *owner = nullptr;
#if defined(_WIN32)
        if (bookmark_organizer_window_) owner = (*bookmark_organizer_window_)->window().win32_hwnd();
#endif
        std::string error;
        const auto file = platform::pick_file(exporting
            ? platform::FilePickerKind::BookmarkExport : platform::FilePickerKind::BookmarkImport,
            owner, i18n_.text(exporting ? "bookmark.export" : "bookmark.import"),
            user_directory_ / "bookmarks.json", error);
        if (!file) { if (!error.empty()) report(i18n_.text(error)); return; }
        try {
            if (exporting) {
                if (!bookmarks::save(*file, settings_.bookmarks, error)) {
                    report(i18n_.text(error)); return;
                }
                report(i18n_.text("bookmark.exported"));
            } else {
                import_bookmarks(*file);
            }
        } catch (const std::exception &exception) { report(i18n_.text(exception.what())); }
    }

    void cancel_bookmark_import()
    {
        ++bookmark_import_generation_;
        if (bookmark_import_worker_) bookmark_import_worker_->cancel();
        bookmark_import_busy_ = false;
        bookmark_transfer_status_ = i18n_.text("bookmark.import_cancelled");
        push_shell_state();
    }

    void import_bookmarks(std::filesystem::path file)
    {
        if (!bookmark_organizer_visible_ || bookmark_import_busy_) return;
        if (!bookmark_import_worker_) bookmark_import_worker_ = std::make_unique<LatestTaskWorker>();
        const auto generation = ++bookmark_import_generation_;
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        bookmark_import_busy_ = true;
        bookmark_transfer_status_ = i18n_.text("bookmark.importing");
        push_shell_state();
        bookmark_import_worker_->submit([this, alive, dispatch_mutex, generation, file = std::move(file)](std::stop_token stop) {
            bookmarks::ImportResult imported;
            std::string error;
            try { imported = bookmarks::load(file); }
            catch (const std::exception &exception) { error = exception.what(); }
            std::lock_guard dispatch_lock(*dispatch_mutex);
            if (stop.stop_requested() || !alive->load()) return;
            slint::invoke_from_event_loop([this, alive, generation, imported = std::move(imported), error = std::move(error)] {
                if (!alive->load()) return;
                if (generation != bookmark_import_generation_ || !bookmark_organizer_visible_) return;
                bookmark_import_busy_ = false;
                try {
                    if (!error.empty()) throw std::runtime_error(error);
                    settings_.bookmarks = bookmarks::append(settings_.bookmarks, imported.items);
                    bookmark_organizer_selected_ = -1;
                    refresh_bookmarks();
                    bookmark_transfer_status_ = i18n_.format("bookmark.import_summary", {
                        std::to_string(imported.items.size()), std::to_string(imported.skipped)});
                } catch (const std::exception &exception) { bookmark_transfer_status_ = i18n_.text(exception.what()); }
                push_shell_state();
            });
        });
    }

    void begin_bookmark_organizer(int pane)
    {
        bookmark_organizer_pane_ = valid_pane(pane) ? pane : active_pane_;
        bookmark_transfer_status_ = i18n_.text("bookmark.exchange_help");
        if (!bookmark_organizer_backup_) bookmark_organizer_backup_ = settings_.bookmarks;
        bookmark_organizer_visible_ = true;
        rebuild_bookmark_organizer_model();
        push_shell_state();
    }

    void rebuild_bookmark_organizer_model()
    {
        if (!bookmark_organizer_model_) return;
        std::vector<BookmarkOrganizerRow> rows;
        std::unordered_set<std::string> visited;
        std::function<void(const std::string &, int)> append;
        append = [&](const std::string &parent, int depth) {
            for (const auto &bookmark : settings_.bookmarks) {
                if (bookmark.parent_id != parent || !visited.insert(bookmark.id).second) continue;
                BookmarkOrganizerRow row{};
                row.id = bookmark.id;
                row.title = bookmark.kind == "separator" ? i18n_.text("bookmark.separator_label")
                    : bookmark_display_title(bookmark);
                row.path = bookmark.path;
                row.kind = bookmark_display_kind(bookmark);
                row.depth = depth;
                rows.push_back(std::move(row));
                if (bookmark.kind == "group") append(bookmark.id, depth + 1);
            }
        };
        append("", 0);
        bookmark_organizer_ids_.clear();
        bookmark_organizer_ids_.reserve(rows.size());
        for (const auto &row : rows) bookmark_organizer_ids_.push_back(std::string(row.id));
        bookmark_organizer_model_->set_vector(std::move(rows));
    }

    std::optional<std::size_t> selected_organizer_bookmark() const
    {
        if (bookmark_organizer_selected_ < 0
            || bookmark_organizer_selected_ >= static_cast<int>(bookmark_organizer_ids_.size())) {
            return std::nullopt;
        }
        return bookmark_index(bookmark_organizer_ids_[
            static_cast<std::size_t>(bookmark_organizer_selected_)]);
    }

    bool bookmark_is_descendant_of(std::string id, const std::string &ancestor) const
    {
        std::unordered_set<std::string> visited;
        while (!id.empty() && visited.insert(id).second) {
            if (id == ancestor) return true;
            const auto index = bookmark_index(id);
            if (!index) break;
            id = settings_.bookmarks[*index].parent_id;
        }
        return false;
    }

    void relocate_bookmark(const std::string &source_value, const std::string &target_value,
                           bool into_group, bool insert_after)
    {
        if (source_value.empty() || source_value == target_value) return;
        const auto source = bookmark_index(source_value);
        if (!source) return;
        if (target_value.empty()) {
            auto moved = settings_.bookmarks[*source];
            moved.parent_id.clear();
            settings_.bookmarks.erase(settings_.bookmarks.begin()
                + static_cast<std::ptrdiff_t>(*source));
            settings_.bookmarks.push_back(std::move(moved));
            refresh_bookmarks();
            return;
        }
        const auto target = bookmark_index(target_value);
        if (!target) return;
        if (into_group && settings_.bookmarks[*target].kind == "group") {
            if (bookmark_is_descendant_of(target_value, source_value)) return;
            settings_.bookmarks[*source].parent_id = target_value;
            refresh_bookmarks();
            return;
        }
        const auto parent = settings_.bookmarks[*target].parent_id;
        if (bookmark_is_descendant_of(parent, source_value)) return;
        auto moved = settings_.bookmarks[*source];
        // Reordering beside a popup row keeps its containing group.
        moved.parent_id = parent;
        settings_.bookmarks.erase(settings_.bookmarks.begin()
            + static_cast<std::ptrdiff_t>(*source));
        const auto adjusted_target = bookmark_index(target_value);
        const auto insertion = adjusted_target
            ? std::min(settings_.bookmarks.size(), *adjusted_target
                + (insert_after ? 1u : 0u))
            : settings_.bookmarks.size();
        settings_.bookmarks.insert(settings_.bookmarks.begin()
            + static_cast<std::ptrdiff_t>(insertion), std::move(moved));
        refresh_bookmarks();
    }

    void drop_organizer_bookmark(const std::string &source, const std::string &target,
                                bool into_group, bool after)
    {
        if (!bookmark_organizer_visible_) return;
        relocate_bookmark(source, target, into_group, after);
        const auto selected = std::find(bookmark_organizer_ids_.begin(),
            bookmark_organizer_ids_.end(), source);
        bookmark_organizer_selected_ = selected == bookmark_organizer_ids_.end() ? -1
            : static_cast<int>(selected - bookmark_organizer_ids_.begin());
        push_shell_state();
    }

    void move_organizer_bookmark(int from, int to)
    {
        if (from < 0 || to < 0 || from >= static_cast<int>(bookmark_organizer_ids_.size())
            || to >= static_cast<int>(bookmark_organizer_ids_.size()) || from == to) return;
        const auto source_id = bookmark_organizer_ids_[static_cast<std::size_t>(from)];
        const auto source = bookmark_index(source_id);
        if (!source) return;
        const auto parent = settings_.bookmarks[*source].parent_id;
        std::vector<std::string> siblings;
        for (const auto &bookmark : settings_.bookmarks)
            if (bookmark.parent_id == parent) siblings.push_back(bookmark.id);
        const auto current = std::find(siblings.begin(), siblings.end(), source_id);
        if (current == siblings.end()) return;
        const auto next = static_cast<int>(current - siblings.begin()) + (to > from ? 1 : -1);
        if (next < 0 || next >= static_cast<int>(siblings.size())) return;
        drop_organizer_bookmark(source_id, siblings[next], false, to > from);
    }

    void indent_selected_bookmark(int direction)
    {
        const auto selected = selected_organizer_bookmark();
        if (!selected) return;
        auto &bookmark = settings_.bookmarks[*selected];
        if (direction < 0) {
            if (bookmark.parent_id.empty()) return;
            const auto parent = bookmark_index(bookmark.parent_id);
            bookmark.parent_id = parent ? settings_.bookmarks[*parent].parent_id : "";
        } else {
            if (bookmark_organizer_selected_ <= 0) return;
            for (int row = bookmark_organizer_selected_ - 1; row >= 0; --row) {
                const auto candidate = bookmark_index(bookmark_organizer_ids_[
                    static_cast<std::size_t>(row)]);
                if (candidate && settings_.bookmarks[*candidate].kind == "group"
                    && !bookmark_is_descendant_of(settings_.bookmarks[*candidate].id,
                                                   bookmark.id)) {
                    bookmark.parent_id = settings_.bookmarks[*candidate].id;
                    break;
                }
            }
        }
        refresh_bookmarks();
        rebuild_bookmark_organizer_model();
        push_shell_state();
    }

    void add_organizer_bookmark(const std::string &kind)
    {
        std::string parent;
        if (const auto selected = selected_organizer_bookmark()) {
            const auto &current = settings_.bookmarks[*selected];
            parent = current.kind == "group" ? current.id : current.parent_id;
        }
        if (kind == "group") {
            pending_bookmark_parent_ = parent;
            show_dialog("bookmark-group", bookmark_organizer_pane_,
                i18n_.text("bookmark.new_group"), "",
                i18n_.text("bookmark.group_default"), true);
        } else if (kind == "separator") {
            BookmarkSettings separator;
            separator.id = next_bookmark_id();
            separator.parent_id = parent;
            separator.kind = "separator";
            settings_.bookmarks.push_back(std::move(separator));
            refresh_bookmarks();
            rebuild_bookmark_organizer_model();
        } else {
            add_current_bookmark(bookmark_organizer_pane_, parent);
            rebuild_bookmark_organizer_model();
        }
    }

    void remove_selected_organizer_bookmark()
    {
        const auto selected = selected_organizer_bookmark();
        if (!selected) return;
        const auto id = settings_.bookmarks[*selected].id;
        std::unordered_set<std::string> removed{id};
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto &bookmark : settings_.bookmarks) {
                if (removed.contains(bookmark.parent_id)
                    && removed.insert(bookmark.id).second) changed = true;
            }
        }
        std::erase_if(settings_.bookmarks, [&](const BookmarkSettings &bookmark) {
            return removed.contains(bookmark.id);
        });
        bookmark_organizer_selected_ = -1;
        refresh_bookmarks();
        rebuild_bookmark_organizer_model();
        push_shell_state();
    }

    void close_bookmark_organizer(bool accepted)
    {
        if (accepted && bookmark_import_busy_) return;
        ++bookmark_import_generation_;
        if (bookmark_import_worker_) bookmark_import_worker_->cancel();
        bookmark_import_busy_ = false;
        if (!accepted && bookmark_organizer_backup_) {
            settings_.bookmarks = *bookmark_organizer_backup_;
        }
        bookmark_organizer_backup_.reset();
        bookmark_organizer_visible_ = false;
        bookmark_organizer_selected_ = -1;
        refresh_bookmarks();
        push_shell_state();
    }

    std::string next_bookmark_id()
    {
        return "bookmark-" + std::to_string(++bookmark_sequence_);
    }

    bool ensure_material_icons() const
    {
        if (!material_icons_attempted_) {
            material_icons_attempted_ = true;
            try { material_icons_.load(icon_library_directory(IconCollection::Material)); }
            catch (const std::exception &error) { material_icons_error_ = error.what(); }
        }
        return !material_icons_.entries().empty();
    }

    bool ensure_openmoji_icons() const
    {
        if (!openmoji_icons_attempted_) {
            openmoji_icons_attempted_ = true;
            try { openmoji_icons_.load(icon_library_directory(IconCollection::OpenMoji)); }
            catch (const std::exception &error) { openmoji_icons_error_ = error.what(); }
        }
        return !openmoji_icons_.entries().empty();
    }

    const BundledIconEntry *find_bundled_icon(std::string_view reference) const
    {
        if (reference.starts_with("material:")) {
            ensure_material_icons();
            return material_icons_.find(reference);
        }
        if (reference.starts_with("openmoji:")) {
            ensure_openmoji_icons();
            return openmoji_icons_.find(reference);
        }
        return nullptr;
    }

    std::filesystem::path icon_library_directory(IconCollection collection) const
    {
        const auto &spec = icon_library_spec(collection);
        const auto installed = user_directory_ / "icon-libraries" / spec.directory / spec.version;
        // Existing portable installations continue to work after an upgrade.
        if (std::filesystem::exists(installed / "catalog.json")) return installed;
        return resource_directory_ / "resources" / spec.directory;
    }

    void download_icon_library(int index)
    {
        if (icon_download_active_ >= 0) {
            if (index == icon_download_active_ && icon_download_worker_) {
                icon_download_stop_.request_stop();
                icon_download_status_[index] = "icons.cancelling";
                rebuild_settings_rows();
            }
            return;
        }
        const auto collection = index == 0 ? IconCollection::Material : IconCollection::OpenMoji;
        const auto &spec = icon_library_spec(collection);
        if (!icon_download_worker_) icon_download_worker_ = std::make_unique<LatestTaskWorker>();
        icon_download_active_ = index;
        icon_download_stop_ = std::stop_source{};
        icon_download_status_[index] = "icons.downloading";
        rebuild_settings_rows();
        const auto metadata = resource_directory_ / "resources" / spec.directory;
        const auto destination = user_directory_ / "icon-libraries" / spec.directory / spec.version;
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        icon_download_worker_->submit([this, alive, dispatch_mutex, index, collection, metadata, destination,
                stop = icon_download_stop_.get_token()](std::stop_token) {
            const auto publish = [this, alive, dispatch_mutex, index](std::string status, bool finished) {
                std::lock_guard lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, alive, index, status = std::move(status), finished] {
                    if (!alive->load()) return;
                    if (!finished && icon_download_status_[index] == "icons.cancelling") return;
                    icon_download_status_[index] = status;
                    if (finished) {
                        icon_download_active_ = -1;
                        material_icons_attempted_ = openmoji_icons_attempted_ = false;
                        material_icons_ = BundledIconCatalog{};
                        openmoji_icons_ = BundledIconCatalog{IconCollection::OpenMoji};
                        material_icon_images_.clear();
                        if (status == "icons.installed") {
                            refresh_bookmarks();
                            refresh_macros(false);
                            if (bookmark_properties_visible_ && BundledIconCatalog::is_reference(bookmark_properties_icon_))
                                set_bookmark_icon_draft(bookmark_properties_icon_);
                        }
                        if (icon_picker_visible_) rebuild_icon_picker();
                    }
                    rebuild_settings_rows();
                    push_shell_state();
                });
            };
            try {
                install_icon_library(collection, metadata, destination, stop,
                    [&](std::string_view stage) { publish(std::string(stage), false); });
                publish("icons.installed", true);
            } catch (const std::exception &error) {
                const std::string key = error.what();
                publish(key.starts_with("icons.") ? key : "icons.install_failed", true);
            }
        });
    }

    const BundledIconCatalog &icon_picker_catalog() const
    {
        if (icon_picker_collection_ == 1) { ensure_openmoji_icons(); return openmoji_icons_; }
        ensure_material_icons(); return material_icons_;
    }

    std::vector<std::string_view> icon_categories() const
    {
        if (icon_picker_collection_ == 0) return {"", "files", "folders"};
        return {"", "smileys-emotion", "people-body", "animals-nature", "food-drink",
            "travel-places", "activities", "objects", "symbols", "flags", "component",
            "extras-openmoji", "extras-unicode"};
    }

    std::vector<std::string_view> icon_variants() const
    {
        if (icon_picker_collection_ == 0) return {"", "standard", "light", "open", "clone"};
        return {"", "color", "black"};
    }

    slint::Image custom_icon(std::string_view reference, int size) const
    {
        if (reference.empty()) return {};
        if (BundledIconCatalog::is_reference(reference)) {
            const auto *entry = find_bundled_icon(reference);
            if (!entry) return {};
            const auto key = std::string(reference);
            if (const auto cached = material_icon_images_.find(key); cached != material_icon_images_.end())
                return cached->second;
            auto image = slint::Image::load_from_path(slint::SharedString(path::to_utf8(entry->file)));
            material_icon_images_.emplace(key, image);
            return image;
        }
        const auto source = path::from_utf8(reference);
        std::stop_source stop;
        const auto pixels = platform::load_bookmark_icon(source, {static_cast<std::uint32_t>(size),
            static_cast<std::uint32_t>(size)}, stop.get_token());
        if (pixels.valid()) {
            const auto *raw = reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data());
            return slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(pixels.width, pixels.height, raw));
        }
        return slint::Image::load_from_path(slint::SharedString(path::to_utf8(source)));
    }

    void set_bookmark_icon_draft(std::string reference)
    {
        bookmark_properties_icon_ = std::move(reference);
        bookmark_properties_preview_icon_ = custom_icon(bookmark_properties_icon_, 32);
        if (bookmark_properties_icon_.empty()) bookmark_properties_preview_icon_ = folder_icon_;
        push_shell_state();
    }

    void open_icon_picker(bool macro, int index, std::string current)
    {
        icon_picker_macro_ = macro;
        icon_picker_owner_id_ = macro ? path::to_utf8(macro_snapshot_.macros[index].path)
            : bookmark_properties_id_;
        icon_picker_query_.clear();
        icon_picker_category_ = icon_picker_variant_ = icon_picker_sort_ = 0;
        icon_picker_collection_ = current.starts_with("openmoji:") ? 1 : 0;
        icon_picker_selected_ = find_bundled_icon(current) ? std::move(current) : std::string();
        rebuild_icon_picker();
        icon_picker_visible_ = true;
        push_shell_state();
    }

    void rebuild_icon_picker()
    {
        const auto &catalog = icon_picker_catalog();
        const auto filtered = catalog.filter(icon_picker_query_, icon_categories()[icon_picker_category_],
            icon_variants()[icon_picker_variant_], icon_picker_sort_ != 0);
        std::vector<MaterialIconGridRow> rows;
        for (std::size_t first = 0; first < filtered.size(); first += 6) {
            std::vector<MaterialIconInfo> icons;
            for (auto i = first; i < std::min(first + 6, filtered.size()); ++i) {
                MaterialIconInfo icon;
                icon.reference = catalog.reference(filtered[i]->id);
                icon.name = filtered[i]->name;
                icons.push_back(std::move(icon));
            }
            MaterialIconGridRow row;
            row.icons = std::make_shared<slint::VectorModel<MaterialIconInfo>>(std::move(icons));
            rows.push_back(std::move(row));
        }
        icon_picker_rows_model_->set_vector(std::move(rows));
        icon_picker_status_ = catalog.entries().empty()
            ? i18n_.text("icons.not_installed_hint")
            : i18n_.format("icons.count", {std::to_string(filtered.size()),
                std::to_string(catalog.entries().size())});
    }

    void close_icon_picker(bool accepted)
    {
        if (accepted && find_bundled_icon(icon_picker_selected_)) {
            if (icon_picker_macro_) {
                for (std::size_t i = 0; i < macro_snapshot_.macros.size(); ++i) {
                    if (path::to_utf8(macro_snapshot_.macros[i].path) == icon_picker_owner_id_) {
                        apply_macro_menu_change(static_cast<int>(i), [&](MacroMenuOverride &entry) {
                            entry.icon_path = icon_picker_selected_;
                        });
                        break;
                    }
                }
            } else if (bookmark_properties_visible_ && bookmark_properties_id_ == icon_picker_owner_id_) {
                set_bookmark_icon_draft(icon_picker_selected_);
            }
        }
        icon_picker_visible_ = false;
        push_shell_state();
    }

    struct BookmarkMetadata {
        std::string id;
        std::string key;
        std::string kind;
        ThumbnailPixels pixels;
    };

    static std::string bookmark_metadata_key(const BookmarkSettings &bookmark)
    {
        return bookmark.path + '\x1f' + bookmark.icon + '\x1f' + bookmark.kind;
    }

    const BookmarkMetadata *bookmark_metadata(const BookmarkSettings &bookmark) const
    {
        const auto found = bookmark_metadata_.find(bookmark.id);
        return found != bookmark_metadata_.end() && found->second.key == bookmark_metadata_key(bookmark)
            ? &found->second : nullptr;
    }

    std::string bookmark_display_kind(const BookmarkSettings &bookmark) const
    {
        if (bookmark.kind != "item") return bookmark.kind;
        if (const auto *metadata = bookmark_metadata(bookmark)) return metadata->kind;
        const auto target = path::from_utf8(bookmark.path);
        return path::is_shell_namespace(target) || path::is_unc_server_root(target)
            || target.extension().empty() ? "folder" : "file";
    }

    void request_bookmark_metadata()
    {
        std::vector<BookmarkSettings> requests;
        std::unordered_set<std::string> ids;
        for (const auto &bookmark : settings_.bookmarks) {
            ids.insert(bookmark.id);
            if (bookmark.kind == "group" || bookmark.kind == "separator" || bookmark_metadata(bookmark)) continue;
            if (bookmark.kind != "item" && BundledIconCatalog::is_reference(bookmark.icon)) continue;
            requests.push_back(bookmark);
        }
        std::erase_if(bookmark_metadata_, [&](const auto &item) { return !ids.contains(item.first); });
        const auto generation = ++bookmark_metadata_generation_;
        if (requests.empty()) { if (bookmark_metadata_worker_) bookmark_metadata_worker_->cancel(); return; }
        // Local paths go first so an unavailable share does not delay local artwork.
        std::stable_partition(requests.begin(), requests.end(), [](const auto &bookmark) {
            return !bookmark.path.starts_with("\\\\") && !bookmark.path.starts_with("//");
        });
        if (!bookmark_metadata_worker_) bookmark_metadata_worker_ = std::make_unique<LatestTaskWorker>();
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        bookmark_metadata_worker_->submit([this, alive, dispatch_mutex, generation, requests = std::move(requests)](std::stop_token stop) {
            const auto publish = [this, alive, dispatch_mutex, generation](std::vector<BookmarkMetadata> batch) {
                std::lock_guard dispatch_lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, alive, generation, batch = std::move(batch)] {
                    if (!alive->load()) return;
                    if (generation != bookmark_metadata_generation_) return;
                    bool preview_changed = false;
                    for (auto &result : batch) {
                        const auto id = result.id;
                        const auto index = bookmark_index(id);
                        if (index && bookmark_properties_visible_ && bookmark_properties_id_ == id
                            && bookmark_properties_icon_ == settings_.bookmarks[*index].icon
                            && bookmark_properties_path_ == settings_.bookmarks[*index].path && result.pixels.valid()) {
                            const auto &pixels = result.pixels;
                            bookmark_properties_preview_icon_ = slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(pixels.width, pixels.height,
                                reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data())));
                            preview_changed = true;
                        }
                        bookmark_metadata_.insert_or_assign(id, std::move(result));
                    }
                    rebuild_bookmark_model();
                    for (int pane = 0; pane < settings_.pane_count; ++pane)
                        if (sidebar_states_[pane].mode == "bookmarks") update_pane_view(pane);
                    if (preview_changed) push_shell_state();
                });
            };
            std::vector<BookmarkMetadata> batch;
            for (const auto &bookmark : requests) {
                if (stop.stop_requested() || !alive->load()) return;
                if (!batch.empty() && (bookmark.path.starts_with("\\\\") || bookmark.icon.starts_with("\\\\"))) {
                    publish(std::move(batch)); batch.clear();
                }
                BookmarkMetadata result;
                result.id = bookmark.id;
                result.key = bookmark_metadata_key(bookmark);
                result.kind = bookmark.kind;
                try {
                    const auto target = path::from_utf8(bookmark.path);
                    if (result.kind == "item") {
                        result.kind = path::is_shell_namespace(target) || path::is_unc_server_root(target)
                            || target.extension().empty() ? "folder" : "file";
                        if (path::is_shell_namespace(target)) result.kind = is_browsable_directory(target) ? "folder" : "file";
                        else {
                            std::error_code error;
                            const auto status = std::filesystem::status(target, error);
                            if (!error && std::filesystem::exists(status))
                                result.kind = std::filesystem::is_directory(status) ? "folder" : "file";
                        }
                    }
                    if (stop.stop_requested()) return;
                    if (!BundledIconCatalog::is_reference(bookmark.icon)) {
                        result.pixels = bookmark.icon.empty()
                            ? platform::load_file_icon(target, {20, 20}, stop)
                            : platform::load_bookmark_icon(path::from_utf8(bookmark.icon), {20, 20}, stop);
                        if (!result.pixels.valid() && !bookmark.icon.empty() && !stop.stop_requested())
                            result.pixels = platform::load_file_icon(target, {20, 20}, stop);
                    }
                } catch (...) { }
                if (stop.stop_requested() || !alive->load()) return;
                batch.push_back(std::move(result));
                // Publish before any potentially slow network item as well as in batches.
                if (batch.size() >= 32 || bookmark.path.starts_with("\\\\")) {
                    publish(std::move(batch)); batch.clear();
                }
            }
            if (!batch.empty() && !stop.stop_requested()) publish(std::move(batch));
        });
    }

    std::string bookmark_display_title(const BookmarkSettings &bookmark) const
    {
        if (bookmark.title.find_first_not_of(" \t\r\n") != std::string::npos) return bookmark.title;
        if (bookmark.kind == "separator") return {};
        if (bookmark.kind == "group") return i18n_.text("bookmark.unnamed_group");
        return path::display_name(path::from_utf8(bookmark.path));
    }

    void rebuild_bookmark_model()
    {
        if (!bookmark_model_) return;
        std::vector<BookmarkInfo> rows;
        rows.reserve(settings_.bookmarks.size());
        int root_index = 0;
        for (const auto &bookmark : settings_.bookmarks) {
            BookmarkInfo row{};
            row.id = bookmark.id;
            row.parent_id = bookmark.parent_id;
            row.path = bookmark.path;
            row.kind = bookmark_display_kind(bookmark);
            row.title = bookmark_display_title(bookmark);
            row.show_name = bookmark.show_name;
            row.root_index = bookmark.parent_id.empty() ? root_index++ : -1;
            if (bookmark.kind != "separator" && !bookmark.icon.empty() && BundledIconCatalog::is_reference(bookmark.icon)) {
                row.icon = custom_icon(bookmark.icon, 20);
                row.has_icon = row.icon.size().width > 0;
            }
            if (bookmark.kind != "group" && bookmark.kind != "separator" && !row.has_icon) {
                if (const auto *metadata = bookmark_metadata(bookmark); metadata && metadata->pixels.valid()) {
                    const auto &pixels = metadata->pixels;
                    row.icon = slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(pixels.width, pixels.height,
                        reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data())));
                    row.has_icon = true;
                }
            }
            if (row.title.empty() && bookmark.kind != "group") {
                row.title = path::display_name(path::from_utf8(bookmark.path));
            }
            row.bar_width = bookmark.kind == "separator" ? 10.0f
                : !bookmark.show_name ? 28.0f
                : static_cast<float>(std::clamp(28.0 + estimate_text_width_em(std::string(row.title))
                    * std::max(13.0f, settings_.font_size), 36.0, 180.0));
            rows.push_back(std::move(row));
        }
        ++bookmark_model_revision_;
        bookmark_model_->set_vector(std::move(rows));
    }

    void refresh_bookmarks()
    {
        rebuild_bookmark_model();
        request_bookmark_metadata();
        if (bookmark_organizer_visible_) rebuild_bookmark_organizer_model();
        for (int pane = 0; pane < 4; ++pane) update_pane_view(pane);
        if (!bookmark_organizer_backup_) save_settings();
        push_shell_state();
    }

    void rebuild_sidebar(int pane, const std::filesystem::path &current)
    {
        if (!valid_pane(pane)) return;
        if (!app_) { sidebar_view_keys_[pane].clear(); return; }
        if (!sidebar_workers_[pane]) sidebar_workers_[pane] = std::make_unique<LatestTaskWorker>(2);
        const auto generation = ++sidebar_generations_[pane];
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        auto sidebar = sidebar_states_[pane];
        auto bookmarks = settings_.bookmarks;
        for (auto &bookmark : bookmarks)
            if (bookmark.kind != "group") bookmark.kind = bookmark_display_kind(bookmark);
        auto cut_paths = cut_paths_;
        const auto show_hidden = settings_.show_hidden_files;
        std::vector<FileEntry> current_folders;
        if (const auto *tab = active_tab(pane))
            for (const auto &entry : tab->files.all_entries())
                if (entry.directory && current_folders.size() < 2000) current_folders.push_back(entry);
        std::map<std::string, std::string> labels;
        for (const auto key : {"sidebar.bookmarks", "sidebar.quick_access", "sidebar.drives",
                "sidebar.volumes", "sidebar.home", "sidebar.desktop", "sidebar.documents", "sidebar.downloads",
                "sidebar.this_pc", "sidebar.control_panel"}) labels[key] = i18n_.text(key);
        sidebar_workers_[pane]->submit([this, pane, current, generation, alive, dispatch_mutex,
            sidebar = std::move(sidebar), bookmarks = std::move(bookmarks), cut_paths = std::move(cut_paths),
            current_folders = std::move(current_folders), labels = std::move(labels), show_hidden](std::stop_token stop) mutable {
        if (stop.stop_requested() || !alive->load()) return;
        // Plain snapshots cross the thread boundary; Slint models remain UI-owned.
        struct SnapshotEntry {
            std::string id, label, path, kind;
            int depth = 0;
            bool disabled = false, expandable = false, expanded = false, selected = false, cut = false;
        };
        const auto translate = [&labels](const std::string &key) {
            const auto it = labels.find(key);
            return it == labels.end() ? key : it->second;
        };
        std::vector<SnapshotEntry> entries;
        const auto add_section = [&](std::string id, std::string label) {
            SnapshotEntry item{};
            item.id = std::move(id);
            item.label = std::move(label);
            item.kind = "section";
            item.disabled = true;
            entries.push_back(std::move(item));
        };
        const auto add_location = [&](std::string id, std::string label,
                                      const std::filesystem::path &target,
                                      std::string kind, int depth,
                                      bool expandable, bool expanded) {
            SnapshotEntry item{};
            item.id = std::move(id);
            item.label = std::move(label);
            item.path = path::to_utf8(target);
            item.kind = std::move(kind);
            item.depth = depth;
            item.expandable = expandable;
            item.expanded = expanded;
            item.selected = path::equivalent_lexical(target, current);
            item.cut = std::any_of(cut_paths.begin(), cut_paths.end(),
                [&target](const auto &cut) {
                    return path::equivalent_lexical(cut, target);
                });
            item.disabled = false;
            if (item.selected) {
                sidebar.selected_index = static_cast<int>(entries.size());
            }
            entries.push_back(std::move(item));
        };
        sidebar.selected_index = -1;

        if (sidebar.mode == "search") {
            // The search panel is rendered directly; do not enumerate the
            // folder tree while it is active.
        } else if (sidebar.mode == "bookmarks") {
            add_section("bookmarks", translate("sidebar.bookmarks"));
            if (!bookmarks.empty()) {
                std::function<void(const std::string &, int)> append_bookmarks;
                append_bookmarks = [&](const std::string &parent_id, int depth) {
                    for (const auto &bookmark : bookmarks) {
                        if (bookmark.parent_id != parent_id) continue;
                        const auto id = "bookmark:" + bookmark.id;
                        if (bookmark.kind == "group") {
                            SnapshotEntry item{};
                            item.id = id;
                            item.label = bookmark.title;
                            item.kind = "folder";
                            item.depth = depth;
                            item.expandable = true;
                            item.expanded = sidebar.expanded.contains(id);
                            entries.push_back(std::move(item));
                            if (sidebar.expanded.contains(id)) {
                                append_bookmarks(bookmark.id, depth + 1);
                            }
                        } else {
                            const auto target = path::from_utf8(bookmark.path);
                            const auto label = bookmark.title.empty()
                                ? path::display_name(target) : bookmark.title;
                            add_location(id, label, target,
                                bookmark.kind == "folder" ? "bookmark" : "document",
                                depth, false, false);
                        }
                    }
                };
                append_bookmarks("", 0);
            } else {
                for (const auto &location : platform::known_locations()) {
                    if (!location.path.empty()) {
                        add_location("builtin:" + location.id,
                            translate(location.label_key), location.path,
                            "bookmark", 0, false, false);
                    }
                }
            }
        } else {
            add_section("quick-access", translate("sidebar.quick_access"));
            for (const auto &location : platform::known_locations()) {
                if (!location.path.empty()) {
                    add_location("known:" + location.id,
                        translate(location.label_key), location.path,
                        location.kind, 0, false, false);
                }
            }
            add_section("drives", translate("sidebar.drives"));
            std::size_t appended_folders = 0;
            constexpr std::size_t maximum_tree_rows = 2000;
            constexpr int maximum_tree_depth = 32;
            std::function<void(const std::filesystem::path &, int)> append_children;
            append_children = [&](const std::filesystem::path &parent, int depth) {
                if (stop.stop_requested() || depth > maximum_tree_depth || appended_folders >= maximum_tree_rows) {
                    return;
                }
                std::vector<std::filesystem::path> children;
                std::unordered_set<std::filesystem::path> links;
                std::error_code error;
                if (path::equivalent_lexical(parent, current)) {
                    for (const auto &entry : current_folders) {
                        if (entry.directory
                            && !platform::is_file_package(entry.path)
                            && (show_hidden || !entry.hidden)) {
                            children.push_back(entry.path);
                            if (entry.symlink) links.insert(entry.path);
                        }
                        if (children.size() >= maximum_tree_rows) break;
                    }
                } else {
                    std::filesystem::directory_iterator iterator(parent,
                        std::filesystem::directory_options::skip_permission_denied, error);
                    const std::filesystem::directory_iterator end;
                    while (!stop.stop_requested() && !error && iterator != end && children.size() < maximum_tree_rows) {
                        const auto entry = *iterator;
                        iterator.increment(error);
#if defined(_WIN32)
                        // Inspect the directory entry without connecting to a reparse target.
                        const auto attributes = GetFileAttributesW(path::for_io(entry.path()).c_str());
                        const bool directory = attributes != INVALID_FILE_ATTRIBUTES
                            && (attributes & FILE_ATTRIBUTE_DIRECTORY);
                        const bool link = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
                        std::error_code status_error;
                        const bool directory = entry.is_directory(status_error);
                        const bool link = entry.is_symlink(status_error);
#endif
                        if (directory
                            && !platform::is_file_package(entry.path())
                            && (show_hidden || !path::is_hidden(entry.path()))) {
                            children.push_back(entry.path());
                            if (link) links.insert(entry.path());
                        }
                    }
                }
                std::sort(children.begin(), children.end(),
                    [](const auto &left, const auto &right) {
                        return path::to_utf8(left.filename())
                            < path::to_utf8(right.filename());
                    });
                for (const auto &child : children) {
                    if (appended_folders++ >= maximum_tree_rows) break;
                    const auto id = "folder:" + path::to_utf8(path::normalize(child));
                    const bool current_branch = path::is_same_or_descendant(current, child);
                    const bool expandable = !links.contains(child);
                    const bool expanded = expandable && (sidebar.expanded.contains(id)
                        || (current_branch && !sidebar.collapsed.contains(id)));
                    add_location(id, path::display_name(child), child, "folder",
                                 depth, expandable, expanded);
                    if (expanded) append_children(child, depth + 1);
                }
            };
            for (const auto &root_path : platform::filesystem_roots()) {
                const auto normalized_root = path::normalize(root_path);
                const auto root_id = "drive:" + path::to_utf8(normalized_root);
                const bool contains_current = path::is_same_or_descendant(current, normalized_root);
                const bool expanded = sidebar.expanded.contains(root_id)
                    || (contains_current && !sidebar.collapsed.contains(root_id));
                auto root_label = path::display_name(normalized_root);
                if (root_label.empty()) {
                    root_label = path::to_utf8(normalized_root);
                }
                add_location(root_id, root_label, normalized_root, "drive", 0, true, expanded);
                if (expanded) append_children(normalized_root, 1);
            }
        }
        if (stop.stop_requested() || !alive->load()) return;
        std::lock_guard lock(*dispatch_mutex);
        if (!alive->load()) return;
        slint::invoke_from_event_loop([this, pane, generation, alive, selected = sidebar.selected_index,
                                      entries = std::move(entries)]() mutable {
            if (!alive->load() || sidebar_generations_[pane] != generation) return;
            std::vector<SidebarEntry> rows;
            rows.reserve(entries.size());
            for (auto &item : entries) {
                SidebarEntry row{};
                row.id = item.id; row.label = item.label; row.path = item.path; row.kind = item.kind;
                row.depth = item.depth; row.disabled = item.disabled; row.expandable = item.expandable;
                row.expanded = item.expanded; row.selected = item.selected; row.cut = item.cut;
                rows.push_back(std::move(row));
            }
            sidebar_states_[pane].selected_index = selected;
            sidebar_models_[pane]->set_vector(std::move(rows));
            if (sidebar_focus_pending_[pane]) {
                sidebar_focus_pending_[pane] = false;
                ++sidebar_states_[pane].focus_token;
            }
            update_pane_view(pane);
            push_shell_state();
        });
        });
    }

    void set_sidebar_mode(int pane, std::string mode)
    {
        if (!valid_pane(pane)
            || (mode != "tree" && mode != "bookmarks" && mode != "search")) {
            return;
        }
        sidebar_states_[pane].visible = true;
        sidebar_states_[pane].mode = std::move(mode);
        if (sidebar_states_[pane].mode == "search") ++sidebar_states_[pane].search_focus_token;
        update_pane_view(pane);
    }

    void focus_sidebar_current(int pane)
    {
        if (!valid_pane(pane)) {
            return;
        }
        auto *tab = active_tab(pane);
        if (!tab) {
            return;
        }
        sidebar_states_[pane].visible = true;
        sidebar_states_[pane].mode = "tree";
        // Force-expand every ancestor of the current directory, overriding
        // any manual collapse, so the tree branch is fully open for reveal.
        auto ancestor = tab->directory;
        while (true) {
            const auto id = "folder:" + path::to_utf8(path::normalize(ancestor));
            sidebar_states_[pane].collapsed.erase(id);
            sidebar_states_[pane].expanded.insert(id);
            const auto parent = ancestor.parent_path();
            if (parent.empty() || parent == ancestor) {
                break;
            }
            ancestor = parent;
        }
        for (const auto &root_path : drive_paths_) {
            const auto id = "drive:" + path::to_utf8(path::normalize(root_path));
            sidebar_states_[pane].collapsed.erase(id);
        }
        sidebar_focus_pending_[pane] = true;
        sidebar_view_keys_[pane].clear();
        update_pane_view(pane);
    }

    void toggle_sidebar_node(int pane, const std::string &id)
    {
        if (!valid_pane(pane)) {
            return;
        }
        if (sidebar_states_[pane].expanded.erase(id)) {
            sidebar_states_[pane].collapsed.insert(id);
        } else if (sidebar_states_[pane].collapsed.erase(id)) {
            sidebar_states_[pane].expanded.insert(id);
        } else {
            sidebar_states_[pane].expanded.insert(id);
        }
        update_pane_view(pane);
    }

    void open_resolved_bookmark(int pane, const std::filesystem::path &target,
                                const std::string &arguments, bool administrator,
                                int kind)
    {
        if (kind == 1) { navigate_directory(pane, target, {}); return; }
        if (kind == 3) {
            show_toast(i18n_.format("error.scan", {path::to_utf8(target)}));
            return;
        }
        if (const auto language = script::MacroRegistry::language_for_path(target)) {
            execute_bookmark_script(pane, target, arguments, *language);
            return;
        }
        launch_path_async(pane, target, arguments, administrator);
    }

    void open_bookmark(int pane, const std::string &id)
    {
        const auto index = bookmark_index(id);
        if (!index || !valid_pane(pane)) return;
        const auto &bookmark = settings_.bookmarks[*index];
        if (bookmark.kind == "group") {
            const auto sidebar_id = "bookmark:" + bookmark.id;
            toggle_sidebar_node(pane, sidebar_id);
            return;
        }
        const auto target = path::from_utf8(bookmark.path);
        const auto arguments = bookmark.arguments;
        const auto administrator = bookmark.run_as_administrator;
        resolve_navigation(pane, target, [this, pane, target, arguments, administrator](int kind) {
            if (kind == 3) {
                authenticate_network_path_async(pane, target,
                    [this, pane, target, arguments, administrator](bool connected) {
                        if (!connected) return;
                        resolve_navigation(pane, target,
                            [this, pane, target, arguments, administrator](int resolved_kind) {
                                open_resolved_bookmark(pane, target, arguments,
                                                       administrator, resolved_kind);
                            });
                    });
                return;
            }
            open_resolved_bookmark(pane, target, arguments, administrator, kind);
        });
    }

    void execute_bookmark_script(int pane, const std::filesystem::path &target,
                                 const std::string &arguments,
                                 script::ScriptLanguage language)
    {
        if (!script_host_ || !script_host_->has_engine(language)
            || (language == script::ScriptLanguage::Python && python_unavailable_)) {
            show_toast(i18n_.text("macro.disabled"));
            return;
        }
        script::ScriptInvocation invocation;
        invocation.language = language;
        invocation.file = target;
        invocation.timeout = std::chrono::seconds(30);
        invocation.arguments["pane"] = static_cast<std::int64_t>(pane + 1);
        invocation.arguments["arguments"] = arguments;
        if (const auto *tab = active_tab(pane)) {
            invocation.arguments["tab"] = static_cast<std::int64_t>(tab->id);
            invocation.arguments["directory"] = path::to_utf8(tab->directory);
        }
        auto execution = std::make_shared<script::ScriptExecutionResult>();
        const auto label = path::display_name(target);
        queue_operation(label, true,
            [this, invocation = std::move(invocation), execution](std::stop_token stop) mutable {
                std::stop_callback callback(stop, [this] {
                    const auto run = active_script_run_.load(std::memory_order_acquire);
                    if (run && script_host_) script_host_->cancel(run);
                });
                *execution = script_host_->execute(invocation,
                    [this](std::uint64_t run) {
                        active_script_run_.store(run, std::memory_order_release);
                    });
                active_script_run_.store(0, std::memory_order_release);
                platform::OperationResult result;
                result.total = 1;
                result.succeeded = execution->succeeded() ? 1 : 0;
                result.failed = execution->succeeded() ? 0 : 1;
                return result;
            },
            [this, execution, label](platform::OperationResult) {
                if (execution->succeeded()) show_toast(label);
                else show_toast(execution->error.empty()
                    ? i18n_.text("bookmark.execution_failed") : execution->error);
            });
    }

    void apply_bookmark_properties(std::string name, std::string icon,
                                   std::string type, std::string target,
                                   std::string arguments, bool administrator, bool show_name)
    {
        const auto index = bookmark_index(bookmark_properties_id_);
        if (!index || name.empty()
            || (type != "folder" && type != "file" && type != "group")) return;
        auto &bookmark = settings_.bookmarks[*index];
        bookmark.title = std::move(name);
        bookmark.show_name = show_name;
        bookmark.kind = type;
        if (type == "group") {
            bookmark.path.clear();
            bookmark.icon.clear();
            bookmark.arguments.clear();
            bookmark.run_as_administrator = false;
        } else {
            if (target.empty()) return;
            bookmark.path = path::to_utf8(path::normalize(path::from_utf8(target)));
            bookmark.icon = std::move(icon);
            bookmark.arguments = type == "file" ? std::move(arguments) : "";
            bookmark.run_as_administrator = type == "file" && administrator;
        }
        refresh_bookmarks();
    }

    void remove_bookmark_dialog(int pane, const std::string &id)
    {
        (void)pane;
        const auto index = bookmark_index(id);
        if (!index) return;
        std::unordered_set<std::string> removed{id};
        // A leaf deletion must never walk toward or remove its parent group.
        // Descendant collection is enabled only when the selected item itself
        // is a group.
        if (settings_.bookmarks[*index].kind == "group") {
            bool changed = true;
            while (changed) {
                changed = false;
                for (const auto &bookmark : settings_.bookmarks) {
                    if (removed.contains(bookmark.parent_id)
                        && removed.insert(bookmark.id).second) changed = true;
                }
            }
        }
        std::erase_if(settings_.bookmarks, [&](const BookmarkSettings &bookmark) {
            return removed.contains(bookmark.id);
        });
        refresh_bookmarks();
        show_toast(i18n_.text("sidebar.bookmark_removed"));
    }

    // Returns the id of the newly created bookmark, or an empty string when an
    // equivalent bookmark already exists under the same parent.
    std::string add_bookmark_target(int pane, const std::filesystem::path &target,
                                    std::string parent_id)
    {
        const auto normalized = path::to_utf8(path::normalize(target));
        const auto exists = std::any_of(settings_.bookmarks.begin(), settings_.bookmarks.end(),
            [&](const BookmarkSettings &bookmark) {
                return bookmark.kind != "group" && bookmark.parent_id == parent_id
                    && path::equivalent_lexical(path::from_utf8(bookmark.path), target);
            });
        if (exists) return {};
        BookmarkSettings bookmark;
        bookmark.id = next_bookmark_id();
        bookmark.title = path::display_name(target);
        bookmark.path = normalized;
        bookmark.parent_id = std::move(parent_id);
        bookmark.kind = is_browsable_directory(target) ? "folder" : "file";
        const auto created = bookmark.id;
        settings_.bookmarks.push_back(std::move(bookmark));
        refresh_bookmarks();
        show_toast(i18n_.text("sidebar.bookmark_added"));
        return created;
    }

    // Moves an existing bookmark so it sits immediately before/after `target_id`
    // in the flat settings list, mirroring on_bookmark_bar_drop's placement.
    void reorder_bookmark_near(const std::string &id, const std::string &target_id,
                               bool insert_after)
    {
        if (id.empty() || target_id.empty() || id == target_id) return;
        const auto source = bookmark_index(id);
        if (!source) return;
        auto moved = settings_.bookmarks[*source];
        settings_.bookmarks.erase(settings_.bookmarks.begin()
            + static_cast<std::ptrdiff_t>(*source));
        const auto target = bookmark_index(target_id);
        const auto insertion = target
            ? std::min(settings_.bookmarks.size(), *target + (insert_after ? 1u : 0u))
            : settings_.bookmarks.size();
        settings_.bookmarks.insert(settings_.bookmarks.begin()
            + static_cast<std::ptrdiff_t>(insertion), std::move(moved));
        refresh_bookmarks();
    }

    void add_current_bookmark(int pane, std::string parent_id = {})
    {
        auto *tab = active_tab(pane);
        if (!tab) return;
        auto target = tab->directory;
        const auto selection = tab->files.selected_paths();
        if (selection.size() == 1) target = selection.front();
        add_bookmark_target(pane, target, std::move(parent_id));
    }

    void refresh_system_drives_after_dialog()
    {
        refresh_drive_bar();
        system_drive_refresh_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(1200), [this] { refresh_drive_bar(); });
    }

    void safely_remove_drive(const std::filesystem::path &drive)
    {
        void *owner = nullptr;
#if defined(_WIN32)
        if (app_) owner = (*app_)->window().win32_hwnd();
#endif
        std::string error;
        if (!platform::safely_remove_drive(drive, owner, error)) {
            if (!error.empty()) show_toast(error);
            return;
        }
        show_toast(i18n_.format("tools.safe_remove_requested",
            {path::to_utf8(drive)}));
        refresh_system_drives_after_dialog();
    }

    void show_network_drive_dialog(bool connect)
    {
        void *owner = nullptr;
#if defined(_WIN32)
        if (app_) owner = (*app_)->window().win32_hwnd();
#endif
        std::string error;
        if (!platform::show_network_drive_dialog(owner, connect, error)
            && !error.empty()) {
            show_toast(error);
        }
        refresh_system_drives_after_dialog();
    }

    bool synchronize_system_folder_view_options(bool report_error = false)
    {
        bool show_hidden = settings_.show_hidden_files;
        bool show_extensions = settings_.show_file_extensions;
        std::string error;
        if (!platform::read_system_folder_view_options(
                show_hidden, show_extensions, error)) {
            if (report_error && !error.empty()) show_toast(error);
            return false;
        }
        if (show_hidden == settings_.show_hidden_files
            && show_extensions == settings_.show_file_extensions) return true;
        settings_.show_hidden_files = show_hidden;
        settings_.show_file_extensions = show_extensions;
        if (settings_draft_) {
            settings_draft_->show_hidden_files = show_hidden;
            settings_draft_->show_file_extensions = show_extensions;
            rebuild_settings_rows();
        }
        ++folder_options_revision_;
        for (auto &pane : panes_) for (auto &tab : pane.tabs())
            tab.files.set_display_options(settings_.show_hidden_files,
                                          settings_.folders_first);
        for (int pane = 0; pane < 4; ++pane) {
            row_models_[pane] = make_file_row_model(pane);
            update_pane_view(pane);
        }
        save_settings();
        push_shell_state();
        return true;
    }

    void show_system_folder_options()
    {
        void *owner = nullptr;
#if defined(_WIN32)
        if (app_) owner = (*app_)->window().win32_hwnd();
#endif
        std::string error;
        if (!platform::show_system_folder_options(owner, error)) {
            if (!error.empty()) show_toast(error);
            return;
        }
        synchronize_system_folder_view_options();
        system_folder_options_poll_count_ = 0;
        system_folder_options_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(500), [this] {
                synchronize_system_folder_view_options();
                if (++system_folder_options_poll_count_ >= 240)
                    system_folder_options_timer_.stop();
            });
    }

    void refresh_drive_bar()
    {
        if (!drive_metadata_worker_) drive_metadata_worker_ = std::make_unique<LatestTaskWorker>();
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        const auto previous = drive_paths_;
        const auto previous_removable = removable_drives_;
        const auto generation = ++drive_metadata_generation_;
        drive_metadata_worker_->submit([this, alive, dispatch_mutex, previous,
                                        previous_removable, generation](std::stop_token stop) {
            auto roots = platform::filesystem_roots();
            auto removable = platform::removable_drives();
            if (stop.stop_requested() || !alive->load()
                || (roots == previous && removable == previous_removable)) return;
            {
                std::lock_guard dispatch_lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, alive, generation, roots, removable] {
                    if (!alive->load() || generation != drive_metadata_generation_) return;
                    drive_paths_ = roots;
                    removable_drives_ = removable;
                    std::vector<DriveInfo> drives;
                    for (const auto &drive : roots) {
                        DriveInfo item{};
                        item.path = path::to_utf8(drive);
                        item.label = item.path;
#if defined(__APPLE__)
                        item.label = drive == std::filesystem::path("/") ? "/" : path::display_name(drive);
#endif
                        drives.push_back(std::move(item));
                    }
                    drive_model_->set_vector(std::move(drives));
                    std::vector<DriveInfo> removable_rows;
                    removable_rows.reserve(removable.size());
                    for (const auto &drive : removable) {
                        DriveInfo item{};
                        item.path = path::to_utf8(drive.path);
                        item.label = drive.label;
                        removable_rows.push_back(std::move(item));
                    }
                    removable_drive_model_->set_vector(std::move(removable_rows));
                    mark_native_menu_models_changed();
                    for (int pane=0;pane<settings_.pane_count;++pane) update_pane_view(pane);
                    push_shell_state();
                });
            }
            for (std::size_t index=0;index<roots.size();++index) {
                if (stop.stop_requested() || !alive->load()) return;
                auto pixels = platform::load_file_icon(roots[index], {20,20}, stop);
                if (!pixels.valid() || stop.stop_requested()) continue;
                std::lock_guard dispatch_lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, alive, generation, index, pixels=std::move(pixels)] {
                    if (!alive->load() || generation != drive_metadata_generation_) return;
                    auto item=drive_model_->row_data(index);
                    if (!item) return;
                    item->icon=slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(pixels.width,pixels.height,
                        reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data())));
                    item->has_icon=true;
                    drive_model_->set_row_data(index,*item);
                });
            }
            for (std::size_t index = 0; index < removable.size(); ++index) {
                if (stop.stop_requested() || !alive->load()) return;
                auto pixels = platform::load_file_icon(removable[index].path, {20,20}, stop);
                if (!pixels.valid() || stop.stop_requested()) continue;
                std::lock_guard dispatch_lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, alive, generation, index,
                                               pixels=std::move(pixels)] {
                    if (!alive->load() || generation != drive_metadata_generation_) return;
                    auto item = removable_drive_model_->row_data(index);
                    if (!item) return;
                    item->icon = slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(
                        pixels.width, pixels.height,
                        reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data())));
                    item->has_icon = true;
                    removable_drive_model_->set_row_data(index, *item);
                    mark_native_menu_models_changed();
                    sync_native_menu_state();
                });
            }
        });
    }

    void notify_folder_icons()
    {
        if (folder_icon_update_timer_.running()) return;
        folder_icon_update_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(16), [this] {
            ++folder_icon_revision_;
            for (const auto &view : views_) view.update_folder_icons(folder_icon_revision_);
        });
    }

    slint::Image native_item_icon(const std::filesystem::path &source)
    {
        if (source.empty()) return folder_icon_;
        const auto key = path::comparison_name(path::normalize(source));
        if (auto it = folder_icons_.find(key); it != folder_icons_.end()) {
            it->second.last_use = ++folder_icon_clock_;
            return it->second.image;
        }
        if (!folder_icon_worker_) {
            ThumbnailWorkerOptions options;
            options.max_workers = 4;
            options.cache_by_source_metadata = false;
            folder_icon_worker_ = std::make_unique<ThumbnailWorker>(platform::load_file_icon, options);
        }
        if (folder_icons_.size() >= 4096) {
            const auto oldest = std::min_element(folder_icons_.begin(), folder_icons_.end(),
                [](const auto &a, const auto &b) { return a.second.last_use < b.second.last_use; });
            if (oldest->second.request) folder_icon_worker_->cancel(oldest->second.request);
            folder_icons_.erase(oldest);
        }
        auto &slot = folder_icons_[key];
        slot.last_use = ++folder_icon_clock_;
        slot.image = folder_icon_;
        const auto alive = bookmark_async_alive_;
        slot.request = folder_icon_worker_->request(folder_icon_worker_->current_generation(),
            {source, {20, 20}}, [this, key, alive](ThumbnailResult result) {
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, key, alive, result = std::move(result)] {
                    if (!alive->load()) return;
                    auto it = folder_icons_.find(key);
                    if (it == folder_icons_.end() || it->second.request != result.request_id) return;
                    it->second.request = 0;
                    if (!result.pixels || !result.pixels->valid()) return;
                    const auto &p = *result.pixels;
                    it->second.image = slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(
                        p.width, p.height, reinterpret_cast<const slint::Rgba8Pixel *>(p.rgba.data())));
                    notify_folder_icons();
                });
            });
        return slot.image;
    }

    void invalidate_item_icon(const std::filesystem::path &source, bool children = false)
    {
        if (folder_icons_.empty()) return;
        const auto key = path::comparison_name(path::normalize(source));
        const auto discard = [this](const auto &entry) {
            if (entry.second.request) folder_icon_worker_->cancel(entry.second.request);
            notify_folder_icons();
        };
        if (children) {
            std::erase_if(folder_icons_, [&](const auto &entry) {
                if (entry.first != key && entry.first.parent_path() != key) return false;
                discard(entry);
                return true;
            });
        } else if (auto it = folder_icons_.find(key); it != folder_icons_.end()) {
            discard(*it);
            folder_icons_.erase(it);
        }
    }

    void initialize_shell_icons()
    {
        // Match the native Shell/OLE context used before asynchronous startup.
        // Resolve this shared image on the main thread before wiring any view.
        std::stop_source stop;
        auto pixels = platform::load_file_icon(platform::home_directory(),
                                               {32, 32}, stop.get_token());
        if (!pixels.valid()) return;
        const auto *raw = reinterpret_cast<const slint::Rgba8Pixel *>(pixels.rgba.data());
        slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer(
            pixels.width, pixels.height, raw);
        folder_icon_ = slint::Image(std::move(buffer));
    }

    void ensure_thumbnail_worker()
    {
        if (thumbnail_worker_) return;
        ThumbnailWorkerOptions options;
        options.physical_core_count = platform::physical_core_count();
        options.max_workers = 8;
        options.memory_cache_bytes = 192ull * 1024ull * 1024ull;
        options.persistent_cache_bytes = 1024ull * 1024ull * 1024ull;
        options.item_timeout = std::chrono::milliseconds(4000);
        auto base = settings_store_.active_path().parent_path();
        if (base.empty()) base = user_directory_;
        options.persistent_cache_directory = base / "cache" / "thumbnails";
        thumbnail_worker_ = std::make_unique<ThumbnailWorker>(
            platform::load_thumbnail, std::move(options));
    }

    using FileTypeIcons = std::vector<std::pair<std::string, std::shared_ptr<const ThumbnailPixels>>>;

    struct WatchDispatchPart {
        Clock::time_point observed_at{};
        FileTypeIcons icons;
        std::vector<FileEntry> updates;
        std::vector<std::filesystem::path> removed;
        std::unordered_set<std::filesystem::path> size_dirty;
        bool rescan = false;
    };

    // ReadDirectoryChanges/FSEvents may produce many batches while a build,
    // download or editor is writing below a recursively watched folder. Keep
    // those batches off Slint's event queue: at most one UI callback is posted
    // per pane, and the existing refresh timer drains the accumulated work.
    struct WatchDispatch {
        struct CachedSize {
            std::filesystem::path name;
            std::optional<std::uintmax_t> bytes;
        };

        // Pending slots are reserved before a walk. A change erases the slot,
        // so even a late result from before the notification cannot refill it.
        std::unordered_map<std::filesystem::path, CachedSize> sizes;
        std::optional<path::DirectoryIdentity> identity;
        std::uint64_t epoch = 0;
        std::uint64_t activation = 0;
        bool foreground = true;
        bool started_before_ready = false;
        std::mutex mutex;
        std::vector<WatchDispatchPart> parts;
        std::size_t changes = 0;
        bool rescan = false;
        bool ui_posted = false;
    };

    static FileTypeIcons load_file_type_icons(const std::vector<FileEntry> &entries,
                                              const std::shared_ptr<FileIconCache> &cache,
                                              std::stop_token stop = {})
    {
        FileTypeIcons result;
        std::unordered_set<std::string> requested;
        for (const auto &entry : entries) {
            if (stop.stop_requested()) break;
            if (entry.directory || entry.shell_item) continue;
            auto key = FileIconCache::key(entry.extension);
            if (!requested.insert(key).second) continue;
            if (auto pixels = cache->get(key, stop)) result.emplace_back(std::move(key), std::move(pixels));
        }
        return result;
    }

    void install_file_type_icons(const FileTypeIcons &icons)
    {
        for (const auto &[key, pixels] : icons) {
            if (file_type_icon_images_.contains(key)) continue;
            const auto *raw = reinterpret_cast<const slint::Rgba8Pixel *>(pixels->rgba.data());
            file_type_icon_images_.emplace(key, slint::Image(slint::SharedPixelBuffer<slint::Rgba8Pixel>(
                pixels->width, pixels->height, raw)));
            file_type_icon_order_.push_back(key);
            while (file_type_icon_images_.size() > 1024) {
                file_type_icon_images_.erase(file_type_icon_order_.front());
                file_type_icon_order_.pop_front();
            }
        }
    }

    void request_visible_file_type_icons()
    {
        std::vector<FileEntry> missing;
        std::unordered_set<std::string> requested;
        for (int pane = 0; pane < settings_.pane_count; ++pane) {
            const auto *tab = active_tab(pane);
            const auto &range = thumbnail_ranges_[pane];
            if (!tab || range.tab_id != tab->id || range.last < range.first
                || tab->files.visible_count() == 0) continue;
            const auto last = std::min(range.last, static_cast<int>(tab->files.visible_count()) - 1);
            for (int row = range.first; row <= last; ++row) {
                const auto *entry = tab->files.visible_entry(row);
                if (!entry || entry->directory || entry->shell_item) continue;
                const auto key = FileIconCache::key(entry->extension);
                if (!file_type_icon_images_.contains(key) && requested.insert(key).second)
                    missing.push_back(*entry);
            }
        }
        if (missing.empty()) return;
        if (!file_type_icon_worker_) file_type_icon_worker_ = std::make_unique<LatestTaskWorker>();
        const auto cache = file_type_icon_cache_;
        const auto alive = bookmark_async_alive_;
        file_type_icon_worker_->submit([this, cache, alive, entries = std::move(missing)](std::stop_token stop) {
            auto icons = load_file_type_icons(entries, cache, stop);
            if (stop.stop_requested() || !alive->load()) return;
            slint::invoke_from_event_loop([this, alive, icons = std::move(icons)] {
                if (!alive->load()) return;
                install_file_type_icons(icons);
                for (int pane = 0; pane < settings_.pane_count; ++pane) schedule_thumbnail_view_update(pane);
            });
        });
    }

    void schedule_visible_images()
    {
        if (visible_images_timer_.running()) return;
        visible_images_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(16), [this] {
            request_visible_file_type_icons();
            if (thumbnail_worker_ && !thumbnail_worker_->paused()) request_visible_thumbnails();
        });
    }

    static std::string thumbnail_identity(const std::filesystem::path &value)
    {
        return path::to_utf8(path::normalize(value));
    }

    static std::string thumbnail_identity(const FileEntry &entry)
    {
        auto identity = thumbnail_identity(entry.path);
        // Folder artwork is the OS folder icon and does not need to be
        // invalidated every time the directory contents change. File previews
        // do: include the scan metadata so an overwritten file gets a fresh
        // thumbnail without discarding unrelated cached images.
        if (!entry.directory) {
            identity.push_back('\x1f');
            identity += std::to_string(entry.size);
            identity.push_back(':');
            const auto duration = entry.modified.time_since_epoch();
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration);
            const auto fraction = std::chrono::duration_cast<std::chrono::nanoseconds>(duration - seconds);
            identity += std::to_string(seconds.count()) + ":" + std::to_string(fraction.count());
        }
        return identity;
    }

    void cache_thumbnail(std::string identity, slint::Image image)
    {
        if (!thumbnail_images_.contains(identity)) {
            thumbnail_cache_order_.push_back(identity);
        }
        thumbnail_images_.insert_or_assign(identity, std::move(image));
        constexpr std::size_t max_ui_thumbnails = 8192;
        while (thumbnail_images_.size() > max_ui_thumbnails
               && !thumbnail_cache_order_.empty()) {
            auto oldest = std::move(thumbnail_cache_order_.front());
            thumbnail_cache_order_.pop_front();
            thumbnail_images_.erase(oldest);
        }
    }

    void schedule_thumbnail_view_update(int pane)
    {
        if (!valid_pane(pane)) return;
        thumbnail_view_pending_[pane] = true;
        if (thumbnail_view_update_scheduled_) return;
        thumbnail_view_update_scheduled_ = true;
        thumbnail_view_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(16), [this] {
                thumbnail_view_update_scheduled_ = false;
                for (int pane_index = 0; pane_index < settings_.pane_count; ++pane_index) {
                    if (!thumbnail_view_pending_[pane_index]) continue;
                    thumbnail_view_pending_[pane_index] = false;
                    update_pane_view(pane_index);
                }
            });
    }

    void thumbnail_range_changed(int pane, int first, int last)
    {
        auto *tab = active_tab(pane);
        if (!tab || first < 0 || last < first) return;
        thumbnail_ranges_[pane] = {first, last, tab->id};
        request_visible_file_type_icons();
        ensure_thumbnail_worker();
        // Immediately repaint from the UI image cache. Scrolling back to rows
        // already seen must not wait for the worker or persistent cache I/O.
        schedule_thumbnail_view_update(pane);
        thumbnail_worker_->pause_for_scrolling();
        thumbnail_resume_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(130), [this] {
                if (!thumbnail_worker_) return;
                thumbnail_worker_->resume_after_scrolling();
                request_visible_thumbnails();
            });
        queue_directory_size_request(pane);
    }

    void request_visible_thumbnails()
    {
        if (!thumbnail_worker_) return;
        const auto generation = thumbnail_worker_->begin_generation();
        for (int pane = 0; pane < settings_.pane_count; ++pane) {
            auto *tab = active_tab(pane);
            auto &range = thumbnail_ranges_[pane];
            if (!tab || range.last < range.first || range.tab_id != tab->id
                || tab->files.visible_count() == 0) {
                continue;
            }
            const auto first = static_cast<std::size_t>(std::clamp(
                range.first, 0, static_cast<int>(tab->files.visible_count()) - 1));
            const auto last_visible = static_cast<std::size_t>(std::clamp(
                range.last, static_cast<int>(first),
                static_cast<int>(tab->files.visible_count()) - 1));
            const auto prefetch_first = first > 24 ? first - 24 : 0;
            const auto prefetch_last = std::min(
                tab->files.visible_count() - 1, last_visible + 96);
            const auto tab_id = tab->id;
            // Visible rows go first, followed by a bounded look-ahead window.
            // Requesting an entire huge directory makes the visible work wait
            // behind thousands of thumbnails and needlessly churns caches.
            for (std::size_t row = prefetch_first; row <= prefetch_last; ++row) {
                const auto *entry = tab->files.visible_entry(row);
                if (!entry) continue;
                // Folder views request Shell icons separately from file previews.
                if (entry->directory) continue;
                const auto identity = thumbnail_identity(*entry);
                const bool visible_now = row >= first && row <= last_visible;
                if (thumbnail_images_.contains(identity)) continue;
                ThumbnailRequest request;
                request.path = entry->path;
                request.size = {64, 64};
                request.priority = visible_now
                    ? ThumbnailPriority::Visible : ThumbnailPriority::Prefetch;
                thumbnail_worker_->request(generation, std::move(request),
                    [this, pane, tab_id, identity, visible_now](ThumbnailResult result) {
                        auto pixels = std::move(result.pixels);
                        slint::invoke_from_event_loop(
                            [this, pane, tab_id, identity, visible_now,
                             pixels = std::move(pixels)] {
                                if (!pixels || !pixels->valid()) return;
                                auto *current = active_tab(pane);
                                const auto *raw = reinterpret_cast<const slint::Rgba8Pixel *>(
                                    pixels->rgba.data());
                                slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer(
                                    pixels->width, pixels->height, raw);
                                cache_thumbnail(identity, slint::Image(std::move(buffer)));
                                if (visible_now && current && current->id == tab_id) {
                                    schedule_thumbnail_view_update(pane);
                                }
                            });
                    });
            }
        }
    }

    std::shared_ptr<LazyRowsModel<FileRow>> make_file_row_model(int pane)
    {
        const auto alive = bookmark_async_alive_;
        return std::make_shared<LazyRowsModel<FileRow>>([this, alive, pane](std::size_t row) {
            return alive->load() ? make_file_row(pane, row) : FileRow{};
        });
    }

    FileRow make_file_row(int pane, std::size_t row)
    {
        const auto *tab = active_tab(pane);
        const auto *entry = tab ? tab->files.visible_entry(row) : nullptr;
        if (!entry) return {};
        FileRow item{};
        item.size_all = format_total_size(*entry);
        item.name = entry->name;
        if (!settings_.show_file_extensions && !entry->directory && !entry->grep_result && !entry->shell_item) {
            item.name = path::to_utf8(path::from_utf8(entry->name).stem());
        }
        item.path = path::to_utf8(entry->path);
        item.identity = entry->identity;
        if (entry->grep_result) {
            item.kind = std::to_string(entry->line) + ":"
                + std::to_string(entry->byte_column);
            item.size = "";
            item.modified = entry->excerpt;
        } else {
            item.kind = !entry->type_name.empty() ? entry->type_name
                : entry->directory ? i18n_.text("type.folder")
                : (entry->extension.empty() ? "—" : entry->extension.substr(1));
            item.size = entry->shell_item ? ""
                : entry->directory
                    ? std::string{}
                    : format_file_size(entry->size);
            item.modified = entry->shell_item ? "" : format_file_time(entry->modified);
        }
        item.directory = entry->directory;
        item.volume = entry->volume;
        if (entry->volume) {
            const auto kind = entry->volume_kind.empty() ? std::string("drive")
                                                         : entry->volume_kind;
            item.volume_kind = i18n_.text("volume.kind." + kind);
        }
        item.volume_used_ratio = -1.0f;
        if (entry->volume_capacity && entry->volume_available
            && *entry->volume_capacity > 0) {
            const auto available = std::min(*entry->volume_available,
                                            *entry->volume_capacity);
            item.volume_used_ratio = static_cast<float>(
                static_cast<double>(*entry->volume_capacity - available)
                / static_cast<double>(*entry->volume_capacity));
            item.volume_summary = i18n_.format("volume.free_of", {
                format_file_size(available), format_file_size(*entry->volume_capacity)});
        } else if (entry->volume) {
            item.volume_summary = i18n_.text("volume.capacity_unavailable");
        }
        item.selected = tab->files.is_selected(row);
        item.focused = static_cast<int>(row) == tab->files.focus_row();
        item.cut = std::any_of(cut_paths_.begin(), cut_paths_.end(),
            [entry](const std::filesystem::path &cut) {
                return path::equivalent_lexical(cut, entry->path);
            });
        item.hidden = entry->hidden;
        if (const auto image = thumbnail_images_.find(thumbnail_identity(*entry));
            image != thumbnail_images_.end()) {
            item.has_thumbnail = true;
            item.thumbnail = image->second;
        } else if (!entry->directory && !entry->shell_item) {
            if (const auto icon = file_type_icon_images_.find(FileIconCache::key(entry->extension));
                icon != file_type_icon_images_.end()) {
                item.has_thumbnail = true;
                item.thumbnail = icon->second;
            }
        }
        return item;
    }

    bool directory_size_column_visible() const
    {
        return std::any_of(settings_.columns.begin(), settings_.columns.end(),
            [](const auto &column) { return column.id == "size_all" && column.visible; });
    }

    void cancel_directory_sizes(int pane)
    {
        if (directory_size_worker_ && directory_size_states_[pane].tab_id != 0) {
            directory_size_worker_->cancel(pane);
        }
        directory_size_states_[pane] = {};
        directory_size_requests_[pane] = {};
        directory_size_viewport_timers_[pane].stop();
        directory_size_remaining_[pane] = 0;
        directory_size_sort_pending_[pane] = false;
    }

    void queue_directory_size_request(int pane)
    {
        if (pane < 0 || pane >= 4) return;
        if (!directory_size_column_visible()) {
            cancel_directory_sizes(pane);
            return;
        }
        auto *tab = active_tab(pane);
        if (!tab || tab->loading || !tab->error.empty() || pane >= settings_.pane_count) return;
        const auto &indices = tab->files.visible_indices();
        if (indices.empty()) {
            cancel_directory_sizes(pane);
            return;
        }
        const bool all = tab->files.sort_column() == SortColumn::SizeAll;
        std::size_t first = 0;
        std::size_t last = indices.size();
        if (!all) {
            const auto &visible = thumbnail_ranges_[pane];
            if (visible.tab_id == tab->id && visible.last >= visible.first) {
                first = std::min(indices.size(),
                    static_cast<std::size_t>(std::max(0, visible.first)));
                last = std::min(indices.size(),
                    static_cast<std::size_t>(std::max(0, visible.last + 1)));
            } else {
                // Slint reports the exact viewport shortly after layout. Bound
                // any work before that callback to one ordinary screen.
                last = std::min(indices.size(), std::size_t{32});
            }
        }
        if (first >= last) {
            cancel_directory_sizes(pane);
            return;
        }
        const auto &requested = directory_size_requests_[pane];
        if (directory_size_revisions_[pane] == tab->files.layout_revision()
            && requested.tab_id == tab->id && requested.all == all
            && (all || (requested.first <= first && requested.last >= last))) return;
        directory_size_requests_[pane] = {first, last, tab->id, all};
        directory_size_revisions_[pane] = tab->files.layout_revision();
        const auto &options = tab->network_volume
            ? settings_.network_folder_sizes : settings_.local_folder_sizes;
        if (directory_size_worker_) directory_size_worker_->set_paused(pane, true);
        directory_size_viewport_timers_[pane].start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(options.delay_ms), [this, pane] {
                request_directory_sizes(pane);
                if (directory_size_worker_) directory_size_worker_->set_paused(pane, false);
            });
    }

    void request_directory_sizes(int pane)
    {
        auto *tab = active_tab(pane);
        const auto requested = directory_size_requests_[pane];
        if (!tab || tab->id != requested.tab_id || tab->loading || tab->grep_mode
            || pane >= settings_.pane_count || !directory_size_column_visible()) {
            cancel_directory_sizes(pane);
            return;
        }
        const auto &entries = tab->files.all_entries();
        const auto &indices = tab->files.visible_indices();
        auto &state = directory_size_states_[pane];
        const auto &watch = watch_states_[pane];
        const auto dispatch = watch.tab_id == tab->id && watch.recursive ? watch.dispatch : nullptr;
        bool resume = state.tab_id == tab->id;
        std::unique_lock<std::mutex> cache_lock;
        if (dispatch) {
            cache_lock = std::unique_lock(dispatch->mutex);
            if (!dispatch->identity) dispatch->started_before_ready = true;
            resume = resume && size_request_epochs_[pane] == dispatch->epoch;
            size_request_epochs_[pane] = dispatch->epoch;
        }
        std::vector<DirectorySizeJob> jobs;
        const auto append = [&](std::size_t row) {
            const auto index = indices[row];
            const auto &entry = entries[index];
            if (entry.directory && !entry.symlink && !entry.shell_item && !entry.directory_size) {
                if (dispatch && dispatch->identity && dispatch->sizes.size() < 8192) {
                    const auto name = entry.path.filename();
                    dispatch->sizes.insert_or_assign(path::comparison_name(name),
                        WatchDispatch::CachedSize{name, std::nullopt});
                }
                jobs.push_back({index, entry.path});
            }
        };
        for (auto row = requested.first; row < std::min(requested.last, indices.size()); ++row) append(row);
        if (cache_lock.owns_lock()) cache_lock.unlock();
        state.tab_id = tab->id;
        if (jobs.empty()) {
            if (directory_size_worker_) directory_size_worker_->cancel(pane);
            directory_size_remaining_[pane] = 0;
            return;
        }
        if (!directory_size_worker_) {
            directory_size_worker_ = std::make_unique<DirectorySizeWorker>();
        }
        directory_size_remaining_[pane] = jobs.size();
        const auto &options = tab->network_volume
            ? settings_.network_folder_sizes : settings_.local_folder_sizes;
        const auto speed = options.speed == "low" ? ScanSpeed::Low
            : options.speed == "fast" ? ScanSpeed::Fast : ScanSpeed::Standard;
        state.generation = directory_size_worker_->start(pane, std::move(jobs), speed, resume);
        if (!directory_size_timer_.running()) {
            directory_size_timer_.start(slint::TimerMode::Repeated,
                std::chrono::milliseconds(100), [this] { apply_directory_sizes(); });
        }
    }

    void apply_directory_sizes()
    {
        if (!directory_size_worker_) return;
        for (const auto &result : directory_size_worker_->take_results()) {
            const int pane = result.channel;
            auto *tab = active_tab(pane);
            const auto &state = directory_size_states_[pane];
            if (!tab || tab->id != state.tab_id || result.generation != state.generation
                || pane >= settings_.pane_count || tab->loading) continue;
            if (directory_size_remaining_[pane] > 0) --directory_size_remaining_[pane];
            if (!tab->files.set_directory_size(result.entry_index,
                                               result.bytes, result.complete)) continue;
            const auto &watch = watch_states_[pane];
            if (result.complete && watch.tab_id == tab->id && watch.recursive && watch.dispatch) {
                const auto name = tab->files.all_entries()[result.entry_index].path.filename();
                std::lock_guard lock(watch.dispatch->mutex);
                const auto found = watch.dispatch->sizes.find(path::comparison_name(name));
                if (found != watch.dispatch->sizes.end() && found->second.name == name)
                    found->second.bytes = result.bytes;
            }
            const auto row = tab->files.visible_row_for_entry(result.entry_index);
            if (row >= 0) row_models_[pane]->invalidate_row(static_cast<std::size_t>(row));
            if (tab->files.sort_column() == SortColumn::SizeAll)
                directory_size_sort_pending_[pane] = true;
        }
        // Sorting is more expensive than replacing individual cells, so
        // coalesce totals and only reorder at most twice per second.
        const auto now = Clock::now();
        if (now - directory_size_sort_time_ >= std::chrono::milliseconds(500)) {
            directory_size_sort_time_ = now;
            for (int pane = 0; pane < settings_.pane_count; ++pane) {
                if (!directory_size_sort_pending_[pane]) continue;
                directory_size_sort_pending_[pane] = false;
                if (auto *tab = active_tab(pane)) {
                    tab->files.finalize_entries();
                    directory_size_revisions_[pane] = tab->files.layout_revision();
                    update_pane_view(pane);
                }
            }
        }
        if (std::all_of(directory_size_remaining_.begin(), directory_size_remaining_.end(),
                        [](std::size_t count) { return count == 0; })
            && std::none_of(directory_size_sort_pending_.begin(), directory_size_sort_pending_.end(),
                            [](bool pending) { return pending; })) directory_size_timer_.stop();
    }

    int visible_row_for_path(const TabState &tab,
                             const std::filesystem::path &target) const
    {
        for (std::size_t row = 0; row < tab.files.visible_count(); ++row) {
            const auto *entry = tab.files.visible_entry(row);
            if (entry && path::equivalent_lexical(entry->path, target)) {
                return static_cast<int>(row);
            }
        }
        return -1;
    }

    void update_pane_view(int pane)
    {
#if defined(__APPLE__)
        finish_finder_opens();
#endif
        if (!valid_pane(pane)) return;
        auto *tab = active_tab(pane);
        if (!tab) return;
        if (displayed_file_tabs_[pane] != tab->id) {
            end_file_pointer(pane);
            displayed_file_tabs_[pane] = tab->id;
            row_models_[pane] = make_file_row_model(pane);
            ++file_view_tokens_[pane];
            type_prefix_[pane].clear();
        }
        tab->files.set_display_options(settings_.show_hidden_files, settings_.folders_first);

        tab->files.set_natural_sort(settings_.name_sort_mode == "natural");
        // A network scan can append and finally re-sort rows while a row owns
        // the pointer. Resetting that virtual-list delegate makes Slint cancel
        // its pointer grab before the movement threshold can start native D&D.
        row_models_[pane]->set_refresh_deferred(
            !pointer_identity_[pane].empty());
        row_models_[pane]->refresh(tab->files.visible_count(),
                                   tab->files.layout_revision());
        const auto image_layout = std::tuple(tab->id, tab->files.layout_revision(), tab->files.visible_count());
        if (image_layouts_[pane] != image_layout) {
            image_layouts_[pane] = image_layout;
            schedule_visible_images();
        }

        std::vector<TabInfo> tabs;
        tabs.reserve(panes_[pane].tabs().size());
        double tab_offset_accum = 0.0;
        for (std::size_t index = 0; index < panes_[pane].tabs().size(); ++index) {
#if defined(_WIN32)
            auto &named_tab = panes_[pane].tabs()[index];
            if (path::is_shell_namespace(named_tab.directory))
                named_tab.title = platform::shell_namespace_name(named_tab.directory);
#endif
            const auto &source = panes_[pane].tabs()[index];
            const auto title_width_em = estimate_text_width_em(source.title);
            TabInfo info{};
            info.id = std::to_string(source.id);
            info.title = source.title;
            info.active = index == panes_[pane].active_index();
            info.pinned = source.pinned;
            info.has_color = source.color.size() == 7 && source.color.front() == '#'
                && std::all_of(source.color.begin() + 1, source.color.end(),
                    [](unsigned char ch) { return std::isxdigit(ch) != 0; });
            info.color = info.has_color ? parse_color(source.color)
                                        : theme_color(current_theme_, "accent");
            info.content_width = static_cast<float>(std::clamp(
                56.0 + title_width_em * std::max(13.0f, settings_.font_size),
                96.0, 280.0));
            info.offset_px = static_cast<float>(tab_offset_accum);
            tab_offset_accum += info.content_width;
            tabs.push_back(std::move(info));
        }
        const auto tabs_content_width = tab_offset_accum;
        tab_models_[pane]->set_vector(std::move(tabs));
        if (crumb_directories_[pane] != tab->directory) {
            crumb_directories_[pane] = tab->directory;
            crumb_models_[pane]->set_vector(make_crumbs(tab->directory));
        }
        std::string sidebar_key = path::to_utf8(tab->directory) + '\0' + sidebar_states_[pane].mode
            + '\0' + i18n_.language() + std::to_string(bookmark_model_revision_);
        for (const auto &id : sidebar_states_[pane].expanded) sidebar_key += "e" + id + '\0';
        for (const auto &id : sidebar_states_[pane].collapsed) sidebar_key += "c" + id + '\0';
        for (const auto &cut : cut_paths_) sidebar_key += "x" + path::to_utf8(cut) + '\0';
        for (const auto &drive : drive_paths_) sidebar_key += "d" + path::to_utf8(drive) + '\0';
        if (sidebar_view_keys_[pane] != sidebar_key) {
            sidebar_view_keys_[pane] = std::move(sidebar_key);
            rebuild_sidebar(pane, tab->directory);
        }

        PaneData data{};
        std::size_t drive_path_length = 0;
        for (const auto &drive : drive_paths_) {
            const auto drive_text = path::to_utf8(drive);
            if (drive_text.size() >= drive_path_length
                && path::is_same_or_descendant(tab->directory, drive)) {
                data.drive_path = drive_text;
                drive_path_length = drive_text.size();
            }
        }
        data.index = pane;
        data.address = path::to_utf8(tab->directory);
        data.address_tab_id = std::to_string(tab->id);
        data.reset_address_on_blur = settings_.reset_address_on_blur;
        data.address_reset_token = address_reset_tokens_[pane];
#if defined(_WIN32)
        if (path::equivalent_lexical(tab->directory, L"shell:MyComputerFolder"))
            data.address = "shell:MyComputerFolder";
        else if (path::equivalent_lexical(tab->directory, L"shell:ControlPanelFolder"))
            data.address = "shell:ControlPanelFolder";
        else if (path::equivalent_lexical(tab->directory, L"shell:RecycleBinFolder"))
            data.address = "shell:RecycleBinFolder";
        else if (path::equivalent_lexical(tab->directory, L"shell:NetworkPlacesFolder"))
            data.address = "shell:NetworkPlacesFolder";
#endif
        data.filter = tab->filter;
        if (navigation_pending_tabs_[pane] == tab->id) {
            data.status = i18n_.text("status.loading");
        } else if (tab->loading) {
            data.status = tab->search_mode && !tab->grep_mode
                ? i18n_.format(tab->search_total_known ? "search.progress" : "search.progress_discovering",
                    {std::to_string(tab->search_total), std::to_string(tab->search_scanned), std::to_string(tab->search_hits)})
                : i18n_.text(tab->search_mode ? "status.searching" : "status.loading");
        } else if (!tab->error.empty()) {
            const auto detail = i18n_.text(tab->error);
            data.status = tab->grep_mode ? detail : i18n_.format("error.scan", {detail});
        } else if (tab->search_mode && !tab->grep_mode && !tab->files.selected_count()) {
            data.status = i18n_.format(tab->search_cancelled ? "search.progress_cancelled" : "search.progress_complete",
                {std::to_string(tab->search_total), std::to_string(tab->search_scanned), std::to_string(tab->search_hits)});
        } else if (tab->files.selected_count()) {
            const auto selected_bytes = tab->files.selected_bytes();
            data.status = i18n_.format("status.selected",
                {std::to_string(tab->files.selected_count()), format_file_size(selected_bytes)});
        } else if (!tab->filter.empty()) {
            data.status = i18n_.format("status.filtered",
                {std::to_string(tab->files.visible_count()),
                 std::to_string(tab->files.all_entries().size())});
        } else {
            data.status = i18n_.format("status.items",
                {std::to_string(tab->files.visible_count())});
        }
        data.rows = row_models_[pane];
        data.columns = column_model_;
        data.sort_index = static_cast<int>(tab->files.sort_column());
        data.sort_ascending = tab->files.ascending();
        data.tabs = tab_models_[pane];
        data.crumbs = crumb_models_[pane];
        data.bookmarks = bookmark_model_;
        data.bookmark_root_count = static_cast<int>(std::count_if(
            settings_.bookmarks.begin(), settings_.bookmarks.end(),
            [](const BookmarkSettings &bookmark) { return bookmark.parent_id.empty(); }));
        data.loading = tab->loading || navigation_pending_tabs_[pane] == tab->id;
        data.focus_row = tab->files.focus_row();
        data.reveal_token = file_reveal_tokens_[pane];
        data.scroll_x = tab->scroll_x;
        data.scroll_y = tab->scroll_y;
        data.view_token = file_view_tokens_[pane];
        data.rename_row = -1;
        if (inline_rename_pane_ == pane && inline_rename_tab_ == tab->id
            && !inline_rename_submitted_) {
            // Once submitted, a selection refresh must not recreate the
            // delegate and focus its TextInput over the clicked destination.
            inline_rename_row_ = visible_row_for_path(*tab, inline_rename_path_);
            if (inline_rename_row_ >= 0) {
                data.rename_row = inline_rename_row_;
                data.rename_name = inline_rename_name_;
                data.rename_select_length = inline_rename_select_length_;
                data.rename_token = inline_rename_token_;
            } else inline_rename_pane_ = -1;
        }
        data.total_count = static_cast<int>(tab->files.all_entries().size());
#if defined(_WIN32)
        data.volume_overview = path::equivalent_lexical(
            tab->directory, L"shell:MyComputerFolder");
#elif defined(__APPLE__)
        data.volume_overview = path::equivalent_lexical(
            tab->directory, std::filesystem::path("/Volumes"));
#else
        data.volume_overview = false;
#endif
        data.can_back = tab->search_mode || tab->can_back();
        data.can_forward = tab->can_forward();
        data.tabs_content_width = static_cast<float>(tabs_content_width);
        SidebarData sidebar{};
        sidebar.visible = sidebar_states_[pane].visible;
        sidebar.mode = sidebar_states_[pane].mode;
        sidebar.tree_label = i18n_.text("sidebar.tree");
        sidebar.tree_tip = sidebar.tree_label;
        sidebar.bookmarks_label = i18n_.text("sidebar.bookmarks");
        sidebar.bookmarks_tip = sidebar.bookmarks_label;
        sidebar.search_label = i18n_.text("sidebar.search");
        sidebar.search_tip = sidebar.search_label;
        const auto append_shortcut = [this](slint::SharedString &tip,
                                             std::string_view command) {
            if (const auto binding = key_bindings_.binding_for(command)) {
                tip = slint::SharedString(std::string(tip) + " ("
                    + format_key_stroke(*binding) + ")");
            }
        };
        append_shortcut(sidebar.tree_tip, "sidebar.files");
        append_shortcut(sidebar.bookmarks_tip, "sidebar.bookmarks");
        append_shortcut(sidebar.search_tip, "file.search");
        sidebar.search_root = path::to_utf8(tab->directory);
        sidebar.search_running = tab->search_mode && tab->loading;
        sidebar.search_focus_token = sidebar_states_[pane].search_focus_token;
        sidebar.width_px = static_cast<float>(sidebar_states_[pane].width);
        sidebar.empty_label = i18n_.text("sidebar.empty");
        sidebar.entries = sidebar_models_[pane];
        sidebar.focus_index = sidebar_states_[pane].selected_index;
        sidebar.focus_token = sidebar_states_[pane].focus_token;
        data.sidebar = std::move(sidebar);
        pane_view_model_->set_row_data(static_cast<std::size_t>(pane), data);
        queue_directory_size_request(pane);
    }

    template <typename Row>
    static std::vector<Row> copy_model_rows(
        const std::shared_ptr<slint::VectorModel<Row>> &model)
    {
        std::vector<Row> rows;
        if (!model) return rows;
        rows.reserve(model->row_count());
        for (std::size_t index = 0; index < model->row_count(); ++index) {
            if (auto row = model->row_data(index)) rows.push_back(std::move(*row));
        }
        return rows;
    }

    void mark_native_menu_models_changed()
    {
        ++native_menu_source_revision_;
    }

    void sync_native_menu_state(bool force = false)
    {
        // Slint 1.18 rebuilds the complete Muda menu whenever a property used
        // by MenuBar becomes dirty. Removing menu items inside Win32's nested
        // menu loop destroys the popup but leaves GUI_INMENUMODE and mouse
        // capture behind. Keep native-menu bindings on independent snapshots
        // and publish them only after WM_EXITMENULOOP.
        const bool models_changed = native_menu_applied_revision_
            != native_menu_source_revision_;
        const bool scalars_changed = native_menu_pane_count_ != settings_.pane_count
            || native_menu_drive_bar_visible_ != settings_.drive_bar_visible
            || native_menu_bookmark_bar_visible_ != settings_.bookmark_bar_visible
            || native_menu_translation_revision_ != translation_revision_;
        if (!force && !models_changed && !scalars_changed) return;
        if (native_menu_loop_active_) {
            native_menu_sync_pending_ = true;
            return;
        }

        if (force || models_changed) {
            native_menu_macro_flat_model_->set_vector(
                copy_model_rows(macro_menu_flat_model_));
            native_menu_macro_group_model_->set_vector(
                copy_model_rows(macro_menu_group_model_));
            native_menu_removable_drive_model_->set_vector(
                copy_model_rows(removable_drive_model_));
            native_menu_applied_revision_ = native_menu_source_revision_;
        }
        native_menu_pane_count_ = settings_.pane_count;
        native_menu_drive_bar_visible_ = settings_.drive_bar_visible;
        native_menu_bookmark_bar_visible_ = settings_.bookmark_bar_visible;
        native_menu_translation_revision_ = translation_revision_;
        native_menu_sync_pending_ = false;
        for (auto &view : views_) {
            if (view.push_native_menu) view.push_native_menu();
        }
    }

    void native_menu_mode_changed(bool active)
    {
        const auto generation = ++native_menu_mode_generation_;
        if (active) {
            native_menu_loop_active_ = true;
            return;
        }
        const auto alive = bookmark_async_alive_;
        // WM_EXITMENULOOP is still on the Win32 stack. Wait for the next Slint
        // event-loop turn before allowing a Muda rebuild; a newer menu entry
        // invalidates this callback through the generation check.
        slint::invoke_from_event_loop([this, alive, generation] {
            if (!alive->load() || generation != native_menu_mode_generation_) return;
            native_menu_loop_active_ = false;
            if (native_menu_sync_pending_) sync_native_menu_state();
        });
    }

    void push_shell_state()
    {
        update_history_state();
#if defined(__APPLE__)
        if (app_) (*app_)->global<AppBridge>().set_command_shortcuts(true);
#endif
        for (auto &view : views_) {
            view.push();
        }
        sync_native_menu_state();
        sync_auxiliary_windows();
    }

    void update_history_state()
    {
        if (!app_) return;
        const auto &bridge=(*app_)->global<AppBridge>();
        bridge.set_can_undo(false);
        bridge.set_can_redo(false);
        bridge.set_undo_title(slint::SharedString(i18n_.text("action.undo")));
        bridge.set_redo_title(slint::SharedString(i18n_.text("action.redo")));
    }

    void replay_file_history(int pane, bool redo)
    {
        if (!finish_inline_rename(pane)) return;
        auto *tab = active_tab(pane);
        if (!tab) return;
        std::string error;
        if (!platform::invoke_file_manager_history(tab->directory, redo, error)
            && !error.empty()) show_toast(error);
    }

    void remember_created(const std::filesystem::path &path)
    {
        (void)path;
    }
    void remember_renamed(const std::filesystem::path &from,const std::filesystem::path &to)
    {
        (void)from;
        (void)to;
    }

    template <typename Window>
    bool sync_auxiliary_window(
        std::optional<slint::ComponentHandle<Window>> &component,
        bool visible, float width, float height, bool modal = true)
    {
        if (!component || !app_) return false;
        auto &dialog = (*component)->window();
        if (visible) {
            if (!dialog.is_visible()) {
                slint::LogicalSize requested_size;
                requested_size.width = width;
                requested_size.height = height;
                dialog.set_size(requested_size);
                (*component)->show();
#if defined(_WIN32)
                platform::apply_native_window_theme(dialog.win32_hwnd(),
                                                    current_theme_.appearance == "dark");
                update_native_window_chrome(static_cast<HWND>(dialog.win32_hwnd()),
                                            current_theme_);
#elif defined(__APPLE__)
                // Auxiliary windows do not have a native NSWindow until they
                // are shown. Applying the appearance while wiring the Slint
                // component is therefore too early on macOS.
                platform::apply_native_window_theme(dialog.appkit_view(),
                                                    current_theme_.appearance == "dark");
#endif
                const auto parent_position = (*app_)->window().position();
                const auto parent_size = (*app_)->window().size();
                auto dialog_size = dialog.size();
                slint::PhysicalPosition requested_position;
                requested_position.x = parent_position.x
                    + (static_cast<int>(parent_size.width)
                       - static_cast<int>(dialog_size.width)) / 2;
                requested_position.y = parent_position.y
                    + (static_cast<int>(parent_size.height)
                       - static_cast<int>(dialog_size.height)) / 2;
                dialog.set_position(requested_position);
#if defined(_WIN32)
                const auto parent = static_cast<HWND>((*app_)->window().win32_hwnd());
                const auto child = static_cast<HWND>(dialog.win32_hwnd());
                if (parent && child) {
                    MONITORINFO monitor_info{};
                    monitor_info.cbSize = sizeof(monitor_info);
                    const auto monitor = MonitorFromWindow(parent,
                        MONITOR_DEFAULTTONEAREST);
                    if (monitor && GetMonitorInfoW(monitor, &monitor_info)) {
                        const int work_width = monitor_info.rcWork.right
                            - monitor_info.rcWork.left;
                        const int work_height = monitor_info.rcWork.bottom
                            - monitor_info.rcWork.top;
                        slint::PhysicalSize constrained = dialog_size;
                        constrained.width = static_cast<std::uint32_t>(std::min(
                            static_cast<int>(dialog_size.width),
                            std::max(320, work_width - 32)));
                        constrained.height = static_cast<std::uint32_t>(std::min(
                            static_cast<int>(dialog_size.height),
                            std::max(240, work_height - 32)));
                        if (constrained.width != dialog_size.width
                            || constrained.height != dialog_size.height) {
                            dialog.set_size(constrained);
                            dialog_size = constrained;
                        }
                        requested_position.x = std::clamp(
                            parent_position.x
                                + (static_cast<int>(parent_size.width)
                                   - static_cast<int>(dialog_size.width)) / 2,
                            static_cast<int>(monitor_info.rcWork.left) + 8,
                            static_cast<int>(monitor_info.rcWork.right)
                                - static_cast<int>(dialog_size.width) - 8);
                        requested_position.y = std::clamp(
                            parent_position.y
                                + (static_cast<int>(parent_size.height)
                                   - static_cast<int>(dialog_size.height)) / 2,
                            static_cast<int>(monitor_info.rcWork.top) + 8,
                            static_cast<int>(monitor_info.rcWork.bottom)
                                - static_cast<int>(dialog_size.height) - 8);
                        dialog.set_position(requested_position);
                    }
                    SetWindowLongPtrW(child, GWLP_HWNDPARENT,
                                      reinterpret_cast<LONG_PTR>(parent));
                    if (modal) EnableWindow(parent, FALSE);
                    // Keep a newly opened modal above its owner, including
                    // when the owner has been made topmost by the desktop.
                    const auto above = (GetWindowLongPtrW(parent, GWL_EXSTYLE) & WS_EX_TOPMOST)
                        ? HWND_TOPMOST : HWND_TOP;
                    SetWindowPos(child, above, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE);
                    SetForegroundWindow(child);
                }
#endif
            }
            return modal;
        } else if (dialog.is_visible()) {
            (*component)->hide();
        }
        return false;
    }

    void sync_auxiliary_windows()
    {
        if (!app_) return;
        bool any_modal = false;
        any_modal |= sync_auxiliary_window(column_settings_window_,
            column_settings_visible_, 800.0f, 570.0f);
        any_modal |= sync_auxiliary_window(settings_window_,
            settings_visible_, 760.0f, 540.0f);
        any_modal |= sync_auxiliary_window(folder_options_window_,
            folder_options_draft_.has_value(), 560.0f, 330.0f);
        any_modal |= sync_auxiliary_window(macro_window_,
            macro_visible_, 780.0f, 560.0f);
        any_modal |= sync_auxiliary_window(bookmark_organizer_window_,
            bookmark_organizer_visible_, 660.0f, 620.0f);
        any_modal |= sync_auxiliary_window(bookmark_properties_window_,
            bookmark_properties_visible_, 640.0f, 510.0f);
        any_modal |= sync_auxiliary_window(icon_picker_window_, icon_picker_visible_, 820.0f, 620.0f);
#if defined(_WIN32)
        if (icon_picker_visible_ != icon_picker_owner_disabled_) {
            for (const auto owner : {bookmark_properties_window_ ? (*bookmark_properties_window_)->window().win32_hwnd() : nullptr,
                                    macro_window_ ? (*macro_window_)->window().win32_hwnd() : nullptr}) {
                if (owner) EnableWindow(static_cast<HWND>(owner), !icon_picker_visible_);
            }
            icon_picker_owner_disabled_ = icon_picker_visible_;
        }
#endif
        const bool generic_long = dialog_kind_ == "bulk-rename-confirm"
            || dialog_kind_ == "script-choose";
        const bool generic_update = dialog_kind_ == "update-available"
            || dialog_kind_ == "update-error" || dialog_kind_ == "update-complete";
        const float generic_width = dialog_kind_ == "file-error" ? 680.0f : generic_long ? 700.0f
            : generic_update ? 580.0f
            : dialog_secondary_visible_ || dialog_option_visible_ || dialog_kind_ == "about" ? 620.0f : 500.0f;
        const float generic_height = dialog_kind_ == "file-error" ? 450.0f : generic_long ? 540.0f
            : dialog_secondary_visible_ || dialog_option_visible_ ? 340.0f
            : generic_update ? 260.0f
            : dialog_kind_ == "about" ? 560.0f
            : dialog_input_visible_ ? 232.0f : 184.0f;
        const bool dialog_opening = dialog_visible_ && dialog_window_
            && !(*dialog_window_)->window().is_visible();
        any_modal |= sync_auxiliary_window(dialog_window_, dialog_visible_,
            generic_width, generic_height);
        if (dialog_opening) (*dialog_window_)->invoke_focus_content();
        const float transfer_height = transfer_rows_.empty() ? 0.0f
            : std::max(180.0f, static_cast<float>(transfer_rows_.size()) * 156.0f + 32.0f);
        sync_auxiliary_window(operation_window_, operation_visible_ || !transfer_rows_.empty(),
            520.0f, std::min(600.0f, (operation_visible_ ? 200.0f : 0.0f)
                + transfer_height), false);
#if defined(_WIN32)
        const auto parent = static_cast<HWND>((*app_)->window().win32_hwnd());
        if (parent) {
            EnableWindow(parent, any_modal ? FALSE : TRUE);
            if (had_modal_window_ && !any_modal) SetForegroundWindow(parent);
        }
#endif
        had_modal_window_ = any_modal;
    }

    void apply_theme_to_views()
    {
        for (auto &view : views_) {
            view.apply_theme(current_theme_);
        }
    }

    void stop_directory_watch(int pane, bool keep_sizes = false)
    {
        auto &state = watch_states_[pane];
        auto &watcher = watchers_[pane];
        bool park = false;
        if (state.dispatch) {
            std::lock_guard lock(state.dispatch->mutex);
            auto &dispatch = *state.dispatch;
            dispatch.foreground = false;
            ++dispatch.activation;
            dispatch.parts.clear();
            dispatch.ui_posted = false;
            dispatch.rescan = false;
            dispatch.changes = 0;
            std::erase_if(dispatch.sizes, [](const auto &item) { return !item.second.bytes; });
            park = keep_sizes && state.recursive && dispatch.identity && !dispatch.sizes.empty();
        }
        if (park && watcher && watcher->watching()) {
            auto &history = parked_watches_[pane];
            history.push_front({state.directory, state.dispatch, std::move(watcher)});
            if (history.size() > 3) history.pop_back();
        }
        watcher.reset();
        state = {};
        watch_refresh_timers_[pane].stop();
    }

    void watch_active_directory(int pane, const TabState &tab)
    {
        if (!valid_pane(pane) || tab.directory.empty()) return;
        if (path::is_unc_server_root(tab.directory) || path::is_shell_namespace(tab.directory)) {
            stop_directory_watch(pane, directory_size_column_visible());
            return;
        }
        auto &state = watch_states_[pane];
        if (state.tab_id == tab.id
            && path::equivalent_lexical(state.directory, tab.directory)
            && state.recursive == directory_size_column_visible()
            && watchers_[pane] && watchers_[pane]->watching()) {
            return;
        }
        const bool recursive = directory_size_column_visible() && !tab.search_mode;
        stop_directory_watch(pane, recursive);
        auto &history = parked_watches_[pane];
        if (recursive) {
            std::erase_if(history, [](const auto &old) { return !old.watcher->watching(); });
            const auto found = std::find_if(history.begin(), history.end(), [&](const auto &old) {
                return old.directory == tab.directory;
            });
            if (found != history.end()) {
                watchers_[pane] = std::move(found->watcher);
                state.dispatch = std::move(found->dispatch);
                history.erase(found);
                state.directory = tab.directory;
                state.tab_id = tab.id;
                state.recursive = true;
                state.generation = watchers_[pane]->generation();
                std::lock_guard lock(state.dispatch->mutex);
                state.dispatch->foreground = true;
                return;
            }
        }
        watchers_[pane] = std::make_unique<FsWatcher>();
        FsWatchOptions options;
        options.recursive = recursive;
        options.maximum_batch_changes = 2048;
        watch_refresh_timers_[pane].stop();
        const auto alive = bookmark_async_alive_;
        const auto icon_cache = file_type_icon_cache_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        // Notifications name children without the parent's trailing separator.
        // Use the same root for subscription, direct-child tests and subtree keys.
        const auto root = path::directory_key(tab.directory);
        const auto watch_dispatch = std::make_shared<WatchDispatch>();
        if (recursive) options.on_ready = [this, alive, dispatch_mutex, pane, watch_dispatch](auto identity) {
            {
                std::lock_guard lock(watch_dispatch->mutex);
                watch_dispatch->identity = identity;
                if (!identity || !watch_dispatch->started_before_ready || !watch_dispatch->foreground) return;
            }
            std::lock_guard lock(*dispatch_mutex);
            if (!alive->load()) return;
            slint::invoke_from_event_loop([this, alive, pane, watch_dispatch] {
                if (!alive->load() || watch_states_[pane].dispatch != watch_dispatch) return;
                if (auto *tab = active_tab(pane)) {
                    cancel_directory_sizes(pane);
                    tab->files.clear_directory_sizes();
                    update_pane_view(pane);
                }
            });
        };
        const auto generation = watchers_[pane]->watch(root, options,
            [this, pane, alive, icon_cache, dispatch_mutex, root, watch_dispatch](
                FsWatchGeneration generation, std::vector<FsChange> changes) {
                if (changes.empty() || !alive->load()) return;
                std::uint64_t activation;
                {
                    std::lock_guard lock(watch_dispatch->mutex);
                    auto &cache = watch_dispatch->sizes;
                    const auto invalidate = [&](const std::filesystem::path &changed) {
                        if (cache.empty() || changed.empty()) return;
                        const auto relative = changed.lexically_relative(root);
                        if (relative.empty() || relative == "." || *relative.begin() == "..") {
                            cache.clear();
                            ++watch_dispatch->epoch;
                            return;
                        }
                        const auto name = *relative.begin();
                        if (cache.erase(path::comparison_name(name))) ++watch_dispatch->epoch;
#if defined(_WIN32)
                        else if (name.native().find(L'~') != std::wstring::npos) {
                            // A short-name notification may identify a long-name row.
                            cache.clear();
                            ++watch_dispatch->epoch;
                        }
#endif
                    };
                    for (const auto &change : changes) {
                        if (change.kind == FsChangeKind::RescanRequired) {
                            cache.clear();
                            ++watch_dispatch->epoch;
                            break;
                        }
                        invalidate(change.path);
                        invalidate(change.previous_path);
                    }
                    if (!watch_dispatch->foreground) return;
                    activation = watch_dispatch->activation;
                }
                const auto observed_at = Clock::now();
                std::vector<FileEntry> updates;
                std::vector<std::filesystem::path> removed;
                std::unordered_set<std::filesystem::path> dirty;
                bool rescan = false;
                const auto nested = [&](const std::filesystem::path &changed) {
                    if (changed.empty() || path::equivalent_lexical(changed.parent_path(), root)) return false;
                    const auto relative = changed.lexically_relative(root);
                    if (relative.empty() || *relative.begin() == ".." || relative == ".") return false;
                    dirty.insert((root / *relative.begin()).lexically_normal());
                    return true;
                };
                for (const auto &change : changes) {
                    if (change.kind == FsChangeKind::RescanRequired
                        || path::equivalent_lexical(change.path, root)) { rescan = true; continue; }
                    if (!change.previous_path.empty() && !nested(change.previous_path))
                        removed.push_back(change.previous_path);
                    if (nested(change.path)) continue;
                    if (change.kind == FsChangeKind::Removed) { removed.push_back(change.path); continue; }
                    std::error_code error;
                    if (auto entry = read_file_entry(change.path, error)) updates.push_back(std::move(*entry));
                    else if (error == std::errc::no_such_file_or_directory) removed.push_back(change.path);
                    else rescan = true;
                }
                auto icons = load_file_type_icons(updates, icon_cache);
                const auto change_count = updates.size() + removed.size() + dirty.size();
                bool post_to_ui = false;
                {
                    std::lock_guard pending_lock(watch_dispatch->mutex);
                    if (!watch_dispatch->foreground || watch_dispatch->activation != activation) return;
                    if (rescan || watch_dispatch->rescan
                        || watch_dispatch->parts.size() >= 32
                        || watch_dispatch->changes + change_count > 512) {
                        watch_dispatch->rescan = true;
                        watch_dispatch->changes = 0;
                        watch_dispatch->parts.clear();
                    } else {
                        watch_dispatch->changes += change_count;
                        watch_dispatch->parts.push_back({observed_at, std::move(icons),
                            std::move(updates), std::move(removed), std::move(dirty), false});
                    }
                    if (!watch_dispatch->ui_posted) {
                        watch_dispatch->ui_posted = true;
                        post_to_ui = true;
                    }
                }
                if (!post_to_ui) return;
                std::lock_guard lock(*dispatch_mutex);
                if (!alive->load()) {
                    std::lock_guard pending_lock(watch_dispatch->mutex);
                    watch_dispatch->ui_posted = false;
                    return;
                }
                slint::invoke_from_event_loop([this, pane, generation, alive, watch_dispatch, activation] {
                    if (!alive->load()) return;
                    {
                        std::lock_guard lock(watch_dispatch->mutex);
                        if (activation != watch_dispatch->activation || !watch_dispatch->foreground) return;
                    }
                    if (!alive->load() || !valid_pane(pane)
                        || watch_states_[pane].generation != generation
                        || watch_states_[pane].dispatch != watch_dispatch) {
                        std::lock_guard pending_lock(watch_dispatch->mutex);
                        watch_dispatch->ui_posted = false;
                        watch_dispatch->parts.clear();
                        return;
                    }
                    // Keep the posted flag set until this timer drains the
                    // accumulator, so a hot subtree cannot refill Slint's queue.
                    if (!watch_refresh_timers_[pane].running()) schedule_watch_update(pane, generation);
                });
            });
        state = {};
        state.generation = generation;
        state.tab_id = tab.id;
        state.directory = tab.directory;
        state.recursive = recursive;
        state.dispatch = watch_dispatch;
    }

    void drain_watch_dispatch(int pane, FsWatchGeneration generation)
    {
        auto &pending = watch_states_[pane];
        const auto dispatch = pending.dispatch;
        if (!dispatch || pending.generation != generation) return;
        std::vector<WatchDispatchPart> parts;
        bool rescan = false;
        {
            std::lock_guard lock(dispatch->mutex);
            parts = std::move(dispatch->parts);
            dispatch->parts.clear();
            dispatch->changes = 0;
            rescan = std::exchange(dispatch->rescan, false);
            dispatch->ui_posted = false;
        }
        pending.rescan = pending.rescan || rescan;
        for (auto &part : parts) {
            install_file_type_icons(part.icons);
            for (const auto &item : part.removed) {
                invalidate_item_icon(item);
                if (path::comparison_name(item.filename()) == "desktop.ini") invalidate_item_icon(item.parent_path());
                std::erase_if(pending.updates, [&](const auto &entry) {
                    return path::equivalent_lexical(item, entry.path);
                });
                pending.removed.push_back(item);
            }
            for (auto &entry : part.updates) {
                invalidate_item_icon(entry.path);
                if (path::comparison_name(entry.path.filename()) == "desktop.ini") invalidate_item_icon(entry.path.parent_path());
                // A metadata batch queued before an inline rename must not put
                // the old name back into the live list.
                if (const auto renamed = renamed_sources_.find(thumbnail_identity(entry.path));
                    renamed != renamed_sources_.end()
                    && part.observed_at <= renamed->second) continue;
                auto found = std::find_if(pending.updates.begin(), pending.updates.end(),
                    [&](const auto &old) { return path::equivalent_lexical(old.path, entry.path); });
                if (found != pending.updates.end()) *found = std::move(entry);
                else pending.updates.push_back(std::move(entry));
            }
            pending.size_dirty.insert(part.size_dirty.begin(), part.size_dirty.end());
            pending.rescan = pending.rescan || part.rescan
                || pending.updates.size() + pending.removed.size()
                    + pending.size_dirty.size() > 512;
            if (pending.rescan) {
                pending.updates.clear();
                pending.removed.clear();
                break;
            }
        }
    }

    void schedule_watch_update(int pane, FsWatchGeneration generation)
    {
        bool dispatch_pending = false;
        if (const auto dispatch = watch_states_[pane].dispatch) {
            std::lock_guard lock(dispatch->mutex);
            dispatch_pending = dispatch->ui_posted;
        }
        watch_refresh_timers_[pane].start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(!dispatch_pending && watch_states_[pane].updates.empty()
                && watch_states_[pane].removed.empty() && !watch_states_[pane].rescan ? 600 : 180),
            [this, pane, generation] {
                auto *tab = active_tab(pane);
                auto &state = watch_states_[pane];
                if (!tab || tab->search_mode || state.generation != generation
                    || state.tab_id != tab->id) return;
                if (tab->loading || inline_rename_pane_ == pane) { schedule_watch_update(pane, generation); return; }
                drain_watch_dispatch(pane, generation);
                if (state.rescan) {
                    state.rescan = false;
                    state.updates.clear(); state.removed.clear(); state.size_dirty.clear();
                    scan_active_tab(pane, true);
                } else {
                    if (!state.size_dirty.empty()) {
                        cancel_directory_sizes(pane);
                        const auto &entries = tab->files.all_entries();
                        for (std::size_t index = 0; index < entries.size(); ++index) {
                            if (!entries[index].directory || !state.size_dirty.contains(entries[index].path.lexically_normal())) continue;
                            tab->files.clear_directory_size(index);
                            const auto row = tab->files.visible_row_for_entry(index);
                            if (row >= 0) row_models_[pane]->invalidate_row(static_cast<std::size_t>(row));
                        }
                        state.size_dirty.clear();
                    }
                    if (!state.updates.empty() || !state.removed.empty()) {
                        cancel_directory_sizes(pane);
                        tab->files.apply_changes(std::move(state.updates), state.removed,
                            tab->keep_created_order || settings_.new_item_position == "bottom");
                        state.updates.clear(); state.removed.clear();
                        sidebar_view_keys_[pane].clear();
                        ++file_view_tokens_[pane];
                        update_pane_view(pane);
                    } else queue_directory_size_request(pane);
                }
            });
    }

    void restore_watched_sizes(int pane, TabState &tab,
                               const std::optional<path::DirectoryIdentity> &listed)
    {
        auto &state = watch_states_[pane];
        if (!state.recursive || !state.dispatch || state.tab_id != tab.id) return;
        auto dispatch = state.dispatch;
        std::unique_lock lock(dispatch->mutex);
        if (!dispatch->identity) return;
        if (!listed || listed != dispatch->identity || !watchers_[pane]->watching()) {
            dispatch->sizes.clear();
            ++dispatch->epoch;
            lock.unlock();
            stop_directory_watch(pane);
            watch_active_directory(pane, tab);
            return;
        }
        if (dispatch->sizes.empty()) return;
        const auto &entries = tab.files.all_entries();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].directory || entries[i].symlink || entries[i].shell_item) continue;
            const auto name = entries[i].path.filename();
            const auto found = dispatch->sizes.find(path::comparison_name(name));
            if (found != dispatch->sizes.end() && found->second.name == name && found->second.bytes)
                tab.files.set_directory_size(i, *found->second.bytes, true);
        }
    }

    void scan_active_tab(int pane, bool watch_refresh = false,
                         bool allow_network_auth = true)
    {
        cancel_pending_inline_rename();
        if (!valid_pane(pane)) return;
        cancel_directory_sizes(pane);
        ++navigation_generations_[pane];
        navigation_pending_tabs_[pane] = 0;
        if (navigation_workers_[pane]) navigation_workers_[pane]->cancel();
        if (!watch_refresh) {
            end_file_pointer(pane);
            inline_rename_pane_ = -1;
            last_pointer_click_identity_[pane].clear();
        }
        sidebar_view_keys_[pane].clear();
        auto *tab = active_tab(pane);
        if (tab) {
            invalidate_item_icon(tab->directory, true);
            watch_active_directory(pane, *tab);
        }
        if (!tab || tab->search_mode) {
            if (tab && tab->grep_mode) {
                start_grep(pane, tab->grep_pattern, tab->grep_name_filter,
                           tab->grep_regular_expression, false);
            } else if (tab && tab->search_mode) {
                SearchRequest request;
                request.root = tab->directory;
                request.name_filter = tab->search_query;
                request.content = tab->search_content;
                request.name_regular_expression = tab->search_name_regex;
                request.content_regular_expression = tab->search_content_regex;
                request.recursive = tab->search_recursive;
                request.include_hidden = tab->search_hidden;
                request.include_files = tab->search_files;
                request.include_directories = tab->search_directories;
                start_search(pane, std::move(request), false);
            }
            return;
        }
        tab->loading = true;
        tab->error.clear();
        if (watch_refresh && directory_size_column_visible()) tab->files.clear_directory_sizes();
        if (!watch_refresh) {
            tab->files.clear_entries();
            tab->scroll_x = tab->scroll_y = 0;
            tab->keep_created_order = false;
            type_prefix_[pane].clear();
            ++file_view_tokens_[pane];
        }
        // A model reset keeps Slint's virtual-list layout anchor. Start a
        // new scan with a fresh model so a shorter directory cannot retain
        // an off-screen anchor from the previous listing.
        if (!watch_refresh) row_models_[pane] = make_file_row_model(pane);
        update_pane_view(pane);
        const auto tab_id = tab->id;
        auto snapshot = std::make_shared<std::vector<FileEntry>>();
        ScanOptions options;
        options.include_hidden = true;
        options.batch_size = 512;
        const auto icon_cache = file_type_icon_cache_;
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        const auto generation = scanners_[pane].scan_with_status(tab->directory, options,
            [this, pane, tab_id, watch_refresh, snapshot, icon_cache, alive, dispatch_mutex](std::uint64_t generation, std::vector<FileEntry> entries) mutable {
                if (!alive->load()) return;
                auto icons = load_file_type_icons(entries, icon_cache);
                std::lock_guard lock(*dispatch_mutex);
                if (!alive->load()) return;
                if (watch_refresh) {
                    snapshot->insert(snapshot->end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
                    slint::invoke_from_event_loop([this, alive, icons = std::move(icons)] {
                        if (alive->load()) install_file_type_icons(icons);
                    });
                    return;
                }
                slint::invoke_from_event_loop([this, pane, tab_id, generation, alive, icons = std::move(icons),
                                               entries = std::move(entries)]() mutable {
                    if (!alive->load()) return;
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id
                        || scan_states_[pane].generation != generation) {
                        return;
                    }
                    if (current->files.all_entries().empty()) trace_.mark("first directory batch");
                    install_file_type_icons(icons);
                    current->files.append_entries(std::move(entries));
                    update_pane_view(pane);
                });
            },
            [this, pane, tab_id, watch_refresh, allow_network_auth, snapshot, alive, dispatch_mutex,
             directory = tab->directory, validate_sizes = watch_states_[pane].recursive]
            (std::uint64_t generation, std::string error, std::error_code code) {
                const auto identity = validate_sizes && error.empty()
                    ? path::directory_identity(directory) : std::nullopt;
                const bool network = error.empty() && path::is_network_volume(directory);
                std::lock_guard lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, pane, tab_id, generation, watch_refresh,
                                               allow_network_auth, snapshot, alive, code, network, identity,
                                               error = std::move(error)] {
                    if (!alive->load()) return;
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id
                        || scan_states_[pane].generation != generation) {
                        return;
                    }
                    if (watch_refresh) {
                        if (error.empty()) current->files.replace_snapshot(std::move(*snapshot), current->keep_created_order || settings_.new_item_position == "bottom");
                        ++file_view_tokens_[pane];
                    }
                    if (error.empty()) restore_watched_sizes(pane, *current, identity);
                    if (!watch_refresh || current->files.sort_column() == SortColumn::SizeAll)
                        current->files.finalize_entries();
                    if (current->pending_directory_view) {
                        const auto &view = *current->pending_directory_view;
                        current->files.restore_selection_state(view.selection);
                        current->scroll_x = view.scroll_x;
                        current->scroll_y = view.scroll_y;
                        current->pending_directory_view.reset();
                        // Restore after the complete listing has been laid
                        // out, including directories delivered in batches.
                        ++file_view_tokens_[pane];
                    }
                    if (!current->pending_parent_item.empty()) {
                        for (std::size_t row = 0; row < current->files.visible_count(); ++row) {
                            if (!path::equivalent_lexical(current->files.visible_entry(row)->path,
                                                          current->pending_parent_item)) continue;
                            current->files.select_only(row);
                            ++file_reveal_tokens_[pane];
                            break;
                        }
                        current->pending_parent_item.clear();
                    }
                    current->loading = false;
                    current->network_volume = network;
                    current->error = error;
                    const auto retry_network_path = !watch_refresh && allow_network_auth
                        && platform::is_network_authentication_error(code)
                        && platform::can_authenticate_network_path(current->directory)
                            ? current->directory : std::filesystem::path{};
                    sidebar_view_keys_[pane].clear();
                    apply_shell_selection(pane);
                    update_pane_view(pane);
                    if (!current->pending_created_item.empty()) present_created_item(pane);
                    trace_.mark("directory scan ready");
                    if (!retry_network_path.empty()) {
                        authenticate_network_path_async(pane, retry_network_path,
                            [this, pane](bool connected) {
                                if (connected) scan_active_tab(pane, false, false);
                            });
                    }
                });
            });
        scan_states_[pane] = {generation, tab_id};
    }

    void begin_search_view(int pane, TabState &tab)
    {
        end_file_pointer(pane);
        ++navigation_generations_[pane];
        navigation_pending_tabs_[pane] = 0;
        if (navigation_workers_[pane]) navigation_workers_[pane]->cancel();
        tab.remember_directory_view();
        if (!tab.search_mode) {
            tab.search_origin = tab.directory;
            tab.search_origin_filter = tab.filter;
        }
        scanners_[pane].cancel(); scan_states_[pane] = {};
        searches_[pane].cancel(); search_states_[pane] = {};
        greps_[pane].cancel(); grep_states_[pane] = {};
        cancel_directory_sizes(pane);
        stop_directory_watch(pane, directory_size_column_visible());
        tab.filter.clear();
        tab.files.set_filter("");
        row_models_[pane] = make_file_row_model(pane);
    }

    void return_to_folder(int pane)
    {
        auto *tab = active_tab(pane);
        if (!tab || !tab->search_mode) return;
        searches_[pane].cancel(); search_states_[pane] = {};
        greps_[pane].cancel(); grep_states_[pane] = {};
        const auto directory = tab->search_origin.empty() ? tab->directory : tab->search_origin;
        tab->filter = tab->search_origin_filter;
        tab->files.set_filter(tab->filter);
        tab->search_origin.clear(); tab->search_origin_filter.clear();
        tab->navigate(directory, false);
        tab->search_mode = false; tab->grep_mode = false;
        scan_active_tab(pane);
        push_shell_state();
    }

    void start_search(int pane, SearchRequest request, bool create_tab)
    {
        if (!valid_pane(pane)
            || (request.name_filter.empty() && request.content.empty())
            || (!request.include_files && !request.include_directories)) {
            return;
        }
        if (request.root.empty()) {
            if (const auto *current = active_tab(pane)) request.root = current->directory;
        }
        if (const auto error = SearchEngine::validate(request); !error.empty()) {
            show_toast(i18n_.format("search.invalid_regex", {error}));
            return;
        }
        const auto query = request.name_filter.empty()
            ? std::string(request.name_regular_expression ? ".*" : "*") : request.name_filter;
        request.name_filter = query;
        auto *tab = active_tab(pane);
        if (!tab) return;
        (void)create_tab;
        begin_search_view(pane, *tab);
        tab->directory = path::normalize(request.root);
        tab->search_mode = true;
        tab->grep_mode = false;
        tab->search_query = query;
        tab->search_content = request.content;
        tab->search_name_regex = request.name_regular_expression;
        tab->search_content_regex = request.content_regular_expression;
        tab->search_total = tab->search_scanned = tab->search_hits = 0;
        tab->search_total_known = false;
        tab->search_cancelled = false;
        tab->search_recursive = request.recursive;
        tab->search_hidden = request.include_hidden;
        tab->search_files = request.include_files;
        tab->search_directories = request.include_directories;
        tab->title = i18n_.text("action.search") + ": "
            + (request.content.empty() ? query : request.content);
        tab->loading = true;
        tab->error.clear();
        tab->files.clear_entries();
        const auto tab_id = tab->id;
        update_pane_view(pane);
        const auto generation = searches_[pane].start(std::move(request),
            [this, pane, tab_id](std::uint64_t generation, std::vector<FileEntry> entries) mutable {
                slint::invoke_from_event_loop([this, pane, tab_id, generation,
                                               entries = std::move(entries)]() mutable {
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id
                        || search_states_[pane].generation != generation) {
                        return;
                    }
                    current->files.append_entries(std::move(entries));
                    update_pane_view(pane);
                });
            },
            [this, pane, tab_id, directory = tab->directory](std::uint64_t generation, std::string error) {
                const bool network = error.empty() && path::is_network_volume(directory);
                slint::invoke_from_event_loop([this, pane, tab_id, generation, network,
                                               error = std::move(error)] {
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id
                        || search_states_[pane].generation != generation) {
                        return;
                    }
                    current->files.finalize_entries();
                    current->loading = false;
                    current->network_volume = network;
                    current->error = error;
                    update_pane_view(pane);
                });
            },
            [this, pane, tab_id](std::uint64_t generation, SearchProgress progress) {
                slint::invoke_from_event_loop([this, pane, tab_id, generation, progress] {
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id || !current->loading
                        || search_states_[pane].generation != generation) return;
                    current->search_total = progress.total;
                    current->search_scanned = progress.scanned;
                    current->search_hits = progress.hits;
                    current->search_total_known = progress.total_known;
                    update_pane_view(pane);
                });
            });
        search_states_[pane] = {generation, tab_id};
    }

    void start_grep(int pane, std::string pattern, std::string name_filter,
                    bool regular_expression, bool create_tab)
    {
        if (!valid_pane(pane) || pattern.empty()) {
            return;
        }
        auto *tab = active_tab(pane);
        if (!tab) return;
        (void)create_tab;
        begin_search_view(pane, *tab);
        tab->search_mode = true;
        tab->grep_mode = true;
        tab->grep_pattern = pattern;
        tab->grep_name_filter = name_filter.empty() ? "*" : std::move(name_filter);
        tab->grep_regular_expression = regular_expression;
        tab->title = "grep: " + pattern;
        tab->loading = true;
        tab->error.clear();
        tab->files.clear_entries();
        const auto tab_id = tab->id;
        GrepRequest request;
        request.root = tab->directory;
        request.pattern = pattern;
        request.name_filter = tab->grep_name_filter;
        request.mode = regular_expression
            ? GrepPatternMode::RegularExpression : GrepPatternMode::Literal;
        request.recursive = true;
        request.batch_size = 128;
        update_pane_view(pane);
        const auto generation = greps_[pane].start(std::move(request),
            [this, pane, tab_id](std::uint64_t generation,
                                 std::vector<GrepMatch> matches) mutable {
                std::vector<FileEntry> entries;
                entries.reserve(matches.size());
                for (auto &match : matches) {
                    FileEntry entry;
                    entry.path = std::move(match.path);
                    entry.name = path::to_utf8(entry.path.filename());
                    entry.extension = path::to_utf8(entry.path.extension());
                    entry.grep_result = true;
                    entry.line = match.line;
                    entry.byte_column = match.byte_column;
                    entry.excerpt = std::move(match.excerpt);
                    entry.identity = path::to_utf8(path::normalize(entry.path)) + "#"
                        + std::to_string(entry.line) + ":"
                        + std::to_string(entry.byte_column);
                    entries.push_back(std::move(entry));
                }
                slint::invoke_from_event_loop([this, pane, tab_id, generation,
                                               entries = std::move(entries)]() mutable {
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id
                        || grep_states_[pane].generation != generation) {
                        return;
                    }
                    current->files.append_entries(std::move(entries));
                    update_pane_view(pane);
                });
            },
            [this, pane, tab_id](std::uint64_t generation, GrepSummary summary) {
                slint::invoke_from_event_loop([this, pane, tab_id, generation,
                                               summary = std::move(summary)] {
                    auto *current = active_tab(pane);
                    if (!current || current->id != tab_id
                        || grep_states_[pane].generation != generation) {
                        return;
                    }
                    current->files.finalize_entries();
                    current->loading = false;
                    current->error = summary.error;
                    update_pane_view(pane);
                });
            });
        grep_states_[pane] = {generation, tab_id};
    }

    std::optional<std::pair<int, std::size_t>> existing_folder_tab(
        int pane, const std::filesystem::path &directory) const
    {
        if (!settings_.prevent_duplicate_tabs) return std::nullopt;
        return find_folder_tab(std::span<const PaneModel>(panes_.data(), settings_.pane_count),
                               pane, directory);
    }

    bool reuse_folder_tab(int pane, const std::filesystem::path &directory)
    {
        const auto location = existing_folder_tab(pane, directory);
        if (!location) return false;
        const auto [existing_pane, index] = *location;
        if (panes_[existing_pane].active_index() == index) {
            active_pane_ = existing_pane;
            push_shell_state();
        } else {
            activate_tab(existing_pane, static_cast<int>(index));
        }
        return true;
    }

#if defined(__APPLE__)
    void initialize_finder_integration()
    {
        const bool isolated_test = options_.qa_finder_bridge && std::getenv("PBFILER_DATA_DIR")
            && options_.finder_bridge_test_endpoint.starts_with("com.pbtechlab.pbFiler.tests.");
        // QA/staging instances never register a real service or touch the
        // normal user's permissions, login items, or default application.
        if (!isolated_test && (std::getenv("PBFILER_DATA_DIR") || !options_.screenshot.empty()
            || options_.qa_file_manager || options_.qa_settings || options_.qa_macros
            || !path::equivalent_lexical(executable_directory_.parent_path().parent_path(),
                                         "/Applications/pbFiler.app"))) return;
        const auto alive = finder_bridge_alive_;
        finder_open_server_ = std::make_unique<platform::FinderOpenServer>(
            [this, alive](std::filesystem::path folder, platform::FinderOpenCompletion completion) {
                if (!alive->load()) { completion(false); return; }
                slint::invoke_from_event_loop([this, alive, folder = std::move(folder),
                                               completion = std::move(completion)]() mutable {
                    if (!alive->load()) { completion(false); return; }
                    open_finder_folder(std::move(folder), std::move(completion));
                });
            }, [this, alive](bool activate) {
                slint::invoke_from_event_loop([this, alive, activate] {
                    if (!alive->load() || !app_) return;
                    if (activate) (*app_)->show();
                    platform::activate_finder_bridge_application(activate);
                });
            }, isolated_test ? options_.finder_bridge_test_endpoint : std::string{});
        if (isolated_test) return;
        synchronize_finder_integration();
        finder_bridge_timer_.start(slint::TimerMode::Repeated, std::chrono::seconds(2), [this] {
            if (finder_open_server_ && !finder_open_server_->running()) finder_open_server_->retry();
            synchronize_finder_integration();
            finish_finder_opens();
            const auto status = platform::finder_bridge_status(user_directory_);
            if (status.state != finder_bridge_status_.state || status.error != finder_bridge_status_.error) {
                finder_bridge_status_ = status;
                if (settings_visible_) { rebuild_settings_rows(); push_shell_state(); }
            }
        });
    }

    void synchronize_finder_integration()
    {
        if (!finder_open_server_) return;
        const bool enabled = platform::is_default_filer();
        if (finder_bridge_requested_ && *finder_bridge_requested_ == enabled) return;
        finder_bridge_requested_ = enabled;
        if (!finder_service_worker_) finder_service_worker_ = std::make_unique<LatestTaskWorker>();
        const auto application = executable_directory_.parent_path().parent_path();
        const auto data = user_directory_;
        const auto alive = finder_bridge_alive_;
        finder_service_worker_->submit([this, alive, enabled, application, data](std::stop_token stop) {
            if (stop.stop_requested() || !alive->load()) return;
            std::string error;
            const bool success = platform::configure_finder_bridge(enabled, application, data, error);
            if (!success && alive->load()) slint::invoke_from_event_loop([this, alive, error] {
                if (!alive->load()) return;
                finder_bridge_status_ = {platform::FinderBridgeState::Error, error};
                show_toast(i18n_.format("settings.finder_bridge_error", {error}));
                if (settings_visible_) rebuild_settings_rows();
                push_shell_state();
            });
        });
    }

    void open_finder_folder(std::filesystem::path folder, platform::FinderOpenCompletion completion)
    {
        const bool isolated_test = options_.qa_finder_bridge && std::getenv("PBFILER_DATA_DIR")
            && options_.finder_bridge_test_endpoint.starts_with("com.pbtechlab.pbFiler.tests.");
        if ((!isolated_test && !platform::is_default_filer()) || !folder.is_absolute() || pending_finder_opens_.size() >= 64
            || dialog_visible_) {
            completion(false); return;
        }
        folder = path::normalize(folder);
        int pane = valid_pane(active_pane_) ? active_pane_ : 0;
        auto *tab = active_tab(pane);
        const bool same_folder = tab && !tab->search_mode
            && path::equivalent_lexical(tab->directory, folder);
        if (!same_folder && !reuse_folder_tab(pane, folder)) {
            if (panes_[pane].full()) { completion(false); return; }
            tab = &panes_[pane].new_tab(folder);
            tab->loading = true;
            pending_finder_opens_.push_back({pane, tab->id, folder, std::move(completion),
                Clock::now() + std::chrono::seconds(7)});
            scan_active_tab(pane);
        } else {
            pane = active_pane_;
            tab = active_tab(pane);
            if (!tab) { completion(false); return; }
            pending_finder_opens_.push_back({pane, tab->id, folder, std::move(completion),
                Clock::now() + std::chrono::seconds(7)});
        }
        push_shell_state();
        finish_finder_opens();
    }

    void finish_finder_opens()
    {
        std::vector<PendingFinderOpen> waiting;
        for (auto &request : pending_finder_opens_) {
            const auto *tab = active_tab(request.pane);
            if (!tab || tab->id != request.tab_id
                || !path::equivalent_lexical(tab->directory, request.folder)
                || Clock::now() >= request.deadline) request.completion(false);
            else if (!tab->loading || !tab->files.all_entries().empty())
                request.completion(tab->error.empty());
            else waiting.push_back(std::move(request));
        }
        pending_finder_opens_ = std::move(waiting);
    }
#endif

    void open_external_paths(const std::vector<std::filesystem::path> &paths)
    {
        for (const auto &item : paths) {
            const auto target = path::normalize(item);
            const bool folder = is_browsable_directory(target);
            const auto directory = folder ? target : target.parent_path();
            if (!is_browsable_directory(directory)) continue;
            const int pane = valid_pane(active_pane_) ? active_pane_ : 0;
            const auto *current = active_tab(pane);
            if (!(current && !current->search_mode
                    && path::equivalent_lexical(current->directory / "", directory / ""))
                && !reuse_folder_tab(pane, directory)) {
                if (panes_[pane].full()) { show_toast(i18n_.text("tab.limit")); continue; }
                panes_[pane].new_tab(directory);
                active_pane_ = pane;
                scan_active_tab(pane);
            }
            if (!folder) {
                if (const auto *tab = active_tab(active_pane_))
                    request_shell_selection(active_pane_, tab->id, tab->directory, target,
                        kSelectItem | kClearOtherItems | kFocusItem | kRevealItem);
            }
            push_shell_state();
        }
    }

    void resolve_navigation(int pane, std::filesystem::path target,
                            std::function<void(int)> completion)
    {
        const auto *tab = active_tab(pane);
        if (!tab) return;
        if (!navigation_workers_[pane]) navigation_workers_[pane] = std::make_unique<LatestTaskWorker>(2);
        const auto generation = ++navigation_generations_[pane];
        navigation_pending_tabs_[pane] = tab->id;
        update_pane_view(pane);
        const auto id = tab->id;
        const auto origin = tab->directory;
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        navigation_workers_[pane]->submit([this, pane, id, origin, target = std::move(target), generation,
            alive, dispatch_mutex, completion = std::move(completion)](std::stop_token stop) mutable {
            if (stop.stop_requested() || !alive->load()) return;
            int kind = 0;
            if (is_browsable_directory(target)) kind = 1;
            else {
                std::error_code error;
                if (platform::is_file_package(target)
                    || std::filesystem::is_regular_file(path::for_io(target), error)) kind = 2;
#if defined(_WIN32)
                else if (path::is_shell_namespace(target)) kind = 2;
#endif
                else if (platform::is_network_authentication_error(error)
                         && platform::can_authenticate_network_path(target)) kind = 3;
            }
            if (stop.stop_requested() || !alive->load()) return;
            std::lock_guard lock(*dispatch_mutex);
            if (!alive->load()) return;
            slint::invoke_from_event_loop([this, pane, id, origin, generation, alive, kind,
                                           completion = std::move(completion)]() mutable {
                if (!alive->load() || navigation_generations_[pane] != generation) return;
                const auto *current = active_tab(pane);
                if (!current || current->id != id || current->directory != origin) return;
                navigation_pending_tabs_[pane] = 0;
                update_pane_view(pane);
                completion(kind);
            });
        });
    }

    void *network_dialog_owner()
    {
        if (!app_) return nullptr;
#if defined(_WIN32)
        return (*app_)->window().win32_hwnd();
#elif defined(__APPLE__)
        return (*app_)->window().appkit_view();
#else
        return nullptr;
#endif
    }

    using NetworkConnect = std::function<platform::NetworkConnectionResult(void *)>;

    void run_network_connection(int pane, NetworkConnect connect,
        std::function<void(platform::NetworkConnectionResult)> completion)
    {
        if (!valid_pane(pane) || !active_tab(pane) || !network_connection_.expired()) return;
        if (!navigation_workers_[pane])
            navigation_workers_[pane] = std::make_unique<LatestTaskWorker>(2);

        // The worker owns the request. Dropping a queued task or returning from
        // the OS dialog releases the guard even if the controller has closed.
        auto request = std::make_shared<NetworkConnect>(std::move(connect));
        network_connection_ = request;
        const auto id = active_tab(pane)->id;
        const auto origin = active_tab(pane)->directory;
        const auto generation = ++navigation_generations_[pane];
        navigation_pending_tabs_[pane] = id;
        update_pane_view(pane);
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        void *owner = network_dialog_owner();
        navigation_workers_[pane]->submit([this, pane, id, origin, generation,
            alive, dispatch_mutex, owner, request = std::move(request),
            completion = std::move(completion)](std::stop_token stop) mutable {
            if (stop.stop_requested() || !alive->load()) return;
            auto result = (*request)(owner);
            request.reset();
            if (stop.stop_requested() || !alive->load()) return;
            std::lock_guard lock(*dispatch_mutex);
            if (!alive->load()) return;
            slint::invoke_from_event_loop([this, pane, id, origin, generation,
                alive, result = std::move(result), completion = std::move(completion)]() mutable {
                if (!alive->load() || navigation_generations_[pane] != generation) return;
                const auto *current = active_tab(pane);
                if (!current || current->id != id || current->directory != origin) return;
                navigation_pending_tabs_[pane] = 0;
                update_pane_view(pane);
                completion(std::move(result));
            });
        });
    }

    void authenticate_network_path_async(int pane,
        std::filesystem::path target, std::function<void(bool)> completion)
    {
        run_network_connection(pane, [target = std::move(target)](void *owner) {
            return platform::authenticate_network_path(target, owner);
        }, [completion = std::move(completion)](auto result) {
            completion(result.state == platform::NetworkConnectionState::Connected);
        });
    }

    void mount_network_address_async(int pane, std::string address)
    {
        run_network_connection(pane, [address = std::move(address)](void *owner) {
            return platform::mount_network_address(address, owner);
        }, [this, pane](auto result) {
            if (result.state == platform::NetworkConnectionState::Connected && !result.locations.empty()) {
                refresh_drive_bar();
                navigate_directory(pane, result.locations.front(), {});
            }
        });
    }

    void launch_path_async(int pane, std::filesystem::path target,
                           std::string arguments = {}, bool administrator = false)
    {
        launch_async(pane, [target = std::move(target), arguments = std::move(arguments), administrator](std::string &error) {
            return platform::launch_item(target, arguments, administrator, error);
        });
    }

    template<typename Launch>
    void launch_async(int pane, Launch launch)
    {
        if (!navigation_workers_[pane]) navigation_workers_[pane] = std::make_unique<LatestTaskWorker>(2);
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        navigation_workers_[pane]->submit([this, launch = std::move(launch), alive, dispatch_mutex](std::stop_token stop) {
            if (stop.stop_requested() || !alive->load()) return;
            std::string error;
            if (launch(error)) return;
            if (stop.stop_requested() || !alive->load()) return;
            std::lock_guard lock(*dispatch_mutex);
            if (alive->load()) slint::invoke_from_event_loop([this, alive, error = std::move(error)] {
                if (alive->load()) show_toast(i18n_.format("error.open", {error}));
            });
        });
    }

    void navigate_directory(int pane, const std::filesystem::path &target,
                            std::filesystem::path parent_item)
    {
        if (!finish_inline_rename(pane)) return;
        if (reuse_folder_tab(pane, target)) return;
        auto *tab = active_tab(pane);
        if (!tab) return;
        tab->navigate(target);
        tab->pending_parent_item = std::move(parent_item);
        tab->search_mode = false;
        tab->grep_mode = false;
        tab->search_query.clear();
        scan_active_tab(pane);
        emit_script_event(script::EventKind::FolderChanged,
            static_cast<script::ObjectId>(pane + 1), tab->id,
            {{"path", path::to_utf8(target)}});
    }

    void navigate_address(int pane, std::string address)
    {
        if (platform::is_network_mount_address(address)) {
            mount_network_address_async(pane, std::move(address));
            return;
        }
        navigate(pane, path::from_utf8(address));
    }

    void navigate(int pane, std::filesystem::path target,
                  std::filesystem::path parent_item = {}, bool known_directory = false,
                  bool allow_network_auth = true)
    {
        if (!finish_inline_rename(pane) || !active_tab(pane) || target.empty()) return;
        target = path::normalize(target);
        if (known_directory) { navigate_directory(pane, target, std::move(parent_item)); return; }
        resolve_navigation(pane, target,
            [this, pane, target, allow_network_auth,
             parent_item = std::move(parent_item)](int kind) mutable {
                if (kind == 1) navigate_directory(pane, target, std::move(parent_item));
                else if (kind == 2) launch_path_async(pane, target);
                else if (kind == 3 && allow_network_auth) {
                    authenticate_network_path_async(pane, target,
                        [this, pane, target, parent_item = std::move(parent_item)](bool connected) mutable {
                            if (connected) navigate(pane, target, std::move(parent_item), false, false);
                        });
                }
                else show_toast(i18n_.format("error.scan", {path::to_utf8(target)}));
            });
    }

    void history_back(int pane)
    {
        if (!finish_inline_rename(pane)) return;
        if (const auto *tab = active_tab(pane); tab && tab->search_mode) {
            return_to_folder(pane);
            return;
        }
        if (const auto *tab = active_tab(pane); tab && tab->can_back()
            && reuse_folder_tab(pane, tab->history[tab->history_index - 1])) return;
        if (auto *tab = active_tab(pane); tab && tab->back()) {
            tab->search_mode = false;
            tab->grep_mode = false;
            scan_active_tab(pane);
        }
    }

    void history_forward(int pane)
    {
        if (!finish_inline_rename(pane)) return;
        if (const auto *tab = active_tab(pane); tab && tab->can_forward()
            && reuse_folder_tab(pane, tab->history[tab->history_index + 1])) return;
        if (auto *tab = active_tab(pane); tab && tab->forward()) {
            tab->search_mode = false;
            tab->grep_mode = false;
            scan_active_tab(pane);
        }
    }

    void go_up(int pane)
    {
        if (auto *tab = active_tab(pane)) {
#if defined(_WIN32)
            if (path::is_shell_namespace(tab->directory)) {
                navigate(pane, platform::shell_namespace_parent(tab->directory), tab->directory);
                return;
            }
            if (tab->directory == tab->directory.root_path()
                && tab->directory.root_name().native().size() == 2) {
                navigate(pane, path::normalize(L"shell:MyComputerFolder"), tab->directory);
                return;
            }
#endif
            navigate(pane, path::parent_or_self(tab->directory), tab->directory);
        }
    }

    void refresh(int pane)
    {
        if (!valid_pane(pane) || !active_tab(pane)) return;
        if (!finish_inline_rename(pane)) return;
        ++address_reset_tokens_[pane];
        stop_directory_watch(pane);
        scan_active_tab(pane);
    }

    void set_filter(int pane, std::string filter)
    {
        if (!finish_inline_rename(pane)) return;
        cancel_pending_inline_rename();
        if (auto *tab = active_tab(pane)) {
            tab->filter = std::move(filter);
            tab->files.set_filter(tab->filter);
            update_pane_view(pane);
        }
    }

    void sort(int pane, int column)
    {
        if (!finish_inline_rename(pane)) return;
        cancel_pending_inline_rename();
        auto *tab = active_tab(pane);
        if (!tab || column < 0 || column > 4) {
            return;
        }
        const auto selected = static_cast<SortColumn>(column);
        const bool ascending = selected == tab->files.sort_column()
            ? !tab->files.ascending() : true;
        tab->files.set_sort(selected, ascending);
        tab->keep_created_order = false;
        update_pane_view(pane);
    }

    void present_created_item(int pane)
    {
        auto *tab = active_tab(pane);
        if (!tab || tab->loading || tab->pending_created_item.empty()) return;
        const auto created = std::exchange(tab->pending_created_item, {});
        std::error_code error;
        auto entry = read_file_entry(created, error);
        if (!entry) { show_toast(error.message()); return; }
        // Put the created item at the end even if a watcher/scan saw it first.
        tab->files.apply_changes({std::move(*entry)}, {created}, true);
        tab->keep_created_order = true;
        if (!tab->filter.empty()) { tab->filter.clear(); tab->files.set_filter(""); }
        for (std::size_t row = 0; row < tab->files.visible_count(); ++row) {
            if (!path::equivalent_lexical(tab->files.visible_entry(row)->path, created)) continue;
            tab->files.select_only(row);
            ++file_reveal_tokens_[pane];
            begin_inline_rename(pane, static_cast<int>(row));
            break;
        }
    }

    void perform_background_action(int pane, platform::FolderBackgroundAction action)
    {
        switch (action) {
        case platform::FolderBackgroundAction::NewFolder: perform_action(pane, "file.new-folder"); break;
        case platform::FolderBackgroundAction::NewTextFile: perform_action(pane, "file.new-file"); break;
        case platform::FolderBackgroundAction::SortName: sort(pane, 0); break;
        case platform::FolderBackgroundAction::SortType: sort(pane, 1); break;
        case platform::FolderBackgroundAction::SortSize: sort(pane, 2); break;
        case platform::FolderBackgroundAction::SortModified: sort(pane, 3); break;
        case platform::FolderBackgroundAction::Refresh: refresh(pane); break;
        case platform::FolderBackgroundAction::Paste: perform_action(pane, "file.paste"); break;
        case platform::FolderBackgroundAction::Undo: replay_file_history(pane,false); break;
        case platform::FolderBackgroundAction::Redo: replay_file_history(pane,true); break;
        case platform::FolderBackgroundAction::None: break;
        }
    }

    void create_item(int pane, bool folder, const std::string &name)
    {
        if (!finish_inline_rename(pane)) return;
        auto *tab = active_tab(pane);
        if (!tab) return;
        std::filesystem::path created;
        std::string error;
        const bool success = folder
            ? FileOps::create_folder(tab->directory, name, created, error)
            : FileOps::create_text_file(tab->directory, name, created, error);
        if (!success) { show_toast(i18n_.text(error)); return; }
        tab->pending_created_item = std::move(created);
        remember_created(tab->pending_created_item);
        tab->keep_created_order = true;
        present_created_item(pane);
    }

    void cancel_inline_rename(int pane)
    {
        if (inline_rename_pane_ != pane) return;
        inline_rename_pane_ = -1;
        inline_rename_path_.clear();
        update_pane_view(pane);
    }

    void cancel_pending_inline_rename()
    {
        rename_click_timer_.stop();
        pointer_rename_candidate_.fill(false);
    }

    void begin_inline_rename(int pane, int row)
    {
        cancel_pending_inline_rename();
        auto *tab = active_tab(pane);
        const auto *entry = tab && row >= 0 ? tab->files.visible_entry(row) : nullptr;
        if (!entry || entry->grep_result || entry->shell_item) return;
        inline_rename_pane_ = pane;
        inline_rename_row_ = row;
        ++inline_rename_token_;
        inline_rename_tab_ = tab->id;
        inline_rename_path_ = entry->path;
        inline_rename_name_ = entry->name;
        inline_rename_draft_ = entry->name;
        inline_rename_submitted_ = false;
        inline_rename_select_length_ = static_cast<int>(entry->name.size());
        if (!entry->directory) {
            const auto dot = entry->name.rfind('.');
            if (dot != std::string::npos && dot > 0) inline_rename_select_length_ = static_cast<int>(dot);
        }
        last_pointer_click_identity_[pane].clear();
        ++file_reveal_tokens_[pane];
        update_pane_view(pane);
        push_shell_state();
    }

    bool finish_inline_rename(int pane)
    {
        return inline_rename_pane_ != pane
            || submit_inline_rename(pane, inline_rename_draft_);
    }

    bool submit_inline_rename(int pane, const std::string &name)
    {
        auto *tab = active_tab(pane);
        if (inline_rename_pane_ != pane || !tab || tab->id != inline_rename_tab_) return true;
        if (inline_rename_submitted_) return true;
        if (dialog_visible_ && dialog_kind_ == "file-error") return false;
        if (!FileOps::valid_filename(name)) { show_toast(i18n_.text("file.invalid_name")); return false; }
        const auto source = inline_rename_path_;
        std::filesystem::path target;
        inline_rename_submitted_ = true;
        const bool renamed = name == inline_rename_name_ || rename_item(pane, source, name, target);
        if (!renamed) target.clear();
        if (!target.empty()) {
            remember_renamed(source,target);
            const auto key = thumbnail_identity(source);
            if (!renamed_sources_.contains(key)) renamed_source_order_.push_back(key);
            renamed_sources_.insert_or_assign(key, Clock::now());
            while (renamed_sources_.size() > 1024) {
                renamed_sources_.erase(renamed_source_order_.front());
                renamed_source_order_.pop_front();
            }
            for (auto &state : watch_states_) std::erase_if(state.updates, [&](const auto &entry) {
                return path::equivalent_lexical(entry.path, source);
            });
        }
        // Defer model changes until TextInput has finished its key/focus event.
        slint::invoke_from_event_loop([this, pane, source, target, directory = tab->directory, id = tab->id,
                                      token = inline_rename_token_] {
            if (inline_rename_token_ == token) cancel_inline_rename(pane);
            const auto location = locate_tab(id);
            if (!location || target.empty()) return;
            auto *current = &panes_[location->first].tabs()[location->second];
            const auto old_key = path::to_utf8(path::normalize(source));
            const auto new_key = path::to_utf8(path::normalize(target));
            const auto remap = [&](DirectoryViewState &view) {
                if (!path::equivalent_lexical(view.directory, directory)) return;
                for (auto &key : view.selection.selected) if (key == old_key) key = new_key;
                if (view.selection.focus == old_key) view.selection.focus = new_key;
                if (view.selection.anchor == old_key) view.selection.anchor = new_key;
            };
            for (auto &view : current->directory_views) remap(view);
            if (current->pending_directory_view) remap(*current->pending_directory_view);
            // The click that accepted the name may already have navigated
            // this tab. Do not insert the renamed item in that other folder.
            if (!path::equivalent_lexical(current->directory, directory)) return;
            std::error_code error;
            if (auto entry = read_file_entry(target, error)) {
                current->files.rename_entry(source, std::move(*entry), current->keep_created_order || settings_.new_item_position == "bottom");
                // rename_entry preserves selection, including a different item
                // selected by the click that committed this edit.
                sidebar_view_keys_[pane].clear();
                if (active_tab(location->first)->id == id) update_pane_view(location->first);
            }
        });
        return renamed;
    }

    void end_file_pointer(int pane)
    {
        if (pointer_press_row_[pane] >= 0) last_pointer_click_identity_[pane].clear();
        pointer_press_row_[pane] = -1;
        pointer_rename_candidate_[pane] = false;
        pointer_identity_[pane].clear();
    }

    int pressed_file_row(int pane, int hint) const
    {
        const auto *tab = panes_[pane].active_tab();
        const auto &identity = pointer_identity_[pane];
        if (!tab || identity.empty()) return -1;
        const auto matches = [&](std::size_t row) {
            const auto *entry = tab->files.visible_entry(row);
            return entry && entry->identity == identity;
        };
        if (hint >= 0 && matches(static_cast<std::size_t>(hint))) return hint;
        for (std::size_t row = 0; row < tab->files.visible_count(); ++row) {
            if (matches(row)) return static_cast<int>(row);
        }
        return -1;
    }

    void row_click(int pane, int row, bool control, bool shift, bool on_name = true,
                   float x = 0, float y = 0, bool had_focus = true)
    {
        cancel_pending_inline_rename();
        if (!finish_inline_rename(pane)) return;
        auto *tab = active_tab(pane);
        if (tab && !pointer_identity_[pane].empty()) row = pressed_file_row(pane, row);
        if (!tab || row < 0 || static_cast<std::size_t>(row) >= tab->files.visible_count()) {
            return;
        }
        const auto *clicked_entry = tab->files.visible_entry(
            static_cast<std::size_t>(row));
        if (!clicked_entry) return;
        const auto clicked_path = clicked_entry->path;
        const auto clicked_identity = clicked_entry->identity.empty()
            ? thumbnail_identity(clicked_path) : clicked_entry->identity;
        const bool was_selected = tab->files.is_selected(
            static_cast<std::size_t>(row));
        pointer_press_was_selected_[pane] = was_selected;
        pointer_press_row_[pane] = row;
        const auto now = Clock::now();
#if defined(_WIN32)
        const auto double_click_interval = platform::double_click_interval();
        const auto hwnd = app_ ? static_cast<HWND>((*app_)->window().win32_hwnd()) : nullptr;
        const auto dpi = hwnd ? GetDpiForWindow(hwnd) : 96u;
        const float scale = dpi ? dpi / 96.0f : 1.0f;
        const float click_width = GetSystemMetricsForDpi(SM_CXDOUBLECLK, dpi ? dpi : 96u) / scale;
        const float click_height = GetSystemMetricsForDpi(SM_CYDOUBLECLK, dpi ? dpi : 96u) / scale;
#else
        const auto double_click_interval = platform::double_click_interval();
        const float click_width = 8, click_height = 8;
#endif
        const bool same_item = last_pointer_click_identity_[pane] == clicked_identity
            && last_pointer_click_tab_[pane] == tab->id;
        const auto interval = now - last_pointer_click_time_[pane];
        const bool nearby = std::abs(x - last_pointer_click_x_[pane]) <= click_width / 2
            && std::abs(y - last_pointer_click_y_[pane]) <= click_height / 2;
        const bool new_folder_tab = control && clicked_entry->directory;
        const bool activate = !shift && (!control || new_folder_tab) && same_item && nearby
            && last_pointer_click_control_[pane] == control && interval <= double_click_interval;
        last_pointer_click_control_[pane] = control;
        // Windows label editing depends on the selection before this press,
        // not on when or how the item was selected. The release starts a
        // double-click timer; another press cancels it before activation.
        pointer_rename_candidate_[pane] = had_focus && !activate && !control && !shift
            && on_name && was_selected && tab->files.selected_count() == 1;
        last_pointer_click_tab_[pane] = tab->id;
        if (activate) {
            last_pointer_click_identity_[pane].clear();
        } else {
            last_pointer_click_identity_[pane] = clicked_identity;
            last_pointer_click_time_[pane] = now;
            last_pointer_click_x_[pane] = x;
            last_pointer_click_y_[pane] = y;
        }
        active_pane_ = pane;
        if (shift) {
            tab->files.select_range(static_cast<std::size_t>(row));
        } else if (control) {
            if (!was_selected) {
                tab->files.toggle_selection(static_cast<std::size_t>(row));
            } else {
                tab->files.set_focus_row(row);
            }
        } else {
            if (was_selected) tab->files.set_focus_row(row);
            else tab->files.select_only(static_cast<std::size_t>(row));
        }
        // Do not replace the row model while its TouchArea owns the pointer.
        // Slint cancels that pointer grab when the delegate is refreshed,
        // which prevented the movement threshold from ever starting D&D.
        // The view is synchronized on release or immediately before the
        // native drag loop begins.
        emit_script_event(script::EventKind::SelectionChanged,
            static_cast<script::ObjectId>(pane + 1), tab->id,
            {{"count", static_cast<std::int64_t>(tab->files.selected_count())}});
        if (activate) {
            // Finish dispatching the row's pointer event before replacing
            // its delegate and the model-bound address. Snapshot the path
            // and tab so a queued open cannot apply to another active tab.
            const auto tab_id = tab->id;
            pointer_press_row_[pane] = -1;
            // The queued navigation replaces the pressed row before Slint can
            // deliver its release/cancel event. End the old pointer session
            // here so the new folder's streamed rows are not deferred forever.
            end_file_pointer(pane);
            slint::invoke_from_event_loop([this, pane, tab_id, clicked_path, new_folder_tab] {
                const auto *current = active_tab(pane);
                if (!current || current->id != tab_id) return;
                if (new_folder_tab) new_tab(pane, clicked_path);
                else navigate(pane, clicked_path);
            });
        }
    }

    void row_click_release(int pane, int row, bool control, bool shift, bool on_name = true)
    {
        auto *tab = active_tab(pane);
        if (!tab || pointer_press_row_[pane] < 0) return;
        row = pressed_file_row(pane, row);
        if (row < 0) return;
        const bool was_selected = pointer_press_was_selected_[pane];
        pointer_press_row_[pane] = -1;
        bool selection_changed = false;
        if (shift) {
            update_pane_view(pane);
            push_shell_state();
            return;
        }
        if (control) {
            if (was_selected) {
                tab->files.toggle_selection(static_cast<std::size_t>(row));
                selection_changed = true;
            }
        } else if (was_selected && tab->files.selected_count() > 1) {
            tab->files.select_only(static_cast<std::size_t>(row));
            selection_changed = true;
        }
        const bool rename = !control && !shift && on_name && pointer_rename_candidate_[pane];
        pointer_rename_candidate_[pane] = false;
        update_pane_view(pane);
        push_shell_state();
        if (rename) {
            const auto *entry = tab->files.visible_entry(row);
            const auto target = entry->path;
            const auto id = tab->id;
            const auto delay = platform::double_click_interval();
            rename_click_timer_.start(slint::TimerMode::SingleShot, delay,
                [this, pane, id, target] {
                    const auto *current = active_tab(pane);
                    const auto row = current ? visible_row_for_path(*current, target) : -1;
                    if (!current || current->id != id || active_pane_ != pane
                        || current->files.selected_count() != 1
                        || row < 0 || current->files.focus_row() != row
                        || !current->files.is_selected(static_cast<std::size_t>(row))) return;
#if defined(_WIN32)
                    if (app_) {
                        const auto window = static_cast<HWND>((*app_)->window().win32_hwnd());
                        if (window && GetForegroundWindow() != window) return;
                    }
#endif
                    begin_inline_rename(pane, row);
                });
        }
        if (selection_changed) {
            emit_script_event(script::EventKind::SelectionChanged,
                static_cast<script::ObjectId>(pane + 1), tab->id,
                {{"count", static_cast<std::int64_t>(tab->files.selected_count())}});
        }
    }

    std::filesystem::path file_drop_destination(int pane, int row) const
    {
        if (!valid_pane(pane)) return {};
        const auto *tab = panes_[pane].active_tab();
        if (!tab) return {};
        if (row >= 0 && static_cast<std::size_t>(row) < tab->files.visible_count()) {
            if (const auto *entry = tab->files.visible_entry(
                    static_cast<std::size_t>(row));
                entry && !entry->grep_result) {
                std::error_code error;
                if (std::filesystem::is_directory(entry->path, error) && !error) {
                    return entry->path;
                }
#if defined(_WIN32)
                error.clear();
                if (std::filesystem::is_regular_file(entry->path, error) && !error) {
                    return entry->path;
                }
#endif
            }
        }
        return tab->directory;
    }

    platform::FileDropDecodeResult decode_file_drop(
        int pane, int row, const slint::DataTransfer &data,
        SlintDragAction action) const
    {
        platform::SlintFileDropInput input;
        input.destination = file_drop_destination(pane, row);
#if defined(_WIN32)
        // Native OLE forwards the original IDataObject to a file's Shell
        // handler. Slint's text fallback must never copy into that file's parent.
        std::error_code error;
        if (std::filesystem::is_regular_file(input.destination, error)) {
            return {{}, platform::FileDragEffect::None,
                    "file targets require a native Shell drop"};
        }
#endif
        input.proposed_effect = file_drag_effect(action);
        input.allowed_effects = platform::FileDragEffect::Copy
            | platform::FileDragEffect::Move
            | platform::FileDragEffect::Link;
        input.fallback_effect = platform::FileDragEffect::Copy;
        input.reject_recursive_drop = true;

        if (data.has_user_data()) {
            const auto user_data = data.user_data();
            if (const auto *native = std::any_cast<
                    std::vector<std::filesystem::path>>(&user_data)) {
                input.native_paths = *native;
            } else if (const auto *utf8_paths = std::any_cast<
                           std::vector<std::string>>(&user_data)) {
                input.native_paths.reserve(utf8_paths->size());
                for (const auto &item : *utf8_paths) {
                    input.native_paths.push_back(path::from_utf8(item));
                }
            }
        }
        if (const auto text = data.plain_text()) {
            input.plain_text_utf8 = std::string(*text);
        }
        return platform::decode_slint_file_drop(input);
    }

    void start_file_drag(int pane, int row, void *native_window,
                         bool right_drag)
    {
        cancel_pending_inline_rename();
        if (!valid_pane(pane)) return;
        row = pressed_file_row(pane, row);
        end_file_pointer(pane);
        auto *tab = active_tab(pane);
        if (!tab || row < 0
            || static_cast<std::size_t>(row) >= tab->files.visible_count()) {
            update_pane_view(pane);
            return;
        }
        if (!tab->files.is_selected(static_cast<std::size_t>(row))) {
            tab->files.select_only(static_cast<std::size_t>(row));
        }
        update_pane_view(pane);
        push_shell_state();
        start_file_drag_paths(pane, tab->files.selected_paths(), native_window,
                              right_drag);
    }

    void start_file_drag_paths(int pane,
                               std::vector<std::filesystem::path> paths,
                               void *native_window,
                               bool right_drag = false,
                               bool bookmark_only = false,
                               std::uint64_t source_tab_id = 0)
    {
        if (!valid_pane(pane) || paths.empty()) return;
        if (!bookmark_only && std::any_of(paths.begin(), paths.end(), path::is_shell_namespace)) {
            show_toast(i18n_.text("shell.filesystem_only"));
            return;
        }
        platform::FileDragRequest request;
        request.paths = std::move(paths);
        request.allowed_effects = bookmark_only ? platform::FileDragEffect::Link
            : platform::FileDragEffect::Copy
            | platform::FileDragEffect::Move
            | platform::FileDragEffect::Link;
        // Let the destination choose Explorer's default: move on the same
        // volume and copy across volumes. Modifiers still override it.
        request.preferred_effect = platform::FileDragEffect::None;
        request.owner_native_window = native_window;
        request.tab_reference = bookmark_only;
#if defined(_WIN32)
        if (bookmark_only) {
            const auto label = source_tab_id && locate_tab(source_tab_id)
                ? panes_[pane].tabs()[locate_tab(source_tab_id)->second].title
                : path::display_name(request.paths.front());
            request.tab_feedback = [this, native_window, label, was_outside = false](bool outside) mutable {
                if (!app_) return;
                auto &bridge = (*app_)->global<AppBridge>();
                if (outside) {
                    const auto &palette = (*app_)->global<Pal>();
                    const auto action = i18n_.text("tab.detach_hint");
                    bookmark_drag_ghost_.style(palette.get_surface(), palette.get_text_muted(),
                        palette.get_text_primary(), static_cast<float>(settings_.font_size));
                    const auto width = std::max(estimate_text_width_em(label) + 4,
                        estimate_text_width_em(action) + 2) * std::max(13.0f, settings_.font_size);
                    bookmark_drag_ghost_.update(static_cast<HWND>(native_window), label,
                        static_cast<int>(std::clamp(width, 220.0, 360.0)),
                        settings_.ghost_opacity, action);
                    bookmark_drop_highlight_.hide();
                } else if (was_outside && !bridge.get_native_bookmark_dragging()) {
                    bookmark_drag_ghost_.hide();
                }
                was_outside = outside;
                bridge.set_native_drag_ghost_visible(bookmark_drag_ghost_.visible());
            };
        }
#endif
        if (app_) {
            (*app_)->global<AppBridge>().set_native_source_label(slint::SharedString(path::display_name(request.paths.front())));
            (*app_)->global<AppBridge>().set_native_source_path(slint::SharedString(path::to_utf8(request.paths.front())));
        }
        outbound_right_drag_ = right_drag;
        outbound_bookmark_only_ = bookmark_only;
        const auto result = platform::begin_file_drag(request);
        native_drop_tab_hover_id_ = 0;
        outbound_right_drag_ = false;
        outbound_bookmark_only_ = false;
        if (app_) {
            (*app_)->global<AppBridge>().set_native_bookmark_dragging(false);
            (*app_)->global<AppBridge>().set_native_source_label("");
            (*app_)->global<AppBridge>().set_native_source_path("");
            (*app_)->global<AppBridge>().set_native_drag_ghost_visible(false);
        }
#if defined(_WIN32)
        bookmark_drag_ghost_.hide();
        bookmark_drop_highlight_.hide();
#endif
        if (bookmark_only && result.released_outside_owner
            && result.effect == platform::FileDragEffect::None
            && (result.status == platform::FileDragStatus::Dropped
                || result.status == platform::FileDragStatus::Cancelled)) {
            std::string error;
            if (!platform::open_new_window(request.paths.front(), error)) show_toast(error);
            else if (source_tab_id) finish_tab_detach(source_tab_id);
        }
        if (result.status == platform::FileDragStatus::Failed
            || result.status == platform::FileDragStatus::Unsupported) {
            show_toast(i18n_.format("drop.drag_failed",
                {result.error.empty() ? i18n_.text("file.operation_failed")
                                      : result.error}));
        }
    }

    SlintDragAction can_file_drop(int pane, int row,
                                  const slint::DataTransfer &data,
                                  SlintDragAction action) const
    {
        const auto decoded = decode_file_drop(pane, row, data, action);
        return decoded.accepted() ? slint_drag_action(decoded.effect)
                                  : SlintDragAction::None;
    }

    SlintDragAction accept_file_drop(int pane, int row,
                                     const slint::DataTransfer &data,
                                     SlintDragAction action)
    {
        auto decoded = decode_file_drop(pane, row, data, action);
        if (!decoded.accepted()) {
            if (!decoded.error.empty()) {
                show_toast(i18n_.format("drop.rejected", {decoded.error}));
            }
            return SlintDragAction::None;
        }
        const auto effect = decoded.effect;
        const auto destination = file_drop_destination(pane, row);
        const bool queued = queue_file_drop_operation(pane,
            std::move(decoded.paths), destination, effect);
        return queued ? slint_drag_action(effect) : SlintDragAction::None;
    }

    bool queue_file_drop_operation(
        int pane, std::vector<std::filesystem::path> sources,
        std::filesystem::path destination, platform::FileDragEffect effect)
    {
        const bool duplicate_in_place = effect == platform::FileDragEffect::Copy
            && std::any_of(sources.begin(), sources.end(),
                [&destination](const auto &source) {
                    return path::equivalent_lexical(
                        source.parent_path(), destination);
                });
        const bool queued = queue_operation(i18n_.text("action.paste"), true,
            [this, sources = std::move(sources), destination, effect,
             duplicate_in_place](
                std::stop_token stop) {
                platform::OperationControl control{stop,
                    [this](const platform::OperationProgress &progress) {
                        report_operation_progress(progress);
                    }};
                if (effect == platform::FileDragEffect::Link) {
                    return platform::create_file_links(
                        sources, destination, control);
                }
                control.native_progress = true;
                return platform::shell_copy_or_move(
                    sources, destination,
                    effect == platform::FileDragEffect::Move
                        ? platform::ClipboardAction::Move
                        : platform::ClipboardAction::Copy,
                    duplicate_in_place ? platform::CollisionPolicy::KeepBoth
                                       : platform::CollisionPolicy::Ask,
                    control);
            },
            [this, pane](platform::OperationResult result) {
                operation_finished(pane, std::move(result));
            }, effect != platform::FileDragEffect::Link, true);
        return queued;
    }

    void maybe_activate_native_drop_tab(const FileDropHit &hit)
    {
        if (!hit.tab || !valid_pane(hit.pane) || hit.tab_index < 0
            || static_cast<std::size_t>(hit.tab_index) >= panes_[hit.pane].tabs().size()
            || outbound_bookmark_only_) {
            native_drop_tab_hover_id_ = 0;
            return;
        }
        const auto id = panes_[hit.pane].tabs()[hit.tab_index].id;
        if (active_tab(hit.pane) && active_tab(hit.pane)->id == id) {
            native_drop_tab_hover_id_ = 0;
            return;
        }
        if (native_drop_tab_hover_id_ != id || native_drop_tab_hover_pane_ != hit.pane) {
            native_drop_tab_hover_id_ = id;
            native_drop_tab_hover_pane_ = hit.pane;
            native_drop_tab_hover_since_ = Clock::now();
        } else if (Clock::now() - native_drop_tab_hover_since_ >= std::chrono::milliseconds(450)) {
            native_drop_tab_hover_id_ = 0;
            activate_tab(hit.pane, hit.tab_index);
        }
    }

    std::optional<FileDropHit> native_drop_hit_at(
        platform::FileDropPoint point)
    {
        if (!app_) return std::nullopt;
        const auto local = platform::file_drop_point_to_window(
            native_drop_window_, point);
        if (!local) return std::nullopt;
        auto &bridge = (*app_)->global<AppBridge>();
        bridge.set_native_drag_x(local->x);
        bridge.set_native_drag_y(local->y);
        bridge.set_native_bookmark_dragging(true);
        auto hit = (*app_)->invoke_native_drop_hit(local->x, local->y);
        bridge.set_native_bookmark_parent(hit.bookmark ? hit.bookmark_parent : slint::SharedString{});
        bridge.set_native_bookmark_target(hit.bookmark ? hit.bookmark_target : slint::SharedString{});
        bridge.set_native_bookmark_after(hit.bookmark_after);
        if (!hit.valid || !valid_pane(hit.pane)) {
            native_drop_tab_hover_id_ = 0;
            return std::nullopt;
        }
        maybe_activate_native_drop_tab(hit);
        if (!hit.path.empty()) {
            std::error_code error;
            if (!std::filesystem::is_directory(
                    path::from_utf8(std::string(hit.path)), error) || error) {
                return std::nullopt;
            }
        }
        return hit;
    }

    std::filesystem::path native_drop_destination(
        const FileDropHit &hit) const
    {
        if (hit.tab) {
            if (!valid_pane(hit.pane) || hit.tab_index < 0
                || static_cast<std::size_t>(hit.tab_index) >= panes_[hit.pane].tabs().size())
                return {};
            const auto &directory = panes_[hit.pane].tabs()[hit.tab_index].directory;
            return path::is_shell_namespace(directory) ? std::filesystem::path{} : directory;
        }
        if (!hit.path.empty()) {
            return path::from_utf8(std::string(hit.path));
        }
        return file_drop_destination(hit.pane, hit.row);
    }

    void set_native_drop_visual(const std::optional<FileDropHit> &hit,
                                platform::FileDragEffect effect)
    {
        if (!app_) return;
        auto &bridge = (*app_)->global<AppBridge>();
        bridge.set_native_drop_visible(hit.has_value() && !hit->bookmark);
        bridge.set_native_drop_pane(hit ? hit->pane : -1);
        bridge.set_native_drop_row(hit ? hit->row : -1);
        bridge.set_native_drop_tab(hit && hit->tab ? hit->tab_index : -1);
        bridge.set_native_drop_path(hit ? hit->path : slint::SharedString{});
        bridge.set_native_drop_effect(effect == platform::FileDragEffect::Move
            ? "move" : effect == platform::FileDragEffect::Link ? "link"
              : effect == platform::FileDragEffect::Copy ? "copy" : "");
#if defined(_WIN32)
        const auto &palette = (*app_)->global<Pal>();
        const auto owner = static_cast<HWND>(native_drop_window_);
        if (bridge.get_native_bookmark_dragging()) {
            const auto title = bridge.get_native_source_label();
            if (!title.empty()) {
                bookmark_drag_ghost_.style(palette.get_surface(), palette.get_border(),
                    palette.get_text_primary(), static_cast<float>(settings_.font_size));
                bookmark_drag_ghost_.update(owner, std::string(title),
                    static_cast<int>(std::clamp(estimate_text_width_em(std::string(title))
                        * std::max(13.0f, settings_.font_size) + 28.0, 96.0, 240.0)),
                    settings_.ghost_opacity);
            }
        } else {
            bookmark_drag_ghost_.hide();
        }
        bridge.set_native_drag_ghost_visible(bookmark_drag_ghost_.visible());
        if (hit && hit->bookmark && effect != platform::FileDragEffect::None) {
            const auto group = bookmark_index(std::string(hit->bookmark_parent));
            const bool into_group = group.has_value();
            bookmark_drop_highlight_.style(palette.get_selected(),
                into_group ? palette.get_selected_border() : palette.get_accent_line(),
                palette.get_selected_text(), static_cast<float>(settings_.font_size));
            bookmark_drop_highlight_.update_highlight(owner, hit->bookmark_x,
                hit->bookmark_y, hit->bookmark_width, hit->bookmark_height,
                into_group ? std::string_view(settings_.bookmarks[*group].title) : std::string_view{});
        } else if (hit && effect != platform::FileDragEffect::None) {
            // OLE's nested loop can defer Slint paints. Paint a transparent,
            // mouse-transparent native outline immediately, as for bookmarks.
            const auto *tab = active_tab(hit->pane);
            const bool selected = hit->path.empty() && hit->row >= 0 && tab
                && tab->files.is_selected(static_cast<std::size_t>(hit->row));
            bookmark_drop_highlight_.style(palette.get_selected(),
                hit->tab ? palette.get_text_primary()
                    : selected ? palette.get_selected_border() : palette.get_accent_line(), palette.get_selected_text(),
                static_cast<float>(settings_.font_size));
            bookmark_drop_highlight_.update_highlight(owner,
                hit->target_x, hit->target_y, hit->target_width, hit->target_height);
        } else {
            bookmark_drop_highlight_.hide();
        }
#endif
        // OLE/AppKit runs a nested modal drag loop. Property updates alone can
        // otherwise wait until that loop exits, making a valid destination
        // appear to have no hover feedback while the pointer is moving.
        (*app_)->window().request_redraw();
    }

    void maybe_expand_native_drop_target(const FileDropHit &hit)
    {
        const std::string target(hit.path);
        if (target.empty() || !valid_pane(hit.pane)
            || !sidebar_models_[hit.pane]) {
            native_drop_hover_path_.clear();
            return;
        }
        if (native_drop_hover_path_ != target
            || native_drop_hover_pane_ != hit.pane) {
            native_drop_hover_path_ = target;
            native_drop_hover_pane_ = hit.pane;
            native_drop_hover_since_ = Clock::now();
            return;
        }
        if (Clock::now() - native_drop_hover_since_
            < std::chrono::milliseconds(700)) return;
        const auto model = sidebar_models_[hit.pane];
        for (std::size_t row = 0; row < model->row_count(); ++row) {
            const auto entry = model->row_data(row);
            if (!entry || std::string(entry->path) != target) continue;
            if (entry->expandable && !entry->expanded) {
                toggle_sidebar_node(hit.pane, std::string(entry->id));
            }
            break;
        }
        native_drop_hover_since_ = Clock::now()
            + std::chrono::hours(24);
    }

    platform::FileDragEffect choose_right_drop_effect(
        const platform::FileDropEvent &event)
    {
#if defined(_WIN32)
        const auto owner = static_cast<HWND>(native_drop_window_);
        if (!owner) return platform::FileDragEffect::None;
        HMENU menu = CreatePopupMenu();
        if (!menu) return platform::FileDragEffect::None;
        constexpr UINT copy_id = 1;
        constexpr UINT move_id = 2;
        constexpr UINT link_id = 3;
        constexpr UINT cancel_id = 4;
        const auto append = [&](UINT id, std::string_view key) {
            const auto label = path::from_utf8(i18n_.text(key)).wstring();
            AppendMenuW(menu, MF_STRING, id, label.c_str());
        };
        if (platform::has_file_drag_effect(event.source_effects,
                platform::FileDragEffect::Copy)) append(copy_id, "drop.copy_here");
        if (platform::has_file_drag_effect(event.source_effects,
                platform::FileDragEffect::Move)) append(move_id, "drop.move_here");
        if (platform::has_file_drag_effect(event.source_effects,
                platform::FileDragEffect::Link)) append(link_id, "drop.link_here");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        append(cancel_id, "drop.cancel");
        SetForegroundWindow(owner);
        const UINT selected = TrackPopupMenuEx(menu,
            TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
            event.screen_position.screen_x, event.screen_position.screen_y,
            owner, nullptr);
        DestroyMenu(menu);
        PostMessageW(owner, WM_NULL, 0, 0);
        return selected == copy_id ? platform::FileDragEffect::Copy
            : selected == move_id ? platform::FileDragEffect::Move
            : selected == link_id ? platform::FileDragEffect::Link
            : platform::FileDragEffect::None;
#elif defined(__APPLE__)
        // macOS: Windowsの右ドラッグと同じ選択肢を NSMenu で表示する
        enum : int { CopyId = 1, MoveId, LinkId, CancelId };
        std::vector<platform::PopupMenuItem> items;
        if (platform::has_file_drag_effect(event.source_effects,
                platform::FileDragEffect::Copy)) {
            items.push_back({CopyId, i18n_.text("drop.copy_here")});
        }
        if (platform::has_file_drag_effect(event.source_effects,
                platform::FileDragEffect::Move)) {
            items.push_back({MoveId, i18n_.text("drop.move_here")});
        }
        if (platform::has_file_drag_effect(event.source_effects,
                platform::FileDragEffect::Link)) {
            items.push_back({LinkId, i18n_.text("drop.link_here")});
        }
        items.push_back({0, {}, true, true});
        items.push_back({CancelId, i18n_.text("drop.cancel")});
        const int selected = platform::show_popup_menu(native_drop_window_, items);
        return selected == CopyId ? platform::FileDragEffect::Copy
            : selected == MoveId ? platform::FileDragEffect::Move
            : selected == LinkId ? platform::FileDragEffect::Link
            : platform::FileDragEffect::None;
#else
        return event.proposed_effect;
#endif
    }

    platform::FileDragEffect handle_native_file_drop(
        const platform::FileDropEvent &event)
    {
        if (event.phase == platform::FileDropPhase::Drop) native_drop_tab_hover_id_ = 0;
        if (event.phase == platform::FileDropPhase::Leave) {
            native_drop_tab_hover_id_ = 0;
            if (app_) (*app_)->global<AppBridge>().set_native_bookmark_dragging(false);
            native_drop_hover_path_.clear();
            set_native_drop_visual(std::nullopt,
                                   platform::FileDragEffect::None);
            return platform::FileDragEffect::None;
        }
        const auto hit = native_drop_hit_;
        if (!hit) {
            set_native_drop_visual(std::nullopt,
                                   platform::FileDragEffect::None);
            return platform::FileDragEffect::None;
        }
        if (hit->bookmark) {
            if (event.deferred_source_paths) {
                set_native_drop_visual(std::nullopt, platform::FileDragEffect::None);
                return platform::FileDragEffect::None;
            }
            // Register references only. Never advertise a move of the source.
            const auto effect = platform::has_file_drag_effect(event.source_effects,
                    platform::FileDragEffect::Link) ? platform::FileDragEffect::Link
                : platform::has_file_drag_effect(event.source_effects,
                    platform::FileDragEffect::Copy) ? platform::FileDragEffect::Copy
                : platform::FileDragEffect::None;
            if (effect == platform::FileDragEffect::None || event.paths.empty()) return effect;
            if (event.phase == platform::FileDropPhase::Drop) {
                std::string parent(hit->bookmark_parent);
                if (!parent.empty()) {
                    const auto index = bookmark_index(parent);
                    if (!index || settings_.bookmarks[*index].kind != "group") parent.clear();
                }
                std::string anchor(hit->bookmark_target);
                bool after = hit->bookmark_after;
                for (const auto &source : event.paths) {
                    const auto created = add_bookmark_target(hit->pane, source, parent);
                    if (created.empty()) continue;
                    reorder_bookmark_near(created, anchor, after);
                    anchor = created;
                    after = true;
                }
                if (app_) (*app_)->global<AppBridge>().set_native_bookmark_dragging(false);
                set_native_drop_visual(std::nullopt, platform::FileDragEffect::None);
            } else {
                set_native_drop_visual(hit, effect);
            }
            return effect;
        }
          // Bookmark registration has no filesystem destination. Validate actual
          // file operations here, after distinguishing the two target types.
        if (outbound_bookmark_only_) {
            set_native_drop_visual(std::nullopt, platform::FileDragEffect::None);
            return platform::FileDragEffect::None;
        }
        if (hit->tab && event.destination.empty()) {
            set_native_drop_visual(std::nullopt, platform::FileDragEffect::None);
            return platform::FileDragEffect::None;
        }
        if (event.shell_file_target) {
            // An executable/Shell extension performs its own work and does
            // not report an exact reversible delta to this controller.
            // No copy/move job: the platform delivers the original data object
            // to this file's Shell handler after we approve the negotiated effect.
            const auto effect = event.proposed_effect;
            if (event.deferred_source_paths) {
                if (event.phase == platform::FileDropPhase::Drop && hit->tab
                    && panes_[hit->pane].active_index() != static_cast<std::size_t>(hit->tab_index))
                    activate_tab(hit->pane, hit->tab_index);
                if (event.phase != platform::FileDropPhase::Drop)
                    maybe_expand_native_drop_target(*hit);
            }
            if (event.phase == platform::FileDropPhase::Drop
                || effect == platform::FileDragEffect::None) {
                if (app_) (*app_)->global<AppBridge>().set_native_bookmark_dragging(false);
                set_native_drop_visual(std::nullopt, platform::FileDragEffect::None);
            } else {
                set_native_drop_visual(hit, effect);
            }
            return effect;
        }
        if (event.proposed_effect != platform::FileDragEffect::Link) {
            std::string error;
            const std::vector<std::filesystem::path> sources(event.paths.begin(), event.paths.end());
            if (!platform::validate_file_drop_destination(sources, event.destination, error)) {
                set_native_drop_visual(std::nullopt, platform::FileDragEffect::None);
                return platform::FileDragEffect::None;
            }
        }
        const bool no_op_move = event.proposed_effect
                == platform::FileDragEffect::Move
            && !(event.modifiers.secondary_button || outbound_right_drag_)
            && !event.paths.empty()
            && std::all_of(event.paths.begin(), event.paths.end(),
                [&event](const auto &source) {
                    return path::equivalent_lexical(
                        source.parent_path(), event.destination);
                });
        if (no_op_move) {
            set_native_drop_visual(std::nullopt,
                                   platform::FileDragEffect::None);
            return platform::FileDragEffect::None;
        }
        if (event.phase != platform::FileDropPhase::Drop) {
            maybe_expand_native_drop_target(*hit);
            set_native_drop_visual(hit, event.proposed_effect);
            return event.proposed_effect;
        }
        auto effect = event.proposed_effect;
        native_drop_tab_hover_id_ = 0;
        native_drop_hover_path_.clear();
        if (event.modifiers.secondary_button || outbound_right_drag_) {
            effect = choose_right_drop_effect(event);
            if (effect == platform::FileDragEffect::None) {
                set_native_drop_visual(std::nullopt,
                                       platform::FileDragEffect::None);
                return platform::FileDragEffect::None;
            }
        }
        const int pane = hit->pane;
        if (hit->tab && panes_[pane].active_index() != static_cast<std::size_t>(hit->tab_index))
            activate_tab(pane, hit->tab_index);
        active_pane_ = pane;
        std::vector<std::filesystem::path> sources(
            event.paths.begin(), event.paths.end());
        const auto accepted = queue_file_drop_operation(pane, std::move(sources),
                   event.destination, effect)
            ? effect
            : platform::FileDragEffect::None;
        if (app_) (*app_)->global<AppBridge>().set_native_bookmark_dragging(false);
        set_native_drop_visual(std::nullopt,
                               platform::FileDragEffect::None);
        return accepted;
    }

    bool register_native_file_drop_target(void *native_window)
    {
        if (!native_window) return false;
        platform::FileDropTargetOptions options;
        options.allowed_effects = platform::FileDragEffect::Copy
            | platform::FileDragEffect::Move
            | platform::FileDragEffect::Link;
        options.fallback_effect = platform::FileDragEffect::Copy;
        options.reject_recursive_drop = false; // Handler validates filesystem targets.
#if defined(_WIN32)
        options.replace_existing_target = true;
        options.delegate_file_targets = true;
#endif
        options.destination = [this](platform::FileDropPoint point) {
            native_drop_hit_ = native_drop_hit_at(point);
            return native_drop_hit_ ? native_drop_destination(*native_drop_hit_)
                                    : std::filesystem::path{};
        };
        options.handler = [this](const platform::FileDropEvent &event) {
            return handle_native_file_drop(event);
        };
        auto registration = platform::register_file_drop_target(
            native_window, std::move(options));
        if (registration.valid()) {
            native_drop_targets_.push_back(std::move(registration));
            trace_.mark("native file drop target ready");
            return true;
        } else {
            const auto &error = registration.error();
            trace_.mark(error.empty() ? "native file drop target unavailable"
                                      : error.c_str());
            return false;
        }
    }

#if defined(__APPLE__)
    // macOS: Finderのコンテキストメニューは公開APIで出せないため、
    // pbFilerの既存アクションを並べた独自メニューを表示する。
    void *appkit_view() const
    {
        return app_ ? (*app_)->window().appkit_view() : nullptr;
    }

    void mac_row_context_menu(int pane, int row)
    {
        auto *tab = active_tab(pane);
        if (!tab) return;
        const bool single = tab->files.selected_count() == 1;
        enum : int { Open = 1, Copy, Cut, Paste, Rename, Trash, Reveal, Info };
        const std::vector<platform::PopupMenuItem> items{
            {Open, i18n_.text("command.selection.open"), single},
            {0, {}, true, true},
            {Copy, i18n_.text("action.copy")},
            {Cut, i18n_.text("action.cut")},
            {Paste, i18n_.text("action.paste")},
            {0, {}, true, true},
            {Rename, i18n_.text("action.rename")},
            {Trash, i18n_.text("action.delete")},
            {0, {}, true, true},
            {Reveal, i18n_.text("action.reveal"), single},
            {Info, i18n_.text("action.properties")},
        };
        switch (platform::show_popup_menu(appkit_view(), items)) {
        case Open: row_open(pane, row); break;
        case Copy: perform_action(pane, "file.copy"); break;
        case Cut: perform_action(pane, "file.cut"); break;
        case Paste: perform_action(pane, "file.paste"); break;
        case Rename: perform_action(pane, "file.rename"); break;
        case Trash: perform_action(pane, "file.delete"); break;
        case Reveal: perform_action(pane, "file.reveal"); break;
        case Info: perform_action(pane, "file.properties"); break;
        default: break;
        }
    }

    platform::FolderBackgroundAction mac_background_context_menu(int pane)
    {
        using Action = platform::FolderBackgroundAction;
        auto *tab = active_tab(pane);
        if (!tab) return Action::None;
        enum : int {
            NewFolder = 1, NewFile, Paste, SortName, SortType, SortSize,
            SortModified, Refresh, Reveal, Info
        };
        const auto sort_label = [this](const char *column) {
            return i18n_.format("context.sort_by", {i18n_.text(column)});
        };
        const std::vector<platform::PopupMenuItem> items{
            {NewFolder, i18n_.text("action.new_folder")},
            {NewFile, i18n_.text("action.new_file")},
            {0, {}, true, true},
            {Paste, i18n_.text("action.paste")},
            {0, {}, true, true},
            {SortName, sort_label("column.name")},
            {SortType, sort_label("column.type")},
            {SortSize, sort_label("column.size")},
            {SortModified, sort_label("column.modified")},
            {0, {}, true, true},
            {Refresh, i18n_.text("action.refresh")},
            {Reveal, i18n_.text("action.reveal")},
            {Info, i18n_.text("action.properties")},
        };
        const auto directory = tab->directory;
        std::string error;
        switch (platform::show_popup_menu(appkit_view(), items)) {
        case NewFolder: perform_action(pane, "file.new-folder"); break;
        case NewFile: perform_action(pane, "file.new-file"); break;
        case Paste: perform_action(pane, "file.paste"); break;
        case SortName: return Action::SortName;
        case SortType: return Action::SortType;
        case SortSize: return Action::SortSize;
        case SortModified: return Action::SortModified;
        case Refresh: return Action::Refresh;
        case Reveal:
            if (!platform::reveal_item(directory, error)) show_toast(error);
            break;
        case Info:
            if (!platform::show_properties({directory}, error)) show_toast(error);
            break;
        default: break;
        }
        return Action::None;
    }

    void mac_sidebar_context_menu(const std::filesystem::path &target)
    {
        enum : int { Reveal = 1, Info };
        const std::vector<platform::PopupMenuItem> items{
            {Reveal, i18n_.text("action.reveal")},
            {Info, i18n_.text("action.properties")},
        };
        std::string error;
        switch (platform::show_popup_menu(appkit_view(), items)) {
        case Reveal:
            if (!platform::reveal_item(target, error)) show_toast(error);
            break;
        case Info:
            if (!platform::show_properties({target}, error)) show_toast(error);
            break;
        default: break;
        }
    }
#endif

    void row_context(int pane, int row, bool extended)
    {
        auto *tab = active_tab(pane);
        if (!tab || row < 0 || static_cast<std::size_t>(row) >= tab->files.visible_count()) {
            return;
        }
        if (!tab->files.is_selected(static_cast<std::size_t>(row))) {
            tab->files.select_only(static_cast<std::size_t>(row));
            update_pane_view(pane);
        }
        active_pane_ = pane;
        sidebar_action_path_[pane].reset();
#if defined(__APPLE__)
        mac_row_context_menu(pane, row);
#else
        std::string error;
        platform::FileContextAction action=platform::FileContextAction::None;
        const auto paths=tab->files.selected_paths();
        platform::FileContextCommands commands;
        std::vector<int> indices;
        for (std::size_t i = 0; i < macro_snapshot_.macros.size(); ++i) {
            const auto &macro = macro_snapshot_.macros[i];
            if (!macro.enabled || macro.context_parent.empty()) continue;
            const auto parent = path::from_utf8(macro.context_parent);
            if (!parent.is_absolute() || !path::equivalent_lexical(tab->directory, parent)
                || paths.empty() || !std::all_of(paths.begin(), paths.end(), [&](const auto &entry) {
                    return path::equivalent_lexical(entry.parent_path(), parent);
                })) continue;
            commands.labels.push_back(macro.name);
            indices.push_back(static_cast<int>(i));
        }
        if (!platform::show_shell_context_menu(paths, extended, error, &action, &commands)
            && !error.empty()) {
            show_toast(error);
        }
        if (commands.selected) {
            execute_macro(indices.at(*commands.selected), paths);
            return;
        }
        perform_shell_file_action(pane,action,paths);
#endif
        // Closing or cancelling a Shell menu must not rebuild the list: the
        // scan clears all rows and ListView consequently resets viewport-y.
        // Actual rename/delete/create operations are observed by FsWatcher;
        // an explicit Refresh command still calls refresh() directly.
    }

    void row_open(int pane, int row)
    {
        if (auto *tab = active_tab(pane)) {
            if (const auto *entry = tab->files.visible_entry(static_cast<std::size_t>(std::max(0, row)))) {
                if (entry->grep_result) {
                    std::string error;
                    if (!platform::open_in_editor(entry->path, entry->line,
                            entry->byte_column, settings_.editor_command, error)) {
                        show_toast(error.empty()
                            ? i18n_.text("grep.editor_failed") : std::move(error));
                    }
                    return;
                }
                #if defined(_WIN32)
                navigate(pane, entry->path, {}, entry->directory && !entry->shell_item);
#else
                navigate(pane, entry->path);
#endif
            }
        }
    }

    void perform_shell_file_action(int pane, platform::FileContextAction action,
                                    const std::vector<std::filesystem::path> &paths)
    {
        if(action==platform::FileContextAction::Delete){delete_items(pane,paths);return;}
        if(action==platform::FileContextAction::Rename&&paths.size()==1){
            const auto *tab=active_tab(pane);
            if(tab)for(std::size_t row=0;row<tab->files.visible_count();++row)
                if(path::equivalent_lexical(tab->files.visible_entry(row)->path,paths.front())){
                    begin_inline_rename(pane,static_cast<int>(row));return;
                }
            shell_rename_path_=paths.front();
            show_dialog("shell-rename",pane,i18n_.text("action.rename"),"",path::display_name(paths.front()),true);
        }else if(action==platform::FileContextAction::Paste&&paths.size()==1){
            perform_action(pane,"file.paste",paths.front());
        }
    }

    void move_focus(int pane, int target, bool shift)
    {
        auto *tab = active_tab(pane);
        if (!tab || !tab->files.visible_count()) {
            return;
        }
        sidebar_action_path_[pane].reset();
        target = std::clamp(target, 0, static_cast<int>(tab->files.visible_count()) - 1);
        if (shift) {
            tab->files.select_range(static_cast<std::size_t>(target));
        } else {
            tab->files.select_only(static_cast<std::size_t>(target));
        }
        ++file_reveal_tokens_[pane];
        update_pane_view(pane);
    }

    bool dispatch_command(int pane, const std::string &command,
                          bool range_selection = false, bool extended = false)
    {
        cancel_pending_inline_rename();
        auto *tab = active_tab(pane);
        if (!tab) return false;
        if (command == "navigation.back") history_back(pane);
        else if (command == "navigation.forward") history_forward(pane);
        else if (command == "navigation.up") go_up(pane);
        else if (command == "selection.up")
            move_focus(pane, std::max(0, tab->files.focus_row() - 1), range_selection);
        else if (command == "selection.down")
            move_focus(pane, tab->files.focus_row() + 1, range_selection);
        else if (command == "selection.home") move_focus(pane, 0, range_selection);
        else if (command == "selection.end")
            move_focus(pane, static_cast<int>(tab->files.visible_count()) - 1,
                       range_selection);
        else if (command == "selection.open") {
            if (tab->files.focus_row() >= 0) row_open(pane, tab->files.focus_row());
        } else if (command == "selection.open-folder-tab") {
            const int row = tab->files.focus_row();
            const auto *entry = row >= 0 ? tab->files.visible_entry(static_cast<std::size_t>(row)) : nullptr;
            if (entry && entry->directory) new_tab(pane, entry->path);
        } else if (command == "selection.all") {
            sidebar_action_path_[pane].reset();
            tab->files.select_all();
            update_pane_view(pane);
        } else if (command == "file.context") {
            if (tab->files.focus_row() >= 0) {
                row_context(pane, tab->files.focus_row(), extended);
            }
        } else if (command == "file.refresh") refresh(pane);
        else if (command == "sidebar.files") set_sidebar_mode(pane, "tree");
        else if (command == "sidebar.bookmarks") set_sidebar_mode(pane, "bookmarks");
        else if (command == "bookmark.add") add_current_bookmark(pane);
        else if (command == "tab.new") new_tab(pane);
        else if (command == "tab.close")
            close_tab(pane, static_cast<int>(panes_[pane].active_index()));
        else if (command == "file.undo" || command == "file.redo"
                 || command == "file.copy" || command == "file.cut"
                 || command == "file.paste" || command == "file.delete"
                 || command == "file.new-folder" || command == "file.new-file"
                 || command == "file.rename" || command == "file.bulk-rename"
                 || command == "file.search" || command == "file.grep"
                 || command == "file.properties" || command == "file.reveal") {
            perform_action(pane, command);
        }
        else return false;
        return true;
    }

    void handle_mouse_gesture(int pane, std::string gesture)
    {
        if (!valid_pane(pane)) return;
        if (const auto found = settings_.mouse_gestures.find(gesture);
            found != settings_.mouse_gestures.end() && !found->second.empty()) {
            dispatch_command(pane, found->second);
        } else if (const auto macro = macro_gesture_lookup_.find(gesture); macro != macro_gesture_lookup_.end()) {
            active_pane_ = pane;
            execute_macro(static_cast<int>(macro->second));
        }
    }

    bool handle_key(int pane, const std::string &key, bool control, bool shift, bool alt)
    {
        cancel_pending_inline_rename();
        if (valid_pane(pane)) last_pointer_click_identity_[pane].clear();
        if (inline_rename_pane_ == pane) return false;
        auto *tab = active_tab(pane);
        if (!tab) {
            return false;
        }
        const auto stable_key = stable_key_name(key);
        if (stable_key == "Escape" && navigation_pending_tabs_[pane]) {
            ++navigation_generations_[pane];
            navigation_pending_tabs_[pane] = 0;
            if (navigation_workers_[pane]) navigation_workers_[pane]->cancel();
            update_pane_view(pane);
            return true;
        }
        std::optional<std::string> command;
        if (!stable_key.empty()) {
            command = key_bindings_.command_for({stable_key, control, shift, alt});
            if (!command && shift) {
                auto without_range_shift = key_bindings_.command_for(
                    {stable_key, control, false, alt});
                if (without_range_shift && without_range_shift->starts_with("selection.")) {
                    command = std::move(without_range_shift);
                }
            }
        }
        if (command) {
            return dispatch_command(pane, *command, shift, shift);
        }
        if (!stable_key.empty()) {
            const auto shortcut = format_key_stroke(
                KeyStroke{stable_key, control, shift, alt});
            if (const auto macro = macro_shortcut_lookup_.find(shortcut);
                macro != macro_shortcut_lookup_.end()) {
                execute_macro(static_cast<int>(macro->second));
                return true;
            }
        }
        if (stable_key == "Menu") {
            if (tab->files.focus_row() >= 0) row_context(pane, tab->files.focus_row(), false);
            return true;
        }
        const bool printable = !key.empty()
            && (stable_key.size() == 1 || stable_key == "Space"
                || (stable_key.empty() && static_cast<unsigned char>(key.front()) >= 0xC2
                    && !(key.size() == 3 && static_cast<unsigned char>(key[0]) == 0xEE)
                    && !(key.size() == 3 && static_cast<unsigned char>(key[0]) == 0xEF
                         && static_cast<unsigned char>(key[1]) <= 0xA3)));
        if (!control && !alt && printable) {
            const auto now = Clock::now();
            auto &prefix = type_prefix_[pane];
            if (now - type_time_[pane] > std::chrono::milliseconds(900)) prefix.clear();
            const bool cycle = prefix.empty() || prefix == key;
            prefix = cycle ? key : prefix + key;
            type_time_[pane] = now;
            const auto next = static_cast<std::size_t>(std::max(0, tab->files.focus_row() + 1));
            int row = tab->files.find_prefix(prefix, cycle ? next : std::max(0, tab->files.focus_row()));
            if (row < 0 && prefix != key) { prefix = key; row = tab->files.find_prefix(prefix, next); }
            if (row >= 0) move_focus(pane, row, false);
            return true;
        }
        return false;
    }

    void finish_tab_detach(std::uint64_t tab_id)
    {
        const auto location = locate_tab(tab_id);
        if (!location) return;
        const auto [pane, index] = *location;
        const auto directory = panes_[pane].tabs()[index].directory;
        if (!panes_[pane].detach_tab(index)) return;
        if (panes_[pane].tabs().empty()) {
            if (settings_.pane_count == 1) {
                slint::quit_event_loop();
                return;
            }
            auto replacement = platform::home_directory();
#if defined(_WIN32)
            if (path::equivalent_lexical(replacement, directory))
                replacement = path::from_utf8("shell:MyComputerFolder");
#endif
            panes_[pane].new_tab(replacement);
        }
        update_pane_view(pane);
        resume_active_tab(pane);
        push_shell_state();
    }

    void new_tab(int pane, std::filesystem::path directory = {})
    {
        if (!valid_pane(pane)) return;
        if (!finish_inline_rename(pane)) return;
        if (directory.empty()) directory = active_tab(pane) ? active_tab(pane)->directory : platform::home_directory();
        // Explicit new-tab actions must remain usable with folder reuse on.
        // Navigation and targeted opens still reuse existing folder tabs.
        if (panes_[pane].full()) {
            show_toast(i18n_.text("tab.limit"));
            return;
        }
        panes_[pane].new_tab(directory);
        update_pane_view(pane);
        scan_active_tab(pane);
    }

    void close_tab(int pane, int tab)
    {
        if (!valid_pane(pane) || tab < 0) return;
        if (!finish_inline_rename(pane)) return;
        if (!panes_[pane].close_tab(static_cast<std::size_t>(tab))) {
            return;
        }
        update_pane_view(pane);
        resume_active_tab(pane);
    }

    void activate_tab(int pane, int tab)
    {
        if (!valid_pane(pane) || tab < 0) return;
        if (!finish_inline_rename(pane)
            || !panes_[pane].activate(static_cast<std::size_t>(tab))) {
            return;
        }
        active_pane_ = pane;
        update_pane_view(pane);
        resume_active_tab(pane);
        push_shell_state();
        if (const auto *active = active_tab(pane)) {
            emit_script_event(script::EventKind::ActiveTabChanged,
                static_cast<script::ObjectId>(pane + 1), active->id);
        }
    }

    void resume_active_tab(int pane)
    {
        const auto *tab = active_tab(pane);
        if (!tab) return;
        if (tab->search_mode && !tab->loading) {
            scanners_[pane].cancel();
            cancel_directory_sizes(pane);
            stop_directory_watch(pane, directory_size_column_visible());
            return;
        }
        scan_active_tab(pane, !tab->search_mode);
    }

    void move_tab(int pane, int from, int to)
    {
        if (!valid_pane(pane) || from < 0 || to < 0
            || !panes_[pane].move_tab(static_cast<std::size_t>(from),
                                      static_cast<std::size_t>(to))) {
            return;
        }
        update_pane_view(pane);
        push_shell_state();
    }

    void set_tab_pinned(int pane, int tab, bool pinned)
    {
        if (!valid_pane(pane) || tab < 0
            || static_cast<std::size_t>(tab) >= panes_[pane].tabs().size()) {
            return;
        }
        if (panes_[pane].tabs()[static_cast<std::size_t>(tab)].pinned != pinned) {
            panes_[pane].toggle_pin(static_cast<std::size_t>(tab));
        }
        update_pane_view(pane);
        push_shell_state();
    }

    void show_tab_color_dialog(int pane, int tab)
    {
        if (!valid_pane(pane) || tab < 0
            || static_cast<std::size_t>(tab) >= panes_[pane].tabs().size()) {
            return;
        }
        dialog_tab_index_ = tab;
        show_dialog("tab-color", pane, i18n_.text("tab.color_title"),
                    i18n_.text("tab.color_help"),
                    panes_[pane].tabs()[static_cast<std::size_t>(tab)].color, true);
    }

    static const std::array<std::string_view, 27> configurable_commands()
    {
        return {"navigation.back", "navigation.forward", "navigation.up",
                "selection.up", "selection.down", "selection.home", "selection.end",
                "selection.open", "selection.open-folder-tab", "selection.all", "file.context", "file.copy",
                "file.cut", "file.paste", "file.delete", "file.rename", "file.refresh",
                "file.search", "file.grep", "file.bulk-rename", "sidebar.files",
                "sidebar.bookmarks", "bookmark.add",
                "tab.new", "tab.close", "file.undo", "file.redo"};
    }

    std::string draft_shortcut(const Settings &draft, std::string_view command) const
    {
        if (const auto found = draft.key_bindings.find(std::string(command));
            found != draft.key_bindings.end()) {
            return found->second;
        }
        const KeyBindings defaults;
        if (const auto binding = defaults.binding_for(command)) {
            return format_key_stroke(*binding);
        }
        return {};
    }

    void rebuild_settings_rows()
    {
        std::vector<SettingRow> rows;
        if (!settings_draft_) {
            settings_category_counts_.clear();
            settings_rows_model_->set_vector(std::move(rows));
            return;
        }
        auto &draft = *settings_draft_;
        SettingRow library_help{};
        library_help.id = "icon-library-help";
        library_help.label = i18n_.text("settings.category.icons");
        library_help.value = i18n_.text("icons.optional_help");
        library_help.kind = "help";
        library_help.category = "icons";
        rows.push_back(std::move(library_help));
        for (int index = 0; index < 2; ++index) {
            const bool installed = index == 0 ? ensure_material_icons() : ensure_openmoji_icons();
            const bool active = icon_download_active_ == index;
            SettingRow library{};
            library.id = index == 0 ? "download-material-icons" : "download-openmoji";
            library.label = index == 0 ? "Material Icon Theme 5.39.0" : "OpenMoji 17.0.0";
            library.description = i18n_.text(icon_download_status_[index].empty()
                ? (index == 0 ? "icons.material_details" : "icons.openmoji_details") : icon_download_status_[index]);
            library.value_label = i18n_.text(active ? "icons.cancel_download"
                : installed ? "icons.installed" : "icons.download");
            library.kind = "action";
            library.disabled = installed || (icon_download_active_ >= 0 && !active)
                || (active && icon_download_status_[index] == "icons.cancelling");
            library.category = "icons";
            rows.push_back(std::move(library));
        }
        auto add_choice = [&](std::string id, std::string label, std::string value,
                              std::vector<std::string> choices,
                              std::string category) {
            SettingRow row{};
            row.id = std::move(id);
            row.label = std::move(label);
            if (row.id == "name-sort-mode") row.description = i18n_.text("settings.name_sort_help");
            if (row.id == "new-item-position") row.description = i18n_.text("settings.new_item_position_help");
            row.value = value;
            row.value_label = i18n_.text("settings.value." + value);
            row.kind = "choice";
            row.category = std::move(category);
            std::vector<slint::SharedString> option_labels;
            std::vector<slint::SharedString> option_values;
            option_labels.reserve(choices.size());
            option_values.reserve(choices.size());
            for (std::size_t index = 0; index < choices.size(); ++index) {
                if (choices[index] == value) row.selected_index = static_cast<int>(index);
                option_labels.emplace_back(i18n_.text("settings.value." + choices[index]));
                option_values.emplace_back(choices[index]);
            }
            row.options = std::make_shared<slint::VectorModel<slint::SharedString>>(
                std::move(option_labels));
            row.option_values = std::make_shared<slint::VectorModel<slint::SharedString>>(
                std::move(option_values));
            rows.push_back(std::move(row));
        };
        add_choice("theme", i18n_.text("settings.theme"), draft.theme,
                   {"light", "dark", "ocean"}, "appearance");
        add_choice("language", i18n_.text("settings.language"), draft.language,
                   {"ja", "en"}, "general");
        add_choice("name-sort-mode", i18n_.text("settings.name_sort_mode"), draft.name_sort_mode,
                   {"text", "natural"}, "general");
        add_choice("new-item-position", i18n_.text("settings.new_item_position"), draft.new_item_position,
                   {"sorted", "bottom"}, "general");
        add_choice("density", i18n_.text("settings.density"), draft.density,
                   {"compact", "standard", "relaxed"}, "appearance");
        add_choice("renderer", i18n_.text("settings.renderer"),
                   draft.renderer, {"auto", "gpu", "software"}, "general");
        add_choice("tab-overflow", i18n_.text("settings.tab_overflow"),
                   draft.tab_overflow_mode, {"wrap", "slide"}, "tabs");
        add_choice("tab-width", i18n_.text("settings.tab_width"),
                   draft.tab_width_mode, {"fixed", "content"}, "tabs");

        for (const auto &[id, key, enabled] : std::array{
                 std::tuple{"reverse-tab-buttons", "settings.reverse_tab_buttons", draft.reverse_tab_buttons},
                 std::tuple{"hide-tab-pin", "settings.hide_tab_pin", draft.hide_tab_pin}}) {
            SettingRow row{};
            row.id = id;
            row.label = i18n_.text(key);
            if (row.id == "hide-tab-pin") row.description = i18n_.text("settings.hide_tab_pin_help");
            row.value = enabled ? "true" : "false";
            row.value_label = i18n_.text(enabled ? "settings.value.true" : "settings.value.false");
            row.kind = "bool";
            row.category = "tabs";
            rows.push_back(std::move(row));
        }

        SettingRow duplicate_tabs{};
        duplicate_tabs.id = "prevent-duplicate-tabs";
        duplicate_tabs.label = i18n_.text("settings.prevent_duplicate_tabs");
        duplicate_tabs.description = i18n_.text("settings.prevent_duplicate_tabs_help");
        duplicate_tabs.value = draft.prevent_duplicate_tabs ? "true" : "false";
        duplicate_tabs.value_label = i18n_.text("settings.value." +
            std::string(draft.prevent_duplicate_tabs ? "true" : "false"));
        duplicate_tabs.next_value = draft.prevent_duplicate_tabs ? "false" : "true";
        duplicate_tabs.kind = "bool";
        duplicate_tabs.category = "tabs";
        rows.push_back(std::move(duplicate_tabs));

        SettingRow address_reset{};
        address_reset.id = "reset-address-on-blur";
        address_reset.label = i18n_.text("settings.reset_address_on_blur");
        address_reset.description = i18n_.text("settings.reset_address_on_blur_help");
        address_reset.value = draft.reset_address_on_blur ? "true" : "false";
        address_reset.value_label = i18n_.text(draft.reset_address_on_blur
            ? "settings.value.true" : "settings.value.false");
        address_reset.kind = "bool";
        address_reset.category = "general";
        rows.push_back(std::move(address_reset));

        SettingRow hidden_files{};
        hidden_files.id = "show-hidden-files";
        hidden_files.label = i18n_.text("folder_options.hidden");
        hidden_files.description = i18n_.text("settings.show_hidden_files_help");
        hidden_files.value = draft.show_hidden_files ? "true" : "false";
        hidden_files.value_label = i18n_.text(draft.show_hidden_files
            ? "settings.value.true" : "settings.value.false");
        hidden_files.kind = "bool";
        hidden_files.category = "general";
        rows.push_back(std::move(hidden_files));

        const auto add_size_options = [&](const std::string &location, const FolderSizeOptions &options) {
            const auto key = "settings.folder_size_" + location;
            add_choice("folder-size-" + location + "-delay", i18n_.text(key + "_delay"),
                       "delay" + std::to_string(options.delay_ms), {"delay0", "delay300", "delay1200"}, "general");
            add_choice("folder-size-" + location + "-speed", i18n_.text(key + "_speed"),
                       options.speed, {"low", "standard", "fast"}, "general");
        };
        add_size_options("local", draft.local_folder_sizes);
        add_size_options("network", draft.network_folder_sizes);

        SettingRow editor{};
        editor.id = "editor-command";
        editor.label = i18n_.text("settings.editor_command");
        editor.description = i18n_.text("settings.editor_command_help");
        editor.value = draft.editor_command;
        editor.kind = "text";
        editor.category = "integration";
        rows.push_back(std::move(editor));

        SettingRow python_runtime{};
        python_runtime.id = "python-runtime";
        python_runtime.label = i18n_.text("settings.python_runtime");
        python_runtime.description = i18n_.text("settings.python_runtime_help");
        python_runtime.value = draft.python_runtime;
        python_runtime.kind = "text";
        python_runtime.category = "integration";
        rows.push_back(std::move(python_runtime));

        SettingRow font{};
        font.id = "font-size";
        font.label = i18n_.text("settings.font_size");
        font.value = std::to_string(static_cast<int>(std::max(13.0f, draft.font_size)));
        font.kind = "number";
        font.category = "appearance";
        rows.push_back(std::move(font));

        auto add_percentage = [&](const char *id, const char *label, const char *help,
                                  int value, int minimum, int maximum, const char *category) {
            SettingRow row{};
            row.id = id;
            row.label = i18n_.text(label);
            row.description = i18n_.text(help);
            row.value = std::to_string(value);
            row.minimum = minimum;
            row.maximum = maximum;
            row.kind = "percentage";
            row.category = category;
            rows.push_back(std::move(row));
        };
        add_percentage("ghost-opacity", "settings.ghost_opacity", "settings.ghost_opacity_help",
                       draft.ghost_opacity, 0, 100, "appearance");
#if defined(_WIN32)
        add_percentage("scroll-speed", "settings.scroll_speed", "settings.scroll_speed_help",
                       draft.scroll_speed, 25, 400, "general");
#endif

        add_choice("pane-count", i18n_.text("settings.pane_count"),
                   std::to_string(draft.pane_count), {"1", "2", "3", "4"}, "general");

        SettingRow system_theme{};
        system_theme.id = "follow-system";
        system_theme.label = i18n_.text("settings.follow_system");
        system_theme.value = draft.follow_system_theme ? "true" : "false";
        system_theme.value_label = i18n_.text("settings.value." +
            std::string(draft.follow_system_theme ? "true" : "false"));
        system_theme.next_value = draft.follow_system_theme ? "false" : "true";
        system_theme.kind = "bool";
        system_theme.category = "appearance";
        rows.push_back(std::move(system_theme));

        SettingRow remember_size{};
        remember_size.id = "remember-window-size";
        remember_size.label = i18n_.text("settings.remember_window_size");
        remember_size.value = draft.remember_window_size ? "true" : "false";
        remember_size.value_label = i18n_.text("settings.value." +
            std::string(draft.remember_window_size ? "true" : "false"));
        remember_size.next_value = draft.remember_window_size ? "false" : "true";
        remember_size.kind = "bool";
        remember_size.category = "general";
        rows.push_back(std::move(remember_size));

        SettingRow remember_position{};
        remember_position.id = "remember-window-position";
        remember_position.label = i18n_.text("settings.remember_window_position");
        remember_position.value = draft.remember_window_position ? "true" : "false";
        remember_position.value_label = i18n_.text("settings.value." +
            std::string(draft.remember_window_position ? "true" : "false"));
        remember_position.next_value = draft.remember_window_position ? "false" : "true";
        remember_position.kind = "bool";
        remember_position.category = "general";
        rows.push_back(std::move(remember_position));

#if defined(_WIN32)
        const bool is_default = default_filer_status_->load(std::memory_order_acquire);
#else
        const bool is_default = platform::is_default_filer();
#endif
        SettingRow default_status{};
        default_status.id = "program-default-status";
        default_status.label = i18n_.text("settings.default_filer");
        default_status.value = i18n_.format(
            is_default ? "settings.default_filer_is" : "settings.default_filer_is_not",
            {"pbFiler"});
#if defined(__APPLE__)
        if (is_default && (finder_bridge_status_.state != platform::FinderBridgeState::Ready
                           || !finder_bridge_status_.error.empty()))
            default_status.value = i18n_.text("settings.finder_bridge_association_only");
#endif
        default_status.kind = "info";
        default_status.category = "program";
        rows.push_back(std::move(default_status));

        SettingRow default_toggle{};
        default_toggle.id = "program-toggle-default";
        default_toggle.label = i18n_.text("settings.default_filer_toggle_label");
        default_toggle.value_label = i18n_.text(is_default
            ? "settings.unset_default_filer" : "settings.set_default_filer");
#if defined(__APPLE__)
        SettingRow integration{};
        integration.id = "program-finder-integration-status";
        integration.label = i18n_.text("settings.finder_bridge_label");
        const char *integration_state = "disabled";
        if (is_default) {
            switch (finder_bridge_status_.state) {
            case platform::FinderBridgeState::Ready: integration_state = "ready"; break;
            case platform::FinderBridgeState::AccessibilityRequired: integration_state = "permission"; break;
            case platform::FinderBridgeState::Error: integration_state = "error"; break;
            default: integration_state = "starting"; break;
            }
        }
        integration.value = i18n_.text(std::string("settings.finder_bridge_") + integration_state);
        if (finder_bridge_status_.state == platform::FinderBridgeState::Error)
            integration.value = i18n_.format("settings.finder_bridge_error", {finder_bridge_status_.error});
        else if (!finder_bridge_status_.error.empty())
            integration.value = i18n_.format("settings.finder_bridge_warning", {finder_bridge_status_.error});
        integration.kind = "info"; integration.category = "program";
        rows.push_back(std::move(integration));
        if (is_default && finder_bridge_status_.state != platform::FinderBridgeState::Ready) {
            SettingRow permission{};
            permission.id = "program-finder-accessibility";
            permission.label = i18n_.text("settings.finder_bridge_label");
            permission.value_label = i18n_.text("settings.finder_bridge_allow");
            permission.kind = "action"; permission.category = "program";
            rows.push_back(std::move(permission));
        }
        SettingRow default_help{};
        default_help.id = "program-default-help";
        default_help.label = i18n_.text("settings.default_filer");
        default_help.value = i18n_.text("settings.default_filer_mac_help");
        default_help.kind = "help";
        default_help.category = "program";
        rows.push_back(std::move(default_help));
        if (default_filer_change_pending_)
            default_toggle.value_label = i18n_.text("settings.default_filer_changing");
#endif
        default_toggle.disabled = default_filer_change_pending_;
        default_toggle.kind = "action";
        default_toggle.category = "program";
        rows.push_back(std::move(default_toggle));

        SettingRow single_instance{};
        single_instance.id = "single-instance";
        single_instance.label = i18n_.text("settings.single_instance");
        single_instance.value = draft.single_instance ? "true" : "false";
        single_instance.value_label = i18n_.text("settings.value." +
            std::string(draft.single_instance ? "true" : "false"));
        single_instance.next_value = draft.single_instance ? "false" : "true";
        single_instance.kind = "bool";
        single_instance.category = "program";
        rows.push_back(std::move(single_instance));

        SettingRow splash_screen{};
        splash_screen.id = "show-splash-screen";
        splash_screen.label = i18n_.text("settings.show_splash_screen");
        splash_screen.description = i18n_.text("settings.show_splash_screen_help");
        splash_screen.value = draft.show_splash_screen ? "true" : "false";
        splash_screen.value_label = i18n_.text("settings.value." +
            std::string(draft.show_splash_screen ? "true" : "false"));
        splash_screen.next_value = draft.show_splash_screen ? "false" : "true";
        splash_screen.kind = "bool";
        splash_screen.category = "program";
        rows.push_back(std::move(splash_screen));

        SettingRow update_check{};
        update_check.id = "check-updates-on-startup";
        update_check.label = i18n_.text("settings.check_updates_on_startup");
        update_check.value = draft.check_updates_on_startup ? "true" : "false";
        update_check.value_label = i18n_.text("settings.value." +
            std::string(draft.check_updates_on_startup ? "true" : "false"));
        update_check.next_value = draft.check_updates_on_startup ? "false" : "true";
        update_check.kind = "bool";
        update_check.category = "program";
        rows.push_back(std::move(update_check));

        add_choice("startup-folder-mode", i18n_.text("settings.startup_folder_mode"),
                   draft.startup_folder_mode, {"last_closed", "fixed_folder"}, "program");

        SettingRow startup_folder_path{};
        startup_folder_path.id = "startup-folder-path";
        startup_folder_path.label = i18n_.text("settings.startup_folder_path");
        startup_folder_path.description = i18n_.text("settings.startup_folder_path_help");
        startup_folder_path.value = draft.startup_folder_path;
        startup_folder_path.kind = "text";
        startup_folder_path.category = "program";
        rows.push_back(std::move(startup_folder_path));

        add_choice("startup-tab-mode", i18n_.text("settings.startup_tab_mode"),
                   draft.startup_tab_mode,
                   {"none", "locked", "last_split", "fixed_split"}, "program");

        add_choice("startup-sidebar-mode", i18n_.text("settings.startup_sidebar_mode"),
                   draft.startup_sidebar_mode, {"remember", "show", "hide"}, "program");

        for (const auto command : configurable_commands()) {
            SettingRow row{};
            row.id = "key:" + std::string(command);
            row.label = i18n_.text("command." + std::string(command));
            row.description = i18n_.text("settings.keys_heading");
            row.value = draft_shortcut(draft, command);
            row.value_label = i18n_.text("settings.key_disabled");
            row.kind = "key";
            row.category = "shortcuts";
            rows.push_back(std::move(row));
        }
        for (const auto gesture : {"down", "left", "right", "up"}) {
            SettingRow row{};
            row.id = "gesture:" + std::string(gesture);
            row.label = i18n_.text("settings.gesture." + std::string(gesture));
            row.description = i18n_.text("settings.gestures_heading");
            if (const auto found = draft.mouse_gestures.find(gesture);
                found != draft.mouse_gestures.end()) {
                row.value = found->second;
            }
            row.kind = "choice";
            std::vector<slint::SharedString> labels{
                slint::SharedString(i18n_.text("settings.key_disabled"))};
            std::vector<slint::SharedString> values{slint::SharedString{}};
            row.selected_index = 0;
            int option_index = 1;
            for (const auto command : configurable_commands()) {
                labels.emplace_back(i18n_.text(
                    "command." + std::string(command)));
                values.emplace_back(command);
                if (std::string(row.value) == command) {
                    row.selected_index = option_index;
                }
                ++option_index;
            }
            row.options = std::make_shared<
                slint::VectorModel<slint::SharedString>>(std::move(labels));
            row.option_values = std::make_shared<
                slint::VectorModel<slint::SharedString>>(std::move(values));
            row.category = "shortcuts";
            rows.push_back(std::move(row));
        }
        std::unordered_map<std::string, int> category_indices;
        for (auto &row : rows) {
            row.category_index = category_indices[std::string(row.category)]++;
        }
        settings_category_counts_ = std::move(category_indices);
        settings_rows_model_->set_vector(std::move(rows));
    }

    void apply_folder_options()
    {
        if (!folder_options_draft_) return;
        settings_.show_hidden_files = (*folder_options_draft_)[0];
        if (settings_draft_) settings_draft_->show_hidden_files = settings_.show_hidden_files;
        settings_.show_file_extensions = (*folder_options_draft_)[1];
        settings_.folders_first = (*folder_options_draft_)[2];
        for (auto &pane : panes_) for (auto &tab : pane.tabs())
            tab.files.set_display_options(settings_.show_hidden_files, settings_.folders_first);
        ++folder_options_revision_;
        // Recreate virtual-list anchors when an option reduces row count.
        for (int pane = 0; pane < settings_.pane_count; ++pane) {
            row_models_[pane] = make_file_row_model(pane);
            update_pane_view(pane);
        }
        save_settings();
        push_shell_state();
    }

    void close_folder_options(bool accepted)
    {
        if (accepted) apply_folder_options();
        folder_options_draft_.reset();
        push_shell_state();
    }

    void publish_marquee_selection(int pane)
    {
        const auto *tab = active_tab(pane);
        if (!tab) return;
        update_pane_view(pane);
        push_shell_state();
        emit_script_event(script::EventKind::SelectionChanged,
            static_cast<script::ObjectId>(pane + 1), tab->id,
            {{"count", static_cast<std::int64_t>(tab->files.selected_count())}});
    }

    void check_file_manager_ui()
    {
        const auto check = [](bool ok, const char *message) {
            if (!ok) throw std::runtime_error(message);
        };
        check(std::getenv("PBFILER_DATA_DIR") != nullptr, "QA requires an isolated profile");
        if (++qa_ticks_ >= 300)
            throw std::runtime_error("UI operation timed out at step " + std::to_string(qa_step_));
        auto *tab = active_tab(0);
        if (!tab || tab->loading) return;
        auto &bridge = (*app_)->global<AppBridge>();
        if (qa_step_ == 0 || qa_step_ == 71) {
            const int row = visible_row_for_path(*tab, options_.initial_path / "visible.txt");
            check(row >= 0, "rename fixture missing");
            begin_inline_rename(0, row);
            const auto token = inline_rename_token_;
            bridge.invoke_rename_edited(0, token, "folder");
            check(bridge.invoke_rename_submit(0, token, "folder"), "failed rename kept the editor armed");
            bridge.invoke_rename_submit(0, token, "folder"); // focus loss before the event loop shows the error
            check(file_errors_.size() == 1, "one rename queued more than one error");
            qa_step_ = qa_step_ == 0 ? 70 : 72;
        } else if (qa_step_ == 70 || qa_step_ == 72) {
            auto &window = (*dialog_window_)->window();
            check(dialog_visible_ && window.is_visible() && dialog_kind_ == "file-error", "missing rename error dialog");
            if (qa_step_ == 70) {
                const auto size = window.size();
                const slint::LogicalPosition close_button({size.width / window.scale_factor() - 60,
                                                          size.height / window.scale_factor() - 33});
                window.dispatch_pointer_press_event(close_button, slint::PointerEventButton::Left);
                window.dispatch_pointer_release_event(close_button, slint::PointerEventButton::Left);
            } else {
                window.dispatch_close_requested_event();
            }
            check(!dialog_visible_ && !window.is_visible(), "rename error did not close");
            bridge.invoke_rename_submit(0, inline_rename_token_, "folder"); // stale focus callback
            check(file_errors_.empty() && inline_rename_pane_ == -1, "dismissed rename attempted another operation");
            ++qa_step_;
        } else if (qa_step_ == 73) {
            check(!dialog_visible_ && !(*dialog_window_)->window().is_visible(), "dismissed dialog reopened");
            std::fprintf(stdout, "Rename error stayed closed after Close and window close\n");
            check(tab->files.all_entries().size() == 4, "initial folder scan lost fixture entries");
            check(tab->files.visible_count() == 4, "initial show-hidden state is incorrect");
            for (std::size_t row = 0; row < tab->files.visible_count(); ++row)
                if (tab->files.visible_entry(row)->hidden) { tab->files.select_only(row); break; }
            bridge.invoke_action(0, "app.settings");
            bool found = false;
            int size_choices = 0;
            for (std::size_t i = 0; i < settings_rows_model_->row_count(); ++i) {
                const auto row = settings_rows_model_->row_data(i);
                if (row && row->id == "show-hidden-files") found = row->kind == "bool";
                if (row && std::string_view(row->id).starts_with("folder-size-")
                    && row->kind == "choice" && row->options->row_count() == 3) ++size_choices;
            }
            check(found, "settings is missing the hidden-files switch");
            check(size_choices == 4, "settings must expose separate local and network scan controls");
            bridge.invoke_setting_change("folder-size-local-delay", "delay0");
            bridge.invoke_setting_change("show-hidden-files", "false");
            bridge.invoke_settings_close(false);
            check(settings_.local_folder_sizes.delay_ms == 300 && settings_.show_hidden_files && tab->files.visible_count() == 4,
                  "Cancel applied the hidden-files draft");
            bridge.invoke_action(0, "app.settings");
            bridge.invoke_setting_change("show-hidden-files", "false");
            bridge.invoke_setting_change("folder-size-local-delay", "delay0");
            bridge.invoke_setting_change("folder-size-network-speed", "fast");
            bridge.invoke_settings_close(true);
            check(settings_.local_folder_sizes.delay_ms == 0 && settings_.network_folder_sizes.speed == "fast",
                  "scan controls did not apply");
            check(!settings_.show_hidden_files && tab->files.visible_count() == 2,
                  "OK did not hide files and folders");
            check(tab->files.selected_count() == 0, "hidden selections remained available for file operations");
            bridge.invoke_filter(0, "*.txt");
            check(tab->files.visible_count() == 1, "filter did not combine with hidden-files setting");
            bridge.invoke_filter(0, "");
            bridge.invoke_sort(0, 0);
#if defined(_WIN32)
            // The production command opens Explorer's external dialog. Keep
            // this isolated UI test hermetic and exercise that dialog in the
            // native Windows acceptance pass instead.
            bridge.invoke_action(0, "app.settings");
            bridge.invoke_setting_change("show-hidden-files", "true");
            bridge.invoke_settings_close(true);
#else
            bridge.invoke_action(0, "app.folder-options");
            bridge.invoke_folder_options_change("hidden", true);
            bridge.invoke_folder_options_close(true);
#endif
            check(settings_.show_hidden_files && tab->files.visible_count() == 4,
                  "folder-options dialog was not synchronized with settings");
            bridge.invoke_action(0, "app.settings");
            bridge.invoke_setting_change("show-hidden-files", "false");
            bridge.invoke_settings_close(true);
            const auto tab_count = panes_[0].tabs().size();
            bridge.invoke_tab_new(0);
            check(panes_[0].tabs().size() == tab_count + 1,
                  "new tab was not created");
            qa_step_ = 1;
        } else if (qa_step_ == 1) {
            check(tab->files.visible_count() == 2, "new tab ignored the hidden-files setting");
#if defined(__APPLE__)
            bool focused = false;
            for (float y = 100; y < 500 && !focused; y += 5) {
                for (float x = 260; x < 700 && !focused; x += 10) {
                    const auto hit = (*app_)->invoke_native_drop_hit(x, y);
                    if (!hit.valid || hit.pane != 0 || hit.bookmark || hit.row < 0) continue;
                    (*app_)->window().dispatch_pointer_press_event(slint::LogicalPosition({x, y}), slint::PointerEventButton::Left);
                    (*app_)->window().dispatch_pointer_release_event(slint::LogicalPosition({x, y}), slint::PointerEventButton::Left);
                    focused = true;
                }
            }
            check(focused, "could not focus a file row through pointer input");
            const slint::SharedString meta(slint::platform::key_codes::Meta);
            (*app_)->window().dispatch_key_press_event(meta);
            (*app_)->window().dispatch_key_press_event("a");
            (*app_)->window().dispatch_key_release_event("a");
            (*app_)->window().dispatch_key_release_event(meta);
            check(tab->files.selected_count() == 2, "Command+A did not select all visible files");
#endif
            bridge.invoke_tab_close(0,
                static_cast<int>(panes_[0].active_index()));
            tab = active_tab(0);
            check(tab != nullptr, "original tab was not restored after closing the QA tab");
            int folder_row = -1;
            for (std::size_t row = 0; row < tab->files.visible_count(); ++row) {
                if (tab->files.visible_entry(row)->name == "folder") {
                    folder_row = static_cast<int>(row);
                    break;
                }
            }
            check(folder_row >= 0, "folder fixture is missing before double-click navigation");
            tab->files.set_focus_row(folder_row);
            const auto original = tab->id;
            const auto count = panes_[0].tabs().size();
            check(bridge.invoke_key(0, "\r", true, false, false), "Ctrl+Enter was not handled");
            check(panes_[0].tabs().size() == count + 1 && active_tab(0)->id != original
                  && path::equivalent_lexical(active_tab(0)->directory, options_.initial_path / "folder"),
                  "Ctrl+Enter did not open the focused folder in a new tab");
            close_tab(0, static_cast<int>(panes_[0].active_index()));
            qa_step_ = 60;
        } else if (qa_step_ == 60 || qa_step_ == 62) {
            const bool control = qa_step_ == 60;
            const int folder_row = tab->files.focus_row();
            check(folder_row >= 0 && tab->files.visible_entry(folder_row)->directory, "lost original folder focus");
            const slint::SharedString folder_identity(tab->files.visible_entry(folder_row)->identity);
            bridge.invoke_file_pointer_active(0, folder_identity);
            bridge.invoke_row_click(0, folder_row, control, false, true, 320.0f, 220.0f, true);
            bridge.invoke_row_release(0, folder_row, control, false, true);
            bridge.invoke_file_pointer_active(0, "");
            bridge.invoke_file_pointer_active(0, folder_identity);
            bridge.invoke_row_click(0, folder_row, control, false, true, 320.0f, 220.0f, true);
            check(pointer_identity_[0].empty(),
                  "double-click navigation retained the old row pointer session");
            qa_step_ = control ? 61 : 2;
        } else if (qa_step_ == 61) {
            check(panes_[0].tabs().size() >= 2 && path::equivalent_lexical(tab->directory, options_.initial_path / "folder"),
                  "Ctrl+double-click did not open the folder");
            close_tab(0, static_cast<int>(panes_[0].active_index()));
            check(path::equivalent_lexical(active_tab(0)->directory, options_.initial_path),
                  "Ctrl+double-click replaced the source tab");
            qa_step_ = 62;
        } else if (qa_step_ == 2) {
            check(path::equivalent_lexical(tab->directory, options_.initial_path / "folder"), "folder navigation failed");
            check(tab->files.visible_count() > 0
                      && row_models_[0]->row_count() == tab->files.visible_count(),
                  "double-click navigation left the new folder list empty");
            bridge.invoke_back(0);
            qa_step_ = 3;
        } else if (qa_step_ == 3) {
            check(path::equivalent_lexical(tab->directory, options_.initial_path), "back navigation failed");
            check(tab->files.visible_count() == 2, "back navigation lost the hidden-files setting");
            bridge.invoke_set_pane_count(4);
            check(settings_.pane_count == 4, "four-pane layout failed");
            for (int pane = 0; pane < 4; ++pane)
                check(active_tab(pane) != nullptr, "pane has no tab");
            bridge.invoke_set_pane_count(1);
            check(!directory_size_column_visible(), "file size alone enabled recursive totals");
            bridge.invoke_action(0, "app.settings");
            bridge.invoke_setting_change("show-hidden-files", "true");
            bridge.invoke_setting_change("folder-size-local-delay", "delay300");
            bridge.invoke_settings_close(true);
            bridge.invoke_column_toggle(0, "size_all", true);
            qa_step_ = 40;
        } else if (qa_step_ >= 40 && qa_step_ <= 47) {
            const auto parent = options_.initial_path;
            const auto child = parent / "folder";
            const auto edited = child / "nested" / "original.txt";
            const auto size = [&](const char *name) -> std::optional<std::uintmax_t> {
                for (const auto &entry : tab->files.all_entries())
                    if (entry.name == name) return entry.directory_size;
                return {};
            };
            if (qa_step_ == 40) {
                if (size("folder") != 11 || size(".hidden-folder") != 0) return;
                // Creating the fixture can produce a delayed directory notification
                // on NTFS. Start the unchanged-navigation test after both totals
                // have been measured under uninterrupted observation.
                const auto dispatch = watch_states_[0].dispatch;
                if (!dispatch) return;
                {
                    std::lock_guard lock(dispatch->mutex);
                    for (const auto name : {"folder", ".hidden-folder"}) {
                        const auto found = dispatch->sizes.find(path::comparison_name(name));
                        if (found == dispatch->sizes.end() || !found->second.bytes) return;
                    }
                }
                navigate(0, child);
            } else if (qa_step_ == 41) {
                if (!path::equivalent_lexical(tab->directory, child)) return;
                bridge.invoke_back(0);
            } else if (qa_step_ == 42) {
                if (!path::equivalent_lexical(tab->directory, parent)) return;
                check(size("folder") == 11 && size(".hidden-folder") == 0
                      && directory_size_remaining_[0] == 0,
                      "return navigation did not restore watched totals before scheduling I/O");
                navigate(0, child);
            } else if (qa_step_ == 43) {
                if (!path::equivalent_lexical(tab->directory, child)) return;
                std::ofstream(edited, std::ios::app) << "abc";
            } else if (qa_step_ == 44) {
                const auto &history = parked_watches_[0];
                check(!history.empty(), "parent watch stopped while inside child");
                const auto dispatch = history.front().dispatch;
                {
                    std::lock_guard lock(dispatch->mutex);
                    if (dispatch->sizes.contains(path::comparison_name("folder"))) return;
                    check(dispatch->sizes.contains(path::comparison_name(".hidden-folder")),
                          "editing one subtree dropped an unchanged sibling");
                }
                bridge.invoke_back(0);
            } else if (qa_step_ == 45) {
                if (!path::equivalent_lexical(tab->directory, parent)) return;
                check(size(".hidden-folder") == 0 && !size("folder"),
                      "changed folder was restored or unchanged folder was rescanned");
            } else if (qa_step_ == 46) {
                if (size("folder") != 14) return;
                navigate(0, child);
            } else {
                if (!path::equivalent_lexical(tab->directory, child)) return;
                check(!parked_watches_[0].empty(), "missing watch for loss-of-coverage test");
                parked_watches_[0].front().watcher->cancel();
                std::filesystem::resize_file(edited, 11);
                bridge.invoke_back(0);
            }
            ++qa_step_;
        } else if (qa_step_ == 48) {
            if (!path::equivalent_lexical(tab->directory, options_.initial_path)) return;
            check(std::none_of(tab->files.all_entries().begin(), tab->files.all_entries().end(),
                    [](const auto &entry) { return entry.directory && entry.directory_size.has_value(); }), "lost watch reused stale totals");
            bridge.invoke_action(0, "app.settings");
            bridge.invoke_setting_change("show-hidden-files", "false");
            bridge.invoke_setting_change("folder-size-local-delay", "delay0");
            bridge.invoke_settings_close(true);
            qa_step_ = 4;
        } else if (qa_step_ == 4 || qa_step_ == 5 || qa_step_ == 6) {
            const auto expected = qa_step_ == 4 ? 11u : 28u;
            int folder_row = -1;
            for (std::size_t row = 0; row < tab->files.visible_count(); ++row) {
                const auto *entry = tab->files.visible_entry(row);
                if (entry->name == "folder" && entry->directory_size == expected)
                    folder_row = static_cast<int>(row);
            }
            if (folder_row < 0) return;
            const auto item = row_models_[0]->row_data(static_cast<std::size_t>(folder_row));
            check(item && item->size.empty() && std::string(item->size_all) == std::to_string(expected) + " B",
                  "asynchronous folder total was not reflected in the actual UI model");
            if (qa_step_ == 4) {
                tab->files.select_only(static_cast<std::size_t>(folder_row));
                bridge.invoke_sort(0, 4);
                check(tab->files.sort_column() == SortColumn::SizeAll,
                      "Size header did not sort folder totals");
                bridge.invoke_filter(0, "folder");
                std::ofstream changed(options_.initial_path / "folder/nested/added.txt");
                changed << "12345678901234567";
                qa_step_ = 5;
            } else if (qa_step_ == 5) {
                check(tab->files.visible_count() == 1 && tab->files.selected_count() == 1,
                      "nested folder-size notification changed selection or filter");
                bridge.invoke_column_toggle(0, "size_all", false);
                check(!directory_size_column_visible() && directory_size_remaining_[0] == 0,
                      "disabling folder totals left background work scheduled");
                bridge.invoke_column_toggle(0, "size_all", true);
                qa_step_ = 6;
            } else {
                bridge.invoke_filter(0, "");
                check(tab->files.visible_count() >= 2,
                      "QA fixture did not expose rows for network interaction checks");

                // Network scans publish rows before the scan is complete.
                // A visible, selected row must remain renameable while that
                // background scan is still marked as loading.
                tab->files.select_only(0);
                const auto rename_target = tab->files.visible_entry(0)->path;
                tab->loading = true;
                begin_inline_rename(0, 0);
                check(inline_rename_pane_ == 0
                          && path::equivalent_lexical(inline_rename_path_, rename_target),
                      "a streamed row could not enter inline rename while loading");
                tab->loading = false;
                cancel_inline_rename(0);

                // A streamed batch/final sort may arrive while a row owns the
                // pointer. Refreshing the lazy model at that point destroys
                // the Slint delegate and cancels the pending native drag.
                const auto rows_before_drag = row_models_[0]->row_count();
                tab->files.set_sort(SortColumn::Name, true);
                update_pane_view(0);
                const auto pressed_identity = tab->files.visible_entry(1)->identity;
                bridge.invoke_file_pointer_active(0, slint::SharedString(pressed_identity));
                bridge.invoke_row_click(0, 1, false, false, false, 0, 0, false);
                FileEntry streamed;
                streamed.name = "aaa-network-drag-fixture.txt";
                streamed.path = options_.initial_path / streamed.name;
                tab->files.append_entries({streamed});
                tab->files.finalize_entries();
                update_pane_view(0);
                check(row_models_[0]->row_count() == rows_before_drag,
                      "a streamed model refresh replaced the pointer-owning row");
                const int moved = pressed_file_row(0, 1);
                check(moved > 1 && tab->files.visible_entry(moved)->identity == pressed_identity,
                      "a streamed re-sort redirected the press to a different item");
                bridge.invoke_file_pointer_active(0, "");
                check(pointer_press_row_[0] == -1 && last_pointer_click_identity_[0].empty(),
                      "cancelled press retained the click or double-click target");
                check(row_models_[0]->row_count() == tab->files.visible_count(),
                      "the deferred streamed model refresh was not published");

                std::fprintf(stdout, "Controller UI settings, hidden items, selection, filters, sorting, tabs, navigation, layouts, asynchronous folder totals and nested live updates passed\n");
                qa_timer_.stop();
                slint::quit_event_loop();
            }
        }
    }

    void show_settings()
    {
        settings_draft_ = settings_;
        settings_title_ = i18n_.text("settings.title");
        settings_visible_ = true;
        rebuild_settings_rows();
        push_shell_state();
    }

    void change_setting(const std::string &id, const std::string &value)
    {
        if (!settings_draft_) return;
#if defined(__APPLE__)
        if (id == "program-finder-accessibility") {
            finder_bridge_requested_.reset();
            synchronize_finder_integration();
            platform::show_finder_bridge_accessibility_settings(user_directory_);
            return;
        }
#endif
        if (id == "download-material-icons" || id == "download-openmoji") {
            download_icon_library(id == "download-material-icons" ? 0 : 1);
            return;
        }
        if (id == "program-toggle-default") {
            if (default_filer_change_pending_) return;
#if defined(_WIN32)
            const bool enable = !default_filer_status_->load(std::memory_order_acquire);
            default_filer_status_generation_->fetch_add(1, std::memory_order_acq_rel);
#else
            const bool enable = !platform::is_default_filer();
#endif
            default_filer_change_pending_ = true;
            rebuild_settings_rows();
            push_shell_state();
            const auto alive = bookmark_async_alive_;
            const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
            platform::set_default_filer(enable, [this, alive, dispatch_mutex, enable](bool ok, std::string error) {
                std::lock_guard lock(*dispatch_mutex);
                if (!alive->load()) return;
                slint::invoke_from_event_loop([this, alive, enable, ok, error = std::move(error)] {
                    if (!alive->load()) return;
                    default_filer_change_pending_ = false;
#if defined(_WIN32)
                    default_filer_status_generation_->fetch_add(1, std::memory_order_acq_rel);
                    if (ok) default_filer_status_->store(enable, std::memory_order_release);
#endif
#if defined(__APPLE__)
                    if (ok) synchronize_finder_integration();
#endif
                    show_toast(ok ? i18n_.text(enable
                        ? "settings.default_filer_set" : "settings.default_filer_unset")
                        : i18n_.format("settings.default_filer_failed", {error}));
                    rebuild_settings_rows();
                    push_shell_state();
                });
            });
            return;
        }
        auto &draft = *settings_draft_;
        if (id == "theme" && (value == "light" || value == "dark" || value == "ocean")) {
            draft.theme = value;
        } else if (id == "ghost-opacity" || id == "scroll-speed") {
            try {
                const int percentage = std::stoi(value);
                if (id == "ghost-opacity") draft.ghost_opacity = std::clamp(percentage, 0, 100);
                else draft.scroll_speed = std::clamp(percentage, 25, 400);
            } catch (...) {}
            // Keep the active slider and input intact while editing the draft.
            return;
        } else if (id == "language" && (value == "ja" || value == "en")) {
            draft.language = value;
        } else if (id == "name-sort-mode" && (value == "text" || value == "natural")) {
            draft.name_sort_mode = value;
        } else if (id == "new-item-position" && (value == "sorted" || value == "bottom")) {
            draft.new_item_position = value;
        } else if (id == "density"
                   && (value == "compact" || value == "standard" || value == "relaxed")) {
            draft.density = value;
        } else if (id == "renderer"
                   && (value == "auto" || value == "gpu" || value == "software")) {
            draft.renderer = value;
        } else if (id == "tab-overflow"
                   && (value == "wrap" || value == "slide")) {
            draft.tab_overflow_mode = value;
        } else if (id == "tab-width"
                   && (value == "fixed" || value == "content")) {
            draft.tab_width_mode = value;
        } else if (id == "editor-command") {
            draft.editor_command = value;
        } else if (id == "python-runtime") {
            draft.python_runtime = value;
        } else if (id == "reset-address-on-blur") {
            draft.reset_address_on_blur = value == "true";
        } else if (id == "show-hidden-files") {
            draft.show_hidden_files = value == "true";
        } else if (id == "folder-size-local-delay" || id == "folder-size-network-delay") {
            auto &options = id == "folder-size-local-delay" ? draft.local_folder_sizes : draft.network_folder_sizes;
            if (value == "delay0") options.delay_ms = 0;
            if (value == "delay300") options.delay_ms = 300;
            if (value == "delay1200") options.delay_ms = 1200;
        } else if (id == "folder-size-local-speed" || id == "folder-size-network-speed") {
            auto &options = id == "folder-size-local-speed" ? draft.local_folder_sizes : draft.network_folder_sizes;
            if (value == "low" || value == "standard" || value == "fast") options.speed = value;
        } else if (id == "follow-system") {
            draft.follow_system_theme = value == "true";
        } else if (id == "remember-window-size") {
            draft.remember_window_size = value == "true";
        } else if (id == "remember-window-position") {
            draft.remember_window_position = value == "true";
        } else if (id == "single-instance") {
            draft.single_instance = value == "true";
        } else if (id == "show-splash-screen") {
            draft.show_splash_screen = value == "true";
        } else if (id == "check-updates-on-startup") {
            draft.check_updates_on_startup = value == "true";
        } else if (id == "prevent-duplicate-tabs") {
            draft.prevent_duplicate_tabs = value == "true";
        } else if (id == "reverse-tab-buttons") {
            draft.reverse_tab_buttons = value == "true";
        } else if (id == "hide-tab-pin") {
            draft.hide_tab_pin = value == "true";
        } else if (id == "startup-folder-mode"
                   && (value == "last_closed" || value == "fixed_folder")) {
            draft.startup_folder_mode = value;
        } else if (id == "startup-folder-path") {
            draft.startup_folder_path = value;
        } else if (id == "startup-tab-mode"
                   && (value == "none" || value == "locked"
                       || value == "last_split" || value == "fixed_split")) {
            draft.startup_tab_mode = value;
        } else if (id == "startup-sidebar-mode"
                   && (value == "remember" || value == "show" || value == "hide")) {
            draft.startup_sidebar_mode = value;
        } else if (id == "pane-count") {
            try {
                draft.pane_count = std::clamp(std::stoi(value), 1, 4);
            } catch (...) {
                return;
            }
        } else if (id == "font-size") {
            try {
                const auto size = std::stof(value);
                if (size < 13.0f) throw std::out_of_range("font-size");
                draft.font_size = size;
            } catch (...) {
                show_toast(i18n_.text("settings.invalid_font"));
                return;
            }
        } else if (id.starts_with("key:")) {
            const auto command = id.substr(4);
            if (!value.empty() && !parse_key_stroke(value)) {
                show_toast(i18n_.text("settings.invalid_shortcut"));
                return;
            }
            if (!value.empty()) {
                const auto normalized = format_key_stroke(*parse_key_stroke(value));
                for (const auto other : configurable_commands()) {
                    if (other != command && draft_shortcut(draft, other) == normalized) {
                        show_toast(i18n_.format("macro.binding_conflict", {normalized,
                            i18n_.text("command." + std::string(other))}));
                        return;
                    }
                }
                for (const auto &macro : macro_snapshot_.macros) {
                    const auto *entry = find_macro_menu_override(path::to_utf8(macro.path));
                    const auto key = parse_key_stroke(entry && entry->shortcut ? *entry->shortcut : macro.key);
                    if (key && format_key_stroke(*key) == normalized) {
                        show_toast(i18n_.format("macro.binding_conflict", {normalized, macro.name}));
                        return;
                    }
                }
                draft.key_bindings[command] = normalized;
            } else {
                draft.key_bindings[command] = "";
            }
        } else if (id.starts_with("gesture:")) {
            const auto gesture = id.substr(8);
            if (!value.empty()) {
                for (const auto &macro : macro_snapshot_.macros) {
                    const auto *entry = find_macro_menu_override(path::to_utf8(macro.path));
                    if (entry && entry->gesture == gesture) {
                        show_toast(i18n_.format("macro.binding_conflict", {gesture, macro.name}));
                        return;
                    }
                }
            }
            const auto commands = configurable_commands();
            if (!value.empty()
                && std::none_of(commands.begin(), commands.end(),
                    [&value](std::string_view command) {
                        return command == value;
                    })) {
                return;
            }
            if (value.empty()) draft.mouse_gestures.erase(gesture);
            else draft.mouse_gestures[gesture] = value;
        } else {
            return;
        }
        rebuild_settings_rows();
        push_shell_state();
    }

    void close_settings(bool save)
    {
        if (save && settings_draft_) {
            const auto pane_count = settings_draft_->pane_count;
            const bool renderer_changed = settings_draft_->renderer != settings_.renderer;
            const bool sort_new_items = settings_.new_item_position == "bottom"
                && settings_draft_->new_item_position == "sorted";
            const bool python_runtime_changed =
                settings_draft_->python_runtime != settings_.python_runtime;
            const bool python_was_initialized = script_host_
                && script_host_->is_initialized(script::ScriptLanguage::Python);
            const bool display_options_changed =
                settings_.show_hidden_files != settings_draft_->show_hidden_files;
            if (settings_.local_folder_sizes != settings_draft_->local_folder_sizes
                || settings_.network_folder_sizes != settings_draft_->network_folder_sizes) {
                for (int pane = 0; pane < 4; ++pane) directory_size_requests_[pane] = {};
            }
            settings_ = std::move(*settings_draft_);
            if (display_options_changed) {
                ++folder_options_revision_;
                for (int pane = 0; pane < 4; ++pane)
                    row_models_[pane] = make_file_row_model(pane);
            }
            for (auto &pane : panes_) for (auto &tab : pane.tabs()) {
                tab.files.set_display_options(settings_.show_hidden_files, settings_.folders_first);

                tab.files.set_natural_sort(settings_.name_sort_mode == "natural");
                if (sort_new_items) tab.files.finalize_entries();
            }
            key_bindings_ = KeyBindings{};
            key_bindings_.apply_overrides(settings_.key_bindings);
            std::string language_error;
            i18n_.load(settings_.language, language_error);
            settings_.language = i18n_.language();
            ++translation_revision_;
            load_theme();
            apply_theme_to_views();
            set_pane_count(pane_count);
            if (python_runtime_changed) {
                python_unavailable_ = false;
                python_unavailable_error_.clear();
                register_python_factory();
                refresh_macros(false);
            }
            for (int pane = 0; pane < 4; ++pane) update_pane_view(pane);
            save_settings();
            show_toast(i18n_.text(renderer_changed ? "settings.renderer_restart"
                : (python_runtime_changed && python_was_initialized)
                    ? "settings.python_restart" : "settings.saved"));
        }
        settings_draft_.reset();
        settings_visible_ = false;
        rebuild_settings_rows();
        push_shell_state();
    }

    void perform_action(int pane, const std::string &action,
                        std::optional<std::filesystem::path> paste_destination = {})
    {
        if (action=="file.undo" || action=="file.redo") {
            replay_file_history(pane,action=="file.redo");return;
        }
        auto *tab = active_tab(pane);
        if (!tab) return;
        auto selection = valid_pane(pane) && sidebar_action_path_[pane]
                && (action == "file.copy" || action == "file.cut")
            ? std::vector<std::filesystem::path>{*sidebar_action_path_[pane]}
            : tab->files.selected_paths();
        const bool virtual_selection = std::any_of(selection.begin(), selection.end(), path::is_shell_namespace);
        if ((path::is_shell_namespace(tab->directory)
                && (action == "file.paste" || action == "file.new-folder" || action == "file.new-file"))
            || (virtual_selection && (action == "file.copy" || action == "file.cut"
                || action == "file.delete" || action == "file.rename" || action == "file.bulk-rename"))) {
            show_toast(i18n_.text("shell.filesystem_only"));
            return;
        }
        if (action == "file.copy" || action == "file.cut") {
            std::string error;
            if (!platform::set_file_clipboard(selection,
                    action == "file.cut" ? platform::ClipboardAction::Move
                                           : platform::ClipboardAction::Copy, error)) {
                show_toast(error.empty() ? i18n_.text("clipboard.empty") : error);
            } else {
                cut_paths_ = action == "file.cut" ? selection
                                                   : std::vector<std::filesystem::path>{};
#if defined(_WIN32)
                clipboard_sequence_ = GetClipboardSequenceNumber();
#endif
                for (int index = 0; index < settings_.pane_count; ++index) {
                    update_pane_view(index);
                }
            }
        } else if (action == "file.paste") {
            const auto destination = paste_destination.value_or(tab->directory);
            platform::ClipboardAction clipboard_action =
                platform::ClipboardAction::Copy;
            std::string clipboard_error;
            auto sources = platform::get_file_clipboard(clipboard_action, clipboard_error);
            if (sources.empty()) {
                show_toast(i18n_.text(clipboard_error.empty() ? "clipboard.empty" : clipboard_error));
                return;
            }
            const bool paste_moves = clipboard_action ==
                platform::ClipboardAction::Move;
            queue_operation(i18n_.text("action.paste"), true,
                [this, destination, sources = std::move(sources), clipboard_action](std::stop_token stop) {
                platform::OperationControl control{stop,
                    [this](const platform::OperationProgress &progress) {
                        report_operation_progress(progress);
                    }};
                control.native_progress = true;
                return FileOps::paste(sources, clipboard_action, destination,
                                      platform::CollisionPolicy::Ask, control);
            }, [this, pane, paste_moves](platform::OperationResult result) {
                if (paste_moves && result.succeeded > 0) {
                    std::erase_if(cut_paths_, [](const auto &item) {
                        std::error_code error;
                        return !std::filesystem::exists(path::for_io(item), error) && !error;
                    });
                }
                operation_finished(pane, std::move(result));
            }, true);
        } else if (action == "file.delete" && !selection.empty()) {
            // The OS owns trash behavior and any required warning/progress UI.
            delete_items(pane, std::move(selection));
        } else if (action == "file.new-folder") {
            create_item(pane, true, i18n_.text("action.new_folder"));
        } else if (action == "file.new-file") {
            create_item(pane, false, "New Text Document.txt");
        } else if (action == "file.rename" && selection.size() == 1) {
            begin_inline_rename(pane, tab->files.focus_row());
        } else if ((action == "file.rename" || action == "file.bulk-rename")
                   && !selection.empty()) {
            show_dialog("bulk-rename", pane, i18n_.text("rename.title"),
                        i18n_.text("rename.help"), "(.*)", true,
                        "$1", true, i18n_.text("rename.replacement"),
                        i18n_.text("rename.case_sensitive"), true, true);
        } else if (action == "file.search") {
            set_sidebar_mode(pane, "search");
        } else if (action == "file.grep") {
            show_dialog("grep", pane, i18n_.text("grep.title"),
                        i18n_.text("grep.help"), "", true,
                        "*", true, i18n_.text("grep.name_filter"),
                        i18n_.text("grep.regex"), true, false);
        } else if (action == "file.properties" && !selection.empty()) {
            std::string error;
            if (!platform::show_properties(selection, error)) show_toast(error);
        } else if (action == "file.reveal" && selection.size() == 1) {
            std::string error;
            if (!platform::reveal_item(selection.front(), error)) show_toast(error);
        } else if (action == "bookmark.add") {
            add_current_bookmark(pane);
        } else if (action == "app.theme") {
            settings_.theme = settings_.theme == "light" ? "dark"
                : settings_.theme == "dark" ? "ocean" : "light";
            settings_.follow_system_theme = false;
            load_theme();
            apply_theme_to_views();
        } else if (action == "app.language") {
            std::string error;
            i18n_.load(i18n_.language() == "ja" ? "en" : "ja", error);
            settings_.language = i18n_.language();
            ++translation_revision_;
            for (int i = 0; i < 4; ++i) update_pane_view(i);
            push_shell_state();
        } else if (action == "app.settings") {
            show_settings();
        } else if (action == "app.folder-options") {
#if defined(_WIN32)
            show_system_folder_options();
#else
            folder_options_draft_ = std::array<bool, 3>{settings_.show_hidden_files,
                settings_.show_file_extensions, settings_.folders_first};
            push_shell_state();
#endif
        } else if (action == "view.bookmark-bar") {
            settings_.bookmark_bar_visible = !settings_.bookmark_bar_visible;
            save_settings();
            push_shell_state();
        } else if (action == "view.drive-bar") {
            settings_.drive_bar_visible = !settings_.drive_bar_visible;
            if (settings_.drive_bar_visible) refresh_drive_bar();
            save_settings();
            push_shell_state();
        } else if (action == "app.macros") {
            show_macros();
        } else if (action == "app.macro-help") {
            const auto page = resource_directory_ / "docs"
                / (i18n_.language() == "ja" ? "macro-api.ja.html" : "macro-api.html");
            launch_async(pane, [page](std::string &error) {
                std::error_code ec;
                if (!std::filesystem::is_regular_file(page, ec)) {
                    error = path::to_utf8(page);
                    return false;
                }
                return platform::open_in_browser(page, error);
            });
        } else if (action == "app.about") {
            show_dialog("about", pane, i18n_.text("about.title"),
                        i18n_.text("about.description"), "", false);
        }
    }

    void synchronize_cut_clipboard()
    {
        if (cut_paths_.empty()) return;
#if defined(_WIN32)
        const DWORD sequence = GetClipboardSequenceNumber();
        if (sequence == clipboard_sequence_) return;
#endif
        platform::ClipboardAction action = platform::ClipboardAction::Copy;
        std::string error;
        const auto current = platform::get_file_clipboard(action, error);
        if (!error.empty() && current.empty()
            && error != "clipboard.empty") return;
#if defined(_WIN32)
        clipboard_sequence_ = sequence;
#endif
        const bool same = action == platform::ClipboardAction::Move
            && current.size() == cut_paths_.size()
            && std::all_of(cut_paths_.begin(), cut_paths_.end(),
                [&current](const auto &cut) {
                    return std::any_of(current.begin(), current.end(),
                        [&cut](const auto &value) {
                            return path::equivalent_lexical(cut, value);
                        });
                });
        if (same) return;
        cut_paths_.clear();
        for (int pane = 0; pane < settings_.pane_count; ++pane) {
            update_pane_view(pane);
        }
    }

    struct UpdateResultNotice {
        bool success = false;
        std::string message;
    };

    void load_update_result(const std::filesystem::path &status_file)
    {
        std::error_code error;
        const auto root = std::filesystem::weakly_canonical(user_directory_ / "updates", error);
        if (error) { trace_.mark("update result root invalid"); return; }
        error.clear();
        const auto file = std::filesystem::weakly_canonical(status_file, error);
        if (error || file.filename() != "update-status.txt"
            || !path::is_same_or_descendant(file, root)
            || !std::filesystem::is_regular_file(file, error) || error
            || std::filesystem::file_size(file, error) > 1024 || error) {
            trace_.mark("update result path invalid");
            return;
        }
        std::ifstream input(file, std::ios::binary);
        std::string state, message;
        if (!std::getline(input, state) || !std::getline(input, message)) {
            trace_.mark("update result content invalid");
            return;
        }
        input.close();
        if (!state.empty() && state.back() == '\r') state.pop_back();
        if (!message.empty() && message.back() == '\r') message.pop_back();
        static const std::unordered_set<std::string> failures = {
            "update.archive_invalid", "update.backup_failed", "update.distribution_unknown",
            "update.download_failed", "update.extract_failed", "update.install_failed",
            "update.installer_failed", "update.integrity_failed", "update.launch_failed",
            "update.metadata_invalid", "update.prepare_failed", "update.signature_invalid",
            "update.updater_missing", "update.version_mismatch"
        };
        if (state == "success" && message == "update.completed") {
            pending_update_result_ = UpdateResultNotice{true, message};
        } else if (state == "failure" && failures.contains(message)) {
            pending_update_result_ = UpdateResultNotice{false, message};
        } else {
            trace_.mark("update result value invalid");
            return;
        }
        error.clear();
        std::filesystem::remove(file, error);
        trace_.mark("update result accepted");
    }

    void show_pending_update_result()
    {
        if (!pending_update_result_) return;
        if (dialog_visible_) {
            update_result_timer_.start(slint::TimerMode::SingleShot,
                std::chrono::milliseconds(250), [this] { show_pending_update_result(); });
            return;
        }
        const auto result = std::exchange(pending_update_result_, std::nullopt);
        if (result->success) {
            show_dialog("update-complete", active_pane_, i18n_.text("update.completed_title"),
                i18n_.format("update.completed_message", {PBFILER_VERSION}), "", false);
        } else {
            show_update_error(result->message);
        }
    }

    std::filesystem::path make_update_work_directory()
    {
        const auto root = user_directory_ / "updates";
        std::error_code error;
        std::filesystem::create_directories(root, error);
        if (error) return {};
        const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        for (int attempt = 0; attempt < 32; ++attempt) {
            const auto candidate = root / ("update-" + std::to_string(stamp)
                + "-" + std::to_string(attempt));
            error.clear();
            if (std::filesystem::create_directory(candidate, error)) return candidate;
            if (error && error != std::errc::file_exists) return {};
        }
        return {};
    }

    void start_update_check()
    {
        if (update_check_started_ || update_handoff_launched_) return;
        update_check_started_ = true;
        update_distribution_ = update::current_distribution();
        const auto platform_name = update::platform_name();
        const auto suffix = update::asset_suffix(update_distribution_);
        if (platform_name.empty() || suffix.empty()) return;
        const auto work = make_update_work_directory();
        if (work.empty()) return;
        update_check_running_ = true;
        const auto generation = ++update_generation_;
        if (!update_check_worker_) update_check_worker_ = std::make_unique<LatestTaskWorker>();
        const auto alive = bookmark_async_alive_;
        const auto dispatch_mutex = bookmark_async_dispatch_mutex_;
        update_check_worker_->submit([this, alive, dispatch_mutex, generation, work,
                                      platform_name, suffix](std::stop_token stop) {
            auto metadata = update::fetch_metadata(platform_name, suffix, work, stop);
            std::lock_guard dispatch_lock(*dispatch_mutex);
            if (!alive->load()) return;
            slint::invoke_from_event_loop([this, alive, generation, work,
                                           metadata = std::move(metadata)]() mutable {
                if (!alive->load() || generation != update_generation_) return;
                update_check_running_ = false;
                const auto comparison = metadata
                    ? update::compare_versions(PBFILER_VERSION, metadata->version)
                    : std::optional<int>{};
                if (!metadata || !comparison || *comparison >= 0) {
                    std::error_code ignored;
                    std::filesystem::remove_all(work, ignored);
                    return;
                }
                available_update_ = std::move(*metadata);
                update_work_directory_ = work;
                update_prompt_pending_ = true;
                show_update_prompt_if_ready();
            });
        });
    }

    bool another_modal_is_open() const
    {
        return dialog_visible_ || settings_visible_ || macro_visible_
            || column_settings_visible_ || bookmark_organizer_visible_
            || bookmark_properties_visible_ || icon_picker_visible_
            || folder_options_draft_.has_value() || operation_visible_
            || operation_active_.load(std::memory_order_acquire)
            || !transfer_jobs_.empty();
    }

    void show_update_prompt_if_ready()
    {
        if (!update_prompt_pending_ || update_dialog_shown_ || !available_update_) return;
        if (another_modal_is_open()) {
            update_prompt_timer_.start(slint::TimerMode::SingleShot,
                std::chrono::milliseconds(250), [this] { show_update_prompt_if_ready(); });
            return;
        }
        update_prompt_pending_ = false;
        update_dialog_shown_ = true;
        show_dialog("update-available", active_pane_, i18n_.text("update.available_title"),
            i18n_.format("update.available_message",
                {PBFILER_VERSION, available_update_->version}), "", false);
    }

    void discard_available_update()
    {
        available_update_.reset();
        update_prompt_pending_ = false;
        if (!update_work_directory_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(update_work_directory_, ignored);
        }
        update_work_directory_.clear();
    }

    void show_update_error(const std::string &message_key)
    {
        const auto detail = i18n_.text(message_key);
        show_dialog("update-error", active_pane_, i18n_.text("update.failed_title"),
            i18n_.format("update.failed_message",
                {detail, "https://github.com/pbtechlab/pbFiler/releases/latest"}), "", false);
    }

    void set_update_operation_stage(std::string key)
    {
        const auto alive = bookmark_async_alive_;
        slint::invoke_from_event_loop([this, alive, key = std::move(key)] {
            if (!alive->load() || !operation_active_.load(std::memory_order_acquire)) return;
            operation_message_ = i18n_.text(key);
            operation_indeterminate_ = true;
            push_shell_state();
        });
    }

    static std::string update_mebibytes(std::uint64_t bytes)
    {
        constexpr std::uint64_t unit = 1024 * 1024;
        const auto tenths = bytes <= std::numeric_limits<std::uint64_t>::max() / 10
            ? bytes * 10 / unit : bytes / unit * 10;
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
    }

    void report_update_download_progress(std::uint64_t completed, std::uint64_t total,
                                         std::filesystem::path filename)
    {
        const auto alive = bookmark_async_alive_;
        slint::invoke_from_event_loop([this, alive, completed, total,
                                       filename = std::move(filename)] {
            if (!alive->load() || !operation_active_.load(std::memory_order_acquire)) return;
            operation_indeterminate_ = total == 0;
            operation_progress_ = total == 0 ? 0.0f
                : static_cast<float>(completed) / static_cast<float>(total);
            const auto percent = total == 0 ? 0
                : static_cast<int>(std::min<std::uint64_t>(100,
                    static_cast<std::uint64_t>(static_cast<long double>(completed) * 100 / total)));
            operation_message_ = i18n_.format("update.download_progress",
                {std::to_string(percent), update_mebibytes(completed), update_mebibytes(total),
                 path::to_utf8(filename)});
            push_shell_state();
        });
    }

    void start_update_download()
    {
        if (update_download_running_ || !available_update_ || update_work_directory_.empty()) return;
        update_download_running_ = true;
        const auto metadata = *available_update_;
        const auto distribution = update_distribution_;
        const auto work = update_work_directory_;
        const auto platform_name = update::platform_name();
        const auto suffix = update::asset_suffix(distribution);
        const auto download = work / metadata.filename;
        const auto status = work / "update-status.txt";
        const auto prepared = std::make_shared<update::PreparedUpdate>();
        const bool queued = queue_operation(i18n_.text("update.downloading"), true,
            [this, metadata, distribution, work, platform_name, suffix, download,
             prepared](std::stop_token stop) {
                platform::OperationResult result;
                result.total = 1;
                std::jthread progress([this, stop, download, total = metadata.size]
                                      (std::stop_token monitor_stop) {
                    while (!monitor_stop.stop_requested() && !stop.stop_requested()) {
                        std::error_code error;
                        const auto bytes = std::filesystem::is_regular_file(download, error) && !error
                            ? std::filesystem::file_size(download, error) : 0;
                        report_update_download_progress(
                            std::min<std::uint64_t>(bytes, total), total, download.filename());
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                });
                std::string error;
                if (!update::download_verified(platform_name, suffix, metadata, download, stop, &error)) {
                    progress.request_stop();
                    result.cancelled = stop.stop_requested() || error == "update.cancelled";
                    result.failed = result.cancelled ? 0 : 1;
                    result.message = std::move(error);
                    return result;
                }
                progress.request_stop();
                set_update_operation_stage("update.verifying");
                if (!update::prepare_downloaded_update(distribution, metadata, download,
                        work, stop, *prepared, error)) {
                    result.cancelled = stop.stop_requested() || error == "update.cancelled";
                    result.failed = result.cancelled ? 0 : 1;
                    result.message = std::move(error);
                    return result;
                }
                result.succeeded = 1;
                return result;
            }, [this, prepared, status](platform::OperationResult result) {
                update_download_running_ = false;
                if (result.cancelled) {
                    show_toast(i18n_.text("update.cancelled"));
                    return;
                }
                if (result.failed || !result.message.empty()) {
                    show_update_error(result.message.empty() ? "update.prepare_failed" : result.message);
                    return;
                }
                std::string ignored;
                save_settings(&ignored);
                std::string error;
                if (!update::launch_prepared_update(*prepared, status, error)) {
                    show_update_error(error.empty() ? "update.launch_failed" : error);
                    return;
                }
                update_handoff_launched_ = true;
                available_update_.reset();
                slint::quit_event_loop();
            });
        if (!queued) {
            update_download_running_ = false;
            update_dialog_shown_ = false;
            update_prompt_pending_ = true;
            show_update_prompt_if_ready();
        }
    }

    void set_file_users(const std::vector<platform::FileUser> &found, std::string_view empty_key)
    {
        file_error_model_->set_vector({});
        file_error_users_.clear();
        if (found.empty()) add_error_detail(i18n_.text(empty_key));
        std::unordered_set<unsigned long> displayed;
        for (const auto &user : found) {
            if (!displayed.insert(user.pid).second) continue;
            const auto name = user.name.empty() ? i18n_.text("file.details.process") : user.name;
            int quit_id = 0;
            if (user.force_quit) {
                file_error_users_.push_back(user);
                quit_id = static_cast<int>(file_error_users_.size());
            }
            const auto identity = user.owner_pid
                ? i18n_.format("file.details.app_pids", {std::to_string(user.pid), std::to_string(user.owner_pid)})
                : "PID " + std::to_string(user.pid);
            add_error_detail(name + " (" + identity + ")"
                + (user.executable.empty() ? " — " + i18n_.text("file.details.no_exe") : ""),
                user.executable, quit_id, user.owner_pid != 0);
        }
    }

    void quit_file_user(int row)
    {
        if (!dialog_visible_ || dialog_kind_ != "file-error" || file_quit_pending_ || row < 0) return;
        auto detail = file_error_model_->row_data(row);
        if (!detail || detail->quit_id <= 0 || static_cast<size_t>(detail->quit_id) > file_error_users_.size()) return;
        const auto user = file_error_users_[detail->quit_id - 1];
        file_quit_pending_ = true;
        detail->quit_status = slint::SharedString(i18n_.text("file.details.quitting"));
        file_error_model_->set_row_data(row, *detail);
        push_shell_state();
        file_error_worker_->submit([this, generation = file_error_generation_, alive = file_error_alive_,
                                    user, label = std::string(detail->label), failure = file_error_failure_](std::stop_token stop) {
            if (stop.stop_requested() || !alive->load()) return;
            const auto error = user.force_quit();
            if (stop.stop_requested() || !alive->load()) return;
            std::vector<platform::FileUser> found;
            try { found = platform::find_file_users(failure, stop); } catch (const std::exception &) {}
            if (stop.stop_requested() || !alive->load()) return;
            slint::invoke_from_event_loop([this, generation, alive, label, error, user, found = std::move(found)] {
                if (!alive->load() || generation != file_error_generation_ || !dialog_visible_ || dialog_kind_ != "file-error") return;
                std::string result;
                using platform::QuitOutcome;
                switch (user.quit_outcome(error)) {
                case QuitOutcome::Exited: result = i18n_.text("file.details.quit_confirmed"); break;
                case QuitOutcome::AlreadyExited: result = i18n_.text("file.details.quit_gone"); break;
                case QuitOutcome::TimedOut: result = i18n_.text("file.details.quit_timeout"); break;
                case QuitOutcome::HolderStillRunning:
                    result = i18n_.format("file.details.holder_still_running", {std::to_string(user.pid), error.message(), std::to_string(error.value())});
                    break;
                case QuitOutcome::OwnerStillRunning:
                    result = i18n_.format("file.details.owner_still_running", {std::to_string(user.owner_pid), error.message(), std::to_string(error.value())});
                    break;
                case QuitOutcome::Failed:
                    result = i18n_.format("file.details.quit_failed", {error.message(), std::to_string(error.value())});
                    break;
                }
                dialog_message_ += "\n" + label + " — " + result;
                if (!user.executable.empty()) dialog_message_ += "\n" + path::to_utf8(user.executable);
                set_file_users(found, "file.details.no_current_holder");
                file_quit_pending_ = false;
                push_shell_state();
            });
        });
    }

    void add_error_detail(std::string label, const std::filesystem::path &target = {}, int quit_id = 0, bool quit_owner = false)
    {
        FileErrorDetail detail{};
        detail.label = slint::SharedString(label);
        detail.path = slint::SharedString(path::to_utf8(target));
        detail.quit_id = quit_id;
        detail.quit_owner = quit_owner;
        file_error_model_->push_back(detail);
    }

    void present_file_error()
    {
        if (dialog_visible_ || file_errors_.empty()) return;
        auto [pane, failure] = std::move(file_errors_.front());
        file_errors_.pop_front();
        file_error_model_ = std::make_shared<slint::VectorModel<FileErrorDetail>>();
        file_error_users_.clear();
        file_quit_pending_ = false;
        file_error_failure_ = failure;
        const bool inspect = failure.issue == platform::AccessIssue::Sharing
            || failure.issue == platform::AccessIssue::Denied;
        if (inspect) add_error_detail(i18n_.text("file.details.searching"));
        const auto id = ++file_error_generation_;
        std::string reason = i18n_.text(failure.reason);
        if (failure.issue == platform::AccessIssue::Denied)
            reason += "\n" + i18n_.text("file.details.denied");
        else if (failure.issue == platform::AccessIssue::Sharing)
            reason += "\n" + i18n_.text("file.details.sharing");
        show_dialog("file-error", pane, i18n_.format("file.details.title", {i18n_.text(failure.operation)}),
                    std::move(reason), "", false);
        if (!inspect) return;
        if (!file_error_worker_) file_error_worker_ = std::make_unique<LatestTaskWorker>();
        file_error_worker_->submit([this, id, alive = file_error_alive_, failure = std::move(failure)](std::stop_token stop) {
            const auto publish = [this, id, alive, stop](const std::vector<platform::FileUser> &users) {
                if (stop.stop_requested() || !alive->load()) return;
                slint::invoke_from_event_loop([this, id, alive, stop, users] {
                    if (stop.stop_requested() || !alive->load() || id != file_error_generation_
                        || !dialog_visible_ || dialog_kind_ != "file-error" || file_quit_pending_) return;
                    set_file_users(users, "file.details.no_current_holder");
                });
            };
            std::vector<platform::FileUser> found;
            try { found = platform::find_file_users(failure, stop, publish); } catch (const std::exception &) {}
            publish(found);
        });
    }

    void report_file_error(int pane, platform::FileFailure failure)
    {
        file_errors_.emplace_back(pane, std::move(failure));
        // Inline rename may be executing inside a focus event; show the
        // window only after Slint has finished dispatching it.
        slint::invoke_from_event_loop([this, alive = file_error_alive_] {
            if (alive->load()) present_file_error();
        });
    }

    bool rename_item(int pane, const std::filesystem::path &source, const std::string &value,
                     std::filesystem::path &target)
    {
        std::string message;
        std::error_code ec;
        if (FileOps::rename(source, value, target, message, &ec)) return true;
        if (!ec) show_toast(i18n_.text(message));
        else report_file_error(pane, {"history.rename", source, target, message, platform::access_issue(ec)});
        return false;
    }

    void show_dialog(std::string kind, int pane, std::string title,
                     std::string message, std::string input, bool input_visible,
                     std::string secondary = {}, bool secondary_visible = false,
                     std::string secondary_placeholder = {},
                     std::string option_label = {}, bool option_visible = false,
                     bool option_checked = false)
    {
        dialog_kind_ = std::move(kind);
        dialog_pane_ = pane;
        dialog_title_ = std::move(title);
        dialog_message_ = std::move(message);
        dialog_input_ = std::move(input);
        dialog_input_visible_ = input_visible;
        dialog_secondary_input_ = std::move(secondary);
        dialog_secondary_visible_ = secondary_visible;
        dialog_secondary_placeholder_ = std::move(secondary_placeholder);
        dialog_option_label_ = std::move(option_label);
        dialog_option_visible_ = option_visible;
        dialog_option_checked_ = option_checked;
        dialog_visible_ = true;
        push_shell_state();
    }

    std::string rename_preview_text(const RenamePreview &preview)
    {
        std::string result = i18n_.format("rename.preview_summary",
            {std::to_string(preview.ready_count()), std::to_string(preview.items.size())});
        constexpr std::size_t maximum_lines = 60;
        const auto lines = std::min(maximum_lines, preview.items.size());
        for (std::size_t index = 0; index < lines; ++index) {
            const auto &item = preview.items[index];
            result += "\n";
            result += item.original_name;
            result += "  →  ";
            result += item.proposed_name.empty() ? item.original_name : item.proposed_name;
            if (!item.error.empty()) {
                result += "  [" + i18n_.text(item.error) + "]";
            }
        }
        if (preview.items.size() > lines) {
            result += "\n" + i18n_.format("rename.preview_more",
                {std::to_string(preview.items.size() - lines)});
        }
        return result;
    }

    void finish_dialog(bool accepted, const std::string &value,
                       const std::string &secondary, bool option)
    {
        if (!dialog_visible_) return;
        const auto kind = dialog_kind_;
        if (kind == "file-error") {
            if (file_error_worker_) file_error_worker_->cancel();
            file_error_users_.clear();
        }
        if (!file_errors_.empty()) slint::invoke_from_event_loop([this, alive = file_error_alive_] {
            if (alive->load()) present_file_error();
        });
        const int pane = dialog_pane_;
        dialog_visible_ = false;
        push_shell_state();
        if (kind == "update-available") {
            if (update_prompt_qa_) {
                update_prompt_qa_ = false;
            } else if (accepted) {
                start_update_download();
            } else {
                discard_available_update();
            }
            return;
        }
        if (kind == "update-error" || kind == "update-complete") return;
        if (kind == "script-input" || kind == "script-choose") {
            auto prompt = std::move(script_prompt_);
            if (prompt) prompt->finish(accepted, value);
            return;
        }
        if (!accepted || !valid_pane(pane)) {
            if (kind == "bulk-rename-confirm") {
                pending_rename_preview_.reset();
            }
            return;
        }
        auto *tab = active_tab(pane);
        if (!tab) return;
        std::string error;
        std::filesystem::path created;
        if (kind == "new-folder") {
            create_item(pane, true, value);
        } else if (kind == "new-file") {
            create_item(pane, false, value);
        } else if (kind == "rename") {
            const auto selected = tab->files.selected_paths();
            if (selected.size() == 1) {
                if (rename_item(pane, selected.front(), value, created)) {
                    remember_renamed(selected.front(), created);
                    refresh(pane);
                }
            }
        } else if (kind == "shell-rename" && shell_rename_path_) {
            const auto source=*shell_rename_path_;
            if (rename_item(pane, source, value, created)) {
                remember_renamed(source, created);
                refresh(pane);
            }
            shell_rename_path_.reset();
        } else if (kind == "bulk-rename") {
            if (value.empty()) {
                show_toast(i18n_.text("rename.regex_empty"));
                return;
            }
            RenameRequest request;
            request.sources = tab->files.selected_paths();
            request.expression = value;
            request.replacement = secondary;
            request.case_sensitive = option;
            auto preview = RenameEngine::preview(std::move(request));
            if (!preview.error.empty()) {
                auto message = i18n_.text(preview.error);
                if (!preview.detail.empty()) {
                    message += ": " + preview.detail;
                }
                show_toast(std::move(message));
                return;
            }
            const auto message = rename_preview_text(preview);
            if (!preview.executable()) {
                show_dialog("rename-preview-error", pane,
                            i18n_.text("rename.preview_title"), message, "", false);
                return;
            }
            pending_rename_preview_ = std::move(preview);
            show_dialog("bulk-rename-confirm", pane,
                        i18n_.text("rename.preview_title"), message, "", false);
        } else if (kind == "bulk-rename-confirm" && pending_rename_preview_) {
            auto approved = std::move(*pending_rename_preview_);
            pending_rename_preview_.reset();
            queue_operation(i18n_.text("rename.title"), false,
                [this, approved = std::move(approved)](std::stop_token stop) mutable {
                if (stop.stop_requested()) {
                    platform::OperationResult cancelled;
                    cancelled.cancelled = true;
                    return cancelled;
                }
                const auto executed = RenameEngine::execute(approved);
                std::vector<std::pair<std::filesystem::path,std::filesystem::path>> renamed;
                for (const auto &item:executed.items) if(item.outcome==RenameOutcome::Renamed)
                    renamed.push_back({item.source,item.final_path});
                platform::OperationResult result;
                result.succeeded = executed.completed + executed.unchanged;
                result.failed = executed.rejected + executed.failed
                    + executed.rolled_back + executed.not_attempted;
                result.message = executed.error;
                for (const auto &item : executed.items) {
                    if (item.outcome == RenameOutcome::Failed) {
                        result.first_failure = platform::FileFailure{"history.rename", item.source, item.target,
                            item.error, platform::access_issue(item.cause)};
                        break;
                    }
                }
                return result;
            }, [this, pane](platform::OperationResult result) {
                operation_finished(pane, std::move(result));
            });
        } else if (kind == "delete") {
            delete_items(pane, tab->files.selected_paths());
        } else if (kind == "search") {
            SearchRequest request;
            request.root = active_tab(pane)->directory;
            request.name_filter = value;
            start_search(pane, std::move(request), true);
        } else if (kind == "grep") {
            start_grep(pane, value, secondary.empty() ? "*" : secondary, option, true);
        } else if (kind == "tab-color") {
            const bool valid_color = value.empty()
                || (value.size() == 7 && value.front() == '#'
                    && std::all_of(value.begin() + 1, value.end(),
                        [](unsigned char ch) { return std::isxdigit(ch) != 0; }));
            if (!valid_color) {
                show_toast(i18n_.text("tab.color_invalid"));
                return;
            }
            if (dialog_tab_index_ >= 0
                && static_cast<std::size_t>(dialog_tab_index_) < panes_[pane].tabs().size()) {
                panes_[pane].tabs()[static_cast<std::size_t>(dialog_tab_index_)].color = value;
                update_pane_view(pane);
                push_shell_state();
            }
        } else if (kind == "bookmark-group") {
            if (!value.empty()) {
                BookmarkSettings group;
                group.id = next_bookmark_id();
                group.title = value;
                group.parent_id = pending_bookmark_parent_;
                group.kind = "group";
                settings_.bookmarks.push_back(std::move(group));
                refresh_bookmarks();
            }
        } else if (kind == "bookmark-rename") {
            if (!value.empty()) {
                if (const auto index = bookmark_index(dialog_bookmark_id_)) {
                    settings_.bookmarks[*index].title = value;
                    refresh_bookmarks();
                }
            }
        } else if (kind == "bookmark-properties") {
            if (!value.empty()) {
                if (const auto index = bookmark_index(dialog_bookmark_id_)) {
                    auto &bookmark = settings_.bookmarks[*index];
                    bookmark.title = value;
                    if (bookmark.kind != "group" && bookmark.kind != "separator"
                        && !secondary.empty()) {
                        bookmark.path = path::to_utf8(path::normalize(
                            path::from_utf8(secondary)));
                    }
                    refresh_bookmarks();
                    rebuild_bookmark_organizer_model();
                }
            }
        } else if (kind == "bookmark-remove") {
            if (bookmark_index(dialog_bookmark_id_)) {
                std::unordered_set<std::string> removed{dialog_bookmark_id_};
                bool changed = true;
                while (changed) {
                    changed = false;
                    for (const auto &bookmark : settings_.bookmarks) {
                        if (removed.contains(bookmark.parent_id)
                            && removed.insert(bookmark.id).second) changed = true;
                    }
                }
                std::erase_if(settings_.bookmarks, [&](const BookmarkSettings &bookmark) {
                    return removed.contains(bookmark.id);
                });
                refresh_bookmarks();
                show_toast(i18n_.text("sidebar.bookmark_removed"));
            }
        }
    }

    void show_toast(std::string message)
    {
        if (message.empty()) return;
        toast_text_ = std::move(message);
        toast_visible_ = true;
        push_shell_state();
        toast_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(3200), [this] {
                toast_visible_ = false;
                push_shell_state();
            });
    }

    void delete_items(int pane, std::vector<std::filesystem::path> selected)
    {
        if (selected.empty()) return;
        queue_operation(i18n_.text("action.delete"), true,
            [this, selected = std::move(selected)](std::stop_token stop) {
                platform::OperationControl control{stop,
                    [this](const platform::OperationProgress &progress) {
                        report_operation_progress(progress);
                    }};
                control.native_progress = true;
                return FileOps::trash(selected, control);
            }, [this, pane](platform::OperationResult result) {
                operation_finished(pane, std::move(result));
            }, true);
    }

    bool macro_can_run() const
    {
        return !macro_running_
            && !operation_active_.load(std::memory_order_acquire)
            && macro_selected_ >= 0
            && static_cast<std::size_t>(macro_selected_) < macro_snapshot_.macros.size()
            && macro_snapshot_.macros[static_cast<std::size_t>(macro_selected_)].enabled
            && !(macro_snapshot_.macros[static_cast<std::size_t>(macro_selected_)].language
                     == script::ScriptLanguage::Python
                 && python_unavailable_)
            && script_host_
            && script_host_->has_engine(
                macro_snapshot_.macros[static_cast<std::size_t>(macro_selected_)].language);
    }

    void show_macros()
    {
        macro_title_ = i18n_.text("macro.title");
        macro_visible_ = true;
        push_shell_state();
    }

    static std::string script_value_text(const script::Value &value)
    {
        std::string result;
        std::visit([&](const auto &item) {
            using Item = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<Item, std::monostate>) {
            } else if constexpr (std::is_same_v<Item, bool>) {
                result = item ? "true" : "false";
            } else if constexpr (std::is_same_v<Item, std::int64_t>) {
                result = std::to_string(item);
            } else if constexpr (std::is_same_v<Item, double>) {
                std::ostringstream stream;
                stream << item;
                result = stream.str();
            } else if constexpr (std::is_same_v<Item, std::string>) {
                result = item;
            } else if constexpr (std::is_same_v<Item, script::ValueArray>) {
                result = "[" + std::to_string(item.size()) + " items]";
            } else if constexpr (std::is_same_v<Item, script::ValueObject>) {
                result = "{" + std::to_string(item.size()) + " fields}";
            }
        }, value.data);
        std::replace(result.begin(), result.end(), '\n', ' ');
        std::replace(result.begin(), result.end(), '\r', ' ');
        if (result.size() > 180) {
            result.resize(177);
            result += "...";
        }
        return result;
    }

    void execute_macro(int index, const std::vector<std::filesystem::path> &selection = {})
    {
        if (index < 0
            || static_cast<std::size_t>(index) >= macro_snapshot_.macros.size()) {
            return;
        }
        macro_selected_ = index;
        const auto &descriptor = macro_snapshot_.macros[static_cast<std::size_t>(index)];
        if (descriptor.language == script::ScriptLanguage::Python
            && python_unavailable_) {
            show_toast(i18n_.format("macro.python_unavailable",
                {python_unavailable_error_}));
            push_shell_state();
            return;
        }
        if (!descriptor.enabled
            || !script_host_
            || !script_host_->has_engine(descriptor.language)) {
            show_toast(i18n_.text("macro.disabled"));
            push_shell_state();
            return;
        }

        script::ScriptInvocation invocation;
        invocation.language = descriptor.language;
        invocation.file = descriptor.path;
        invocation.timeout = std::chrono::seconds(30);
        if (!selection.empty()) {
            script::ValueArray snapshot;
            for (const auto &entry : selection) snapshot.emplace_back(path::to_utf8(entry));
            invocation.arguments["selection"] = std::move(snapshot);
        }
        invocation.arguments["pane"] = static_cast<std::int64_t>(active_pane_ + 1);
        if (const auto *tab = active_tab(active_pane_)) {
            invocation.arguments["tab"] = static_cast<std::int64_t>(tab->id);
            invocation.arguments["directory"] = path::to_utf8(tab->directory);
        }
        const auto name = descriptor.name;
        const auto language = descriptor.language;
        auto execution = std::make_shared<script::ScriptExecutionResult>();
        macro_status_ = i18n_.format("macro.running", {name});
        macro_running_ = true;
        push_shell_state();

        const bool queued = queue_operation(
            i18n_.format("macro.running", {name}), true,
            [this, invocation = std::move(invocation), execution](
                std::stop_token stop) mutable {
                std::stop_callback stop_callback(stop, [this] {
                    const auto run = active_script_run_.load(std::memory_order_acquire);
                    if (run && script_host_) script_host_->cancel(run);
                });
                std::mutex deadline_mutex;
                std::condition_variable_any deadline_ready;
                const auto prompt_deadline = invocation.timeout
                    + std::chrono::milliseconds(100);
                std::jthread prompt_timeout(
                    [this, &deadline_mutex, &deadline_ready, prompt_deadline](
                        std::stop_token timer_stop) {
                        std::unique_lock lock(deadline_mutex);
                        const bool stopped = deadline_ready.wait_for(
                            lock, timer_stop, prompt_deadline,
                            [] { return false; });
                        if (stopped || timer_stop.stop_requested()) return;
                        {
                            std::lock_guard operation_lock(operation_mutex_);
                            operation_stop_source_.request_stop();
                        }
                        const auto run = active_script_run_.load(
                            std::memory_order_acquire);
                        if (run && script_host_) script_host_->cancel(run);
                    });
                *execution = script_host_->execute(invocation,
                    [this, stop](std::uint64_t run) {
                        active_script_run_.store(run, std::memory_order_release);
                        if (stop.stop_requested() && script_host_) {
                            script_host_->cancel(run);
                        }
                    });
                prompt_timeout.request_stop();
                active_script_run_.store(0, std::memory_order_release);
                platform::OperationResult result;
                result.total = 1;
                result.succeeded = execution->succeeded() ? 1 : 0;
                result.failed = execution->succeeded() ? 0 : 1;
                result.cancelled = execution->status == script::ExecutionStatus::Cancelled;
                return result;
            },
            [this, execution, name, language](platform::OperationResult) {
                macro_running_ = false;
                active_script_run_.store(0, std::memory_order_release);
                if (python_factory_refresh_pending_) {
                    python_factory_refresh_pending_ = false;
                    python_unavailable_ = false;
                    python_unavailable_error_.clear();
                    register_python_factory();
                    refresh_macros(false);
                }
                const bool python_initialization_failed =
                    language == script::ScriptLanguage::Python
                    && execution->status == script::ExecutionStatus::Failed
                    && script_host_
                    && !script_host_->is_initialized(script::ScriptLanguage::Python);
                if (python_initialization_failed) {
                    python_unavailable_ = true;
                    python_unavailable_error_ = execution->error;
                    refresh_macros(false);
                }
                std::string toast_message;
                switch (execution->status) {
                case script::ExecutionStatus::Succeeded: {
                    const auto value = script_value_text(execution->value);
                    macro_status_ = i18n_.format("macro.succeeded", {name});
                    toast_message = value.empty() ? macro_status_
                        : i18n_.format("macro.succeeded_result", {name, value});
                    break;
                }
                case script::ExecutionStatus::Cancelled:
                    macro_status_ = i18n_.format("macro.cancelled", {name});
                    toast_message = macro_status_;
                    break;
                case script::ExecutionStatus::TimedOut:
                    macro_status_ = i18n_.format("macro.timed_out", {name});
                    toast_message = macro_status_;
                    break;
                default:
                    macro_status_ = python_initialization_failed
                        ? i18n_.format("macro.python_unavailable",
                            {execution->error})
                        : i18n_.format("macro.failed",
                            {name, execution->error.empty()
                                ? i18n_.text("file.operation_failed")
                                : execution->error});
                    toast_message = macro_status_;
                    break;
                }
                show_toast(std::move(toast_message));
                push_shell_state();
            });
        if (!queued) {
            macro_running_ = false;
            macro_status_ = i18n_.text("status.operation_busy");
            push_shell_state();
        }
    }

    void cancel_operation()
    {
        {
            std::lock_guard lock(operation_mutex_);
            operation_stop_source_.request_stop();
        }
        const auto run = active_script_run_.load(std::memory_order_acquire);
        if (run && script_host_) {
            script_host_->cancel(run);
        }
        cancel_script_prompt();
        operation_cancellable_ = false;
        push_shell_state();
    }

    void cancel_script_prompt()
    {
        auto prompt = std::move(script_prompt_);
        if (!prompt) return;
        prompt->finish(false);
        if (dialog_kind_ == "script-input" || dialog_kind_ == "script-choose") {
            dialog_visible_ = false;
        }
    }

    void start_operation_worker()
    {
        operation_thread_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                PendingOperation operation;
                {
                    std::unique_lock lock(operation_mutex_);
                    operation_ready_.wait(lock, stop, [this] { return pending_operation_.has_value(); });
                    if (stop.stop_requested()) return;
                    operation = std::move(*pending_operation_);
                    pending_operation_.reset();
                }
                const auto operation_stop = operation_stop_source_.get_token();
                platform::OperationResult result;
                try {
                    result = operation.run(operation_stop);
                } catch (const std::exception &exception) {
                    result.failed = 1;
                    result.total = 1;
                    result.cancelled = operation_stop.stop_requested();
                    result.message = exception.what();
                } catch (...) {
                    result.failed = 1;
                    result.total = 1;
                    result.cancelled = operation_stop.stop_requested();
                    result.message = "file.operation_failed";
                }
                slint::invoke_from_event_loop([this, complete = std::move(operation.complete),
                                               result = std::move(result)]() mutable {
                    operation_active_.store(false, std::memory_order_release);
                    operation_show_timer_.stop();
                    operation_visible_ = false;
                    operation_cancellable_ = false;
                    push_shell_state();
                    complete(std::move(result));
                });
            }
        });
    }

    void report_operation_progress(platform::OperationProgress progress)
    {
        if (current_transfer_job_) {
            std::lock_guard lock(current_transfer_job_->mutex);
            current_transfer_job_->progress = std::move(progress);
            current_transfer_job_->has_progress = true;
            return;
        }
        slint::invoke_from_event_loop([this, progress = std::move(progress)] {
            if (!operation_active_.load(std::memory_order_acquire)) return;
            operation_indeterminate_ = progress.total_items == 0;
            if (progress.total_bytes && *progress.total_bytes > 0
                && progress.completed_bytes) {
                operation_progress_ = static_cast<float>(*progress.completed_bytes)
                    / static_cast<float>(*progress.total_bytes);
                operation_indeterminate_ = false;
            } else if (progress.total_items > 0) {
                operation_progress_ = static_cast<float>(progress.completed_items)
                    / static_cast<float>(progress.total_items);
            }
            operation_message_ = i18n_.format("status.operation_progress",
                {std::to_string(progress.completed_items),
                 std::to_string(progress.total_items),
                 path::to_utf8(progress.current_path.filename())});
            push_shell_state();
        });
    }

    bool queue_operation(std::string title, bool cancellable,
                         std::function<platform::OperationResult(std::stop_token)> work,
                         std::function<void(platform::OperationResult)> complete,
                         bool native_progress = false, bool concurrent = false)
    {
        if (native_progress || concurrent)
            return queue_transfer(std::move(title), cancellable, std::move(work),
                                  std::move(complete), native_progress);
        bool busy = false;
        {
            std::lock_guard lock(operation_mutex_);
            if (pending_operation_ || operation_active_.load(std::memory_order_acquire)) {
                busy = true;
            } else {
                operation_stop_source_ = std::stop_source{};
                operation_active_.store(true, std::memory_order_release);
                pending_operation_ = PendingOperation{std::move(work), std::move(complete)};
            }
        }
        if (busy) {
            show_toast(i18n_.text("status.operation_busy"));
            return false;
        }
        operation_title_ = std::move(title);
        operation_message_ = i18n_.text("status.operation_preparing");
        operation_progress_ = 0;
        operation_indeterminate_ = true;
        operation_cancellable_ = cancellable;
        operation_visible_ = false;
        operation_show_timer_.stop();
#if defined(_WIN32)
        // The Shell provides accurate recursive totals, throughput and ETA.
        // Do not overlay a second window or disable the browsing window.
        if (native_progress) {
            operation_ready_.notify_one();
            return true;
        }
#endif
        // Match Explorer: quick transfers complete silently without flashing
        // a progress window. Longer work still gets progress and cancel
        // controls after a short grace period.
        operation_show_timer_.start(slint::TimerMode::SingleShot,
            std::chrono::milliseconds(450), [this] {
                if (!operation_active_.load(std::memory_order_acquire)) return;
                operation_visible_ = true;
                push_shell_state();
            });
        operation_ready_.notify_one();
        return true;
    }

    void operation_finished(int pane, platform::OperationResult result)
    {
        if (result.first_failure) {
            if (result.total > 1 || result.failed > 1 || result.succeeded > 0) {
                auto &failure = *result.first_failure;
                failure.reason = i18n_.text(failure.reason) + "\n" + i18n_.format("file.details.first",
                    {std::to_string(result.succeeded), std::to_string(result.failed), std::to_string(result.skipped)});
            }
            report_file_error(pane, std::move(*result.first_failure));
        } else if (result.message.starts_with("history.")) {
            show_toast(i18n_.text(result.message));
        } else if (result.cancelled) {
            show_toast(i18n_.format("status.operation_cancelled",
                {std::to_string(result.succeeded)}));
        } else if (!result.message.empty() && result.failed) {
            show_toast(i18n_.text(result.message));
        } else if (result.failed || result.skipped) {
            show_toast(i18n_.format("status.operation_summary",
                {std::to_string(result.succeeded), std::to_string(result.failed),
                 std::to_string(result.skipped)}));
        } else {
            show_toast(i18n_.format("status.operation_done", {std::to_string(result.succeeded)}));
        }
        // Completion may arrive after the user changed tabs or started naming
        // a new item. Never discard that tab's selection, position or editor.
        auto *tab = active_tab(pane);
        if (tab && !tab->search_mode) {
            if (inline_rename_pane_ == pane) {
                watch_states_[pane].rescan = true;
                schedule_watch_update(pane, watch_states_[pane].generation);
            } else {
                if (const auto dispatch = watch_states_[pane].dispatch) {
                    std::lock_guard lock(dispatch->mutex);
                    dispatch->sizes.clear();
                    ++dispatch->epoch;
                }
                scan_active_tab(pane, true);
            }
        }
    }

    void update_transfer_view()
    {
        transfer_rows_.clear();
        for (auto &[id, job] : transfer_jobs_) {
#if defined(_WIN32)
            if (job->native_progress) continue;
#endif
            if (Clock::now() - job->started < std::chrono::milliseconds(450)) continue;
            TransferInfo row{};
            row.id = std::to_string(id);
            row.title = job->title;
            row.cancellable = job->cancellable && !job->worker.get_stop_token().stop_requested();
            row.message = i18n_.text("status.operation_preparing");
            row.indeterminate = true;
            {
                std::lock_guard lock(job->mutex);
                const auto &progress = job->progress;
                if (job->has_progress) {
                    row.message = i18n_.format("status.operation_progress",
                        {std::to_string(progress.completed_items), std::to_string(progress.total_items),
                         path::to_utf8(progress.current_path.filename())});
                    if (progress.total_bytes && *progress.total_bytes && progress.completed_bytes) {
                        row.progress = static_cast<float>(*progress.completed_bytes) / *progress.total_bytes;
                        row.indeterminate = false;
                    } else if (progress.total_items) {
                        row.progress = static_cast<float>(progress.completed_items) / progress.total_items;
                        row.indeterminate = false;
                    }
                    row.progress = std::clamp(row.progress, 0.0f, 1.0f);
                }
            }
            transfer_rows_.push_back(std::move(row));
        }
        if (transfer_jobs_.empty()) transfer_timer_.stop();
        bool same_jobs = transfer_model_->row_count() == transfer_rows_.size();
        for (std::size_t i = 0; same_jobs && i < transfer_rows_.size(); ++i)
            same_jobs = transfer_model_->row_data(i)->id == transfer_rows_[i].id;
        if (!same_jobs) transfer_model_->set_vector(transfer_rows_);
        else for (std::size_t i = 0; i < transfer_rows_.size(); ++i) {
            const auto previous = *transfer_model_->row_data(i);
            const auto &row = transfer_rows_[i];
            if (previous.message != row.message || previous.progress != row.progress
                || previous.indeterminate != row.indeterminate || previous.cancellable != row.cancellable)
                transfer_model_->set_row_data(i, row);
        }
        push_shell_state();
    }

    bool queue_transfer(std::string title, bool cancellable,
                        std::function<platform::OperationResult(std::stop_token)> work,
                        std::function<void(platform::OperationResult)> complete,
                        bool native_progress)
    {
        const auto id = ++next_transfer_id_;
        auto job = std::make_unique<TransferJob>();
        job->title = std::move(title);
        job->cancellable = cancellable;
        job->native_progress = native_progress;
        auto *state = job.get();
        transfer_jobs_.emplace(id, std::move(job));
        const auto alive = bookmark_async_alive_;
        state->worker = std::jthread([this, id, state, alive, work = std::move(work),
                                     complete = std::move(complete)](std::stop_token stop) mutable {
            current_transfer_job_ = state;
            platform::OperationResult result;
            try { result = work(stop); }
            catch (const std::exception &error) { result.failed = result.total = 1; result.message = error.what(); }
            catch (...) { result.failed = result.total = 1; result.message = "file.operation_failed"; }
            result.cancelled = result.cancelled || stop.stop_requested();
            current_transfer_job_ = nullptr;
            if (!alive->load()) return;
            slint::invoke_from_event_loop([this, id, alive, complete = std::move(complete),
                                           result = std::move(result)]() mutable {
                if (!alive->load()) return;
                transfer_jobs_.erase(id);
                update_transfer_view();
                complete(std::move(result));
            });
        });
        if (!transfer_timer_.running()) transfer_timer_.start(slint::TimerMode::Repeated,
            std::chrono::milliseconds(100), [this] { update_transfer_view(); });
        return true;
    }

    void check_hot_reload()
    {
        std::error_code ec;
        const auto theme_time = std::filesystem::last_write_time(current_theme_.source, ec);
        if (!ec && theme_time != theme_mtime_) {
            load_theme();
            apply_theme_to_views();
        }
        ec.clear();
        const auto language_time = std::filesystem::last_write_time(i18n_.source(), ec);
        if (!ec && language_time != language_mtime_) {
            std::string error;
            i18n_.load(i18n_.language(), error);
            language_mtime_ = language_time;
            ++translation_revision_;
            for (int pane = 0; pane < 4; ++pane) update_pane_view(pane);
            push_shell_state();
        }
    }

    bool save_settings(std::string *reported_error = nullptr)
    {
        settings_.panes.clear();
        for (const auto &pane : panes_) {
            PaneSettings saved;
            saved.active_tab = static_cast<int>(pane.active_index());
            saved.sidebar_visible = sidebar_states_[pane.index()].visible;
            saved.sidebar_mode = sidebar_states_[pane.index()].mode;
            saved.sidebar_width = sidebar_states_[pane.index()].width;
            for (const auto &tab : pane.tabs()) {
                const auto directory = tab.search_mode && !tab.search_origin.empty()
                    ? tab.search_origin : tab.directory;
                saved.tabs.push_back({path::to_utf8(directory), tab.search_mode
                    ? tab.search_origin_filter : tab.filter, tab.pinned, tab.color});
            }
            settings_.panes.push_back(std::move(saved));
        }
        if (app_ && (settings_.remember_window_size || settings_.remember_window_position)) {
            if (const auto bounds = native_window_bounds()) {
                if (settings_.remember_window_size) {
                    settings_.window_width = static_cast<int>(bounds->first.width);
                    settings_.window_height = static_cast<int>(bounds->first.height);
                }
                if (settings_.remember_window_position) {
                    settings_.window_x = bounds->second.x;
                    settings_.window_y = bounds->second.y;
                }
            }
        }
        std::string error;
        auto persisted = settings_;
        if (bookmark_organizer_backup_) persisted.bookmarks = *bookmark_organizer_backup_;
        const bool saved = settings_store_.save_changes(saved_settings_, persisted,
                                                       !options_.new_window, error);
        if (saved) saved_settings_ = persisted;
        if (reported_error) {
            *reported_error = std::move(error);
        }
        return saved;
    }

    slint::Timer qa_timer_;
    int qa_step_ = 0;
    int qa_ticks_ = 0;
    int qa_exit_code_ = 0;
    LaunchOptions options_;
    StartupTrace trace_;
    const std::thread::id ui_thread_id_ = std::this_thread::get_id();
    mutable std::atomic<bool> ui_available_{true};
    std::filesystem::path executable_directory_;
    std::filesystem::path resource_directory_;
    std::filesystem::path user_directory_;
    std::optional<std::filesystem::path> shell_rename_path_;
    SettingsStore settings_store_;
    Settings settings_;
    Settings saved_settings_;
    std::string settings_warning_;
    KeyBindings key_bindings_;
    ThemeLoader theme_loader_;
    I18n i18n_;
    ThemeData current_theme_;
    std::filesystem::file_time_type theme_mtime_{};
    std::filesystem::file_time_type language_mtime_{};
    std::unique_ptr<LatestTaskWorker> update_check_worker_;
    std::optional<update::Metadata> available_update_;
    std::optional<UpdateResultNotice> pending_update_result_;
    update::Distribution update_distribution_ = update::Distribution::Unknown;
    std::filesystem::path update_work_directory_;
    std::uint64_t update_generation_ = 0;
    bool update_check_started_ = false;
    bool update_check_running_ = false;
    bool update_prompt_pending_ = false;
    bool update_dialog_shown_ = false;
    bool update_prompt_qa_ = false;
    bool update_download_running_ = false;
    bool update_handoff_launched_ = false;

    std::array<PaneModel, 4> panes_;
    std::array<ScanWorker, 4> scanners_;
    std::array<SearchEngine, 4> searches_;
    std::array<GrepEngine, 4> greps_;
    std::array<std::unique_ptr<FsWatcher>, 4> watchers_;
    std::array<std::deque<ParkedWatch>, 4> parked_watches_;
    std::array<std::uint64_t, 4> size_request_epochs_{};
    std::array<ScanState, 4> scan_states_{};
    std::array<ScanState, 4> search_states_{};
    std::array<ScanState, 4> grep_states_{};
    std::array<ScanState, 4> directory_size_states_{};
    std::array<std::uint64_t, 4> directory_size_revisions_{};
    std::array<DirectorySizeRequestRange, 4> directory_size_requests_{};
    std::array<std::size_t, 4> directory_size_remaining_{};
    std::unique_ptr<DirectorySizeWorker> directory_size_worker_;
    std::array<bool, 4> directory_size_sort_pending_{};
    Clock::time_point directory_size_sort_time_{};
    bool directory_sizes_enabled_ = false;
    std::array<WatchState, 4> watch_states_{};
    std::array<std::string, 4> type_prefix_;
    std::array<Clock::time_point, 4> type_time_{};
    int inline_rename_pane_ = -1;
    int inline_rename_row_ = -1;
    std::uint64_t inline_rename_tab_ = 0;
    std::filesystem::path inline_rename_path_;
    std::string inline_rename_name_;
    std::string inline_rename_draft_;
    bool inline_rename_submitted_ = false;
    std::unordered_map<std::string, Clock::time_point> renamed_sources_;
    std::deque<std::string> renamed_source_order_;
    int inline_rename_select_length_ = 0;
    int inline_rename_token_ = 0;
    std::array<bool, 4> pointer_rename_candidate_{};
    std::array<int, 4> file_reveal_tokens_{};
    std::array<int, 4> file_view_tokens_{};
    std::array<std::uint64_t, 4> displayed_file_tabs_{};
    struct PendingShellSelection {
        std::uint64_t tab_id = 0;
        std::filesystem::path folder;
        std::vector<std::pair<std::filesystem::path, unsigned>> items;
    };
    std::array<PendingShellSelection, 4> pending_shell_selections_;
#if defined(_WIN32)
    std::shared_ptr<std::atomic_bool> default_filer_status_ =
        std::make_shared<std::atomic_bool>(false);
    std::shared_ptr<std::atomic_uint64_t> default_filer_status_generation_ =
        std::make_shared<std::atomic_uint64_t>(0);
    std::unique_ptr<LatestTaskWorker> default_filer_status_worker_;
    slint::Timer default_filer_refresh_timer_;
    std::array<Microsoft::WRL::ComPtr<platform::ShellWindow>, 4> shell_windows_;
    std::array<std::uint64_t, 4> shell_window_tab_ids_{};
    std::array<std::filesystem::path, 4> shell_window_folders_;
    slint::Timer shell_window_timer_;
    std::array<std::unique_ptr<LatestTaskWorker>, 4> shell_location_workers_;
    std::array<std::filesystem::path, 4> shell_location_requests_;
    std::array<std::uint64_t, 4> shell_location_generations_{};
#endif
    std::array<bool, 4> last_pointer_click_control_{};
    std::array<std::uint64_t, 4> last_pointer_click_tab_{};
    std::array<std::string, 4> last_pointer_click_identity_{};
    std::array<Clock::time_point, 4> last_pointer_click_time_{};
    std::array<float, 4> last_pointer_click_x_{};
    std::array<float, 4> last_pointer_click_y_{};
    std::array<bool, 4> pointer_press_was_selected_{};
    std::array<int, 4> pointer_press_row_{{-1, -1, -1, -1}};
    std::array<std::string, 4> pointer_identity_;

    std::shared_ptr<slint::VectorModel<PaneData>> pane_view_model_;
#if defined(__APPLE__)
    struct PendingFinderOpen {
        int pane;
        std::uint64_t tab_id;
        std::filesystem::path folder;
        platform::FinderOpenCompletion completion;
        Clock::time_point deadline;
    };
    std::vector<PendingFinderOpen> pending_finder_opens_;
    std::shared_ptr<std::atomic_bool> finder_bridge_alive_ = std::make_shared<std::atomic_bool>(true);
    std::unique_ptr<platform::FinderOpenServer> finder_open_server_;
    std::unique_ptr<LatestTaskWorker> finder_service_worker_;
    std::optional<bool> finder_bridge_requested_;
    platform::FinderBridgeStatus finder_bridge_status_;
    slint::Timer finder_bridge_timer_;
#endif
    std::shared_ptr<slint::VectorModel<SettingRow>> settings_rows_model_;
    std::unordered_map<std::string, int> settings_category_counts_;
    std::shared_ptr<slint::VectorModel<MacroRow>> macro_rows_model_;
    std::shared_ptr<slint::VectorModel<MacroMenuItem>> macro_menu_flat_model_;
    std::shared_ptr<slint::VectorModel<MacroMenuGroup>> macro_menu_group_model_;
    std::shared_ptr<slint::VectorModel<MacroMenuItem>> native_menu_macro_flat_model_;
    std::shared_ptr<slint::VectorModel<MacroMenuGroup>> native_menu_macro_group_model_;
    std::shared_ptr<slint::VectorModel<MacroMenuEdit>> macro_menu_edit_model_;
    std::shared_ptr<slint::VectorModel<MacroMenuTreeRow>> macro_menu_tree_model_;
    std::vector<std::string> macro_menu_tree_ids_;
    std::string macro_menu_tree_selected_id_;
    int macro_menu_tree_selected_ = -1;
    std::shared_ptr<slint::VectorModel<ColumnInfo>> column_model_;
    std::shared_ptr<slint::VectorModel<ColumnInfo>> column_settings_model_;
    std::shared_ptr<slint::VectorModel<BookmarkOrganizerRow>> bookmark_organizer_model_;
    std::vector<std::string> bookmark_organizer_ids_;
    std::array<std::shared_ptr<LazyRowsModel<FileRow>>, 4> row_models_;
    std::array<std::string, 4> sidebar_view_keys_;
    std::array<std::unique_ptr<LatestTaskWorker>, 4> sidebar_workers_;
    std::array<std::uint64_t, 4> sidebar_generations_{};
    std::array<bool, 4> sidebar_focus_pending_{};
    std::array<std::unique_ptr<LatestTaskWorker>, 4> navigation_workers_;
    std::weak_ptr<NetworkConnect> network_connection_;
    std::array<std::uint64_t, 4> navigation_generations_{};
    std::array<std::uint64_t, 4> navigation_pending_tabs_{};
    std::uint64_t bookmark_model_revision_ = 0;
    std::array<std::optional<std::filesystem::path>, 4> sidebar_action_path_;
    std::vector<std::filesystem::path> cut_paths_;
#if defined(_WIN32)
    DWORD clipboard_sequence_ = 0;
    HANDLE single_instance_mutex_ = nullptr;
    bool single_instance_is_primary_ = false;
    std::jthread single_instance_server_;
#endif
    bool single_instance_should_exit_ = false;
    std::array<std::shared_ptr<slint::VectorModel<TabInfo>>, 4> tab_models_;
    std::array<std::shared_ptr<slint::VectorModel<Crumb>>, 4> crumb_models_;
    std::array<std::filesystem::path, 4> crumb_directories_;
    std::array<int, 4> address_reset_tokens_{};
    std::shared_ptr<slint::VectorModel<BookmarkInfo>> bookmark_model_;
    std::shared_ptr<slint::VectorModel<DriveInfo>> drive_model_;
    std::shared_ptr<slint::VectorModel<DriveInfo>> removable_drive_model_;
    std::shared_ptr<slint::VectorModel<DriveInfo>> native_menu_removable_drive_model_;
    std::uint64_t native_menu_source_revision_ = 1;
    std::uint64_t native_menu_applied_revision_ = 0;
    int native_menu_pane_count_ = 1;
    int native_menu_translation_revision_ = 0;
    bool native_menu_drive_bar_visible_ = true;
    bool native_menu_bookmark_bar_visible_ = true;
    bool native_menu_loop_active_ = false;
    bool native_menu_sync_pending_ = false;
    std::uint64_t native_menu_mode_generation_ = 0;
    std::vector<std::filesystem::path> drive_paths_;
    std::vector<platform::RemovableDrive> removable_drives_;
    std::array<std::shared_ptr<slint::VectorModel<SidebarEntry>>, 4> sidebar_models_;
    std::array<SidebarState, 4> sidebar_states_;
    std::array<ThumbnailRange, 4> thumbnail_ranges_{};
    std::shared_ptr<FileIconCache> file_type_icon_cache_ = std::make_shared<FileIconCache>(platform::load_file_type_icon);
    std::unique_ptr<LatestTaskWorker> file_type_icon_worker_;
    std::unordered_map<std::string, slint::Image> file_type_icon_images_;
    std::deque<std::string> file_type_icon_order_;
    std::array<std::tuple<std::uint64_t, std::uint64_t, std::size_t>, 4> image_layouts_{};
    std::unique_ptr<ThumbnailWorker> thumbnail_worker_;
    std::unordered_map<std::string, slint::Image> thumbnail_images_;
    std::deque<std::string> thumbnail_cache_order_;
    std::array<bool, 4> thumbnail_view_pending_{};
    bool thumbnail_view_update_scheduled_ = false;
    struct CachedItemIcon {
        slint::Image image;
        std::uint64_t request = 0;
        std::uint64_t last_use = 0;
    };
    std::unordered_map<std::filesystem::path, CachedItemIcon> folder_icons_;
    std::unique_ptr<ThumbnailWorker> folder_icon_worker_;
    slint::Timer folder_icon_update_timer_;
    std::uint64_t folder_icon_clock_ = 0;
    int folder_icon_revision_ = 0;
    slint::Image folder_icon_;
    std::unique_ptr<LatestTaskWorker> drive_metadata_worker_;
    std::uint64_t drive_metadata_generation_ = 0;
#if defined(_WIN32)
    BookmarkDragGhost bookmark_drag_ghost_;
    BookmarkDragGhost bookmark_drop_highlight_;
#endif

    std::optional<slint::ComponentHandle<SplashWindow>> splash_;
    std::optional<slint::ComponentHandle<MainWindow>> app_;
    std::optional<slint::ComponentHandle<ColumnSettingsDialog>> column_settings_window_;
    std::optional<slint::ComponentHandle<SettingsDialog>> settings_window_;
    std::optional<slint::ComponentHandle<FolderOptionsDialog>> folder_options_window_;
    std::optional<slint::ComponentHandle<MacroDialog>> macro_window_;
    std::optional<slint::ComponentHandle<BookmarkOrganizerDialog>> bookmark_organizer_window_;
    std::optional<slint::ComponentHandle<BookmarkPropertiesDialog>> bookmark_properties_window_;
    std::optional<slint::ComponentHandle<IconPickerDialog>> icon_picker_window_;
    std::unordered_map<std::string, std::size_t> macro_gesture_lookup_;
    mutable BundledIconCatalog material_icons_;
    std::unique_ptr<LatestTaskWorker> icon_download_worker_;
    std::stop_source icon_download_stop_;
    int icon_download_active_ = -1;
    std::array<std::string, 2> icon_download_status_;
    mutable BundledIconCatalog openmoji_icons_{IconCollection::OpenMoji};
    mutable bool openmoji_icons_attempted_ = false;
    mutable std::string openmoji_icons_error_;
    mutable bool material_icons_attempted_ = false;
    mutable std::string material_icons_error_;
    mutable std::unordered_map<std::string, slint::Image> material_icon_images_;
    bool icon_picker_visible_ = false;
    bool icon_picker_owner_disabled_ = false;
    bool icon_picker_macro_ = false;
    std::string icon_picker_owner_id_;
    std::string icon_picker_selected_;
    std::string icon_picker_status_;
    std::string icon_picker_query_;
    int icon_picker_collection_ = 0;
    int icon_picker_category_ = 0;
    int icon_picker_variant_ = 0;
    int icon_picker_sort_ = 0;
    std::shared_ptr<slint::VectorModel<MaterialIconGridRow>> icon_picker_rows_model_
        = std::make_shared<slint::VectorModel<MaterialIconGridRow>>();
    std::optional<slint::ComponentHandle<DialogOverlay>> dialog_window_;
    std::optional<slint::ComponentHandle<OperationOverlay>> operation_window_;
    slint::Timer startup_stage_timer_;
    slint::Timer splash_position_timer_;
    slint::Timer splash_hide_timer_;
    std::exception_ptr startup_error_;
    Clock::time_point startup_started_{};
    bool had_modal_window_ = false;
    std::vector<platform::FileDropTargetRegistration> native_drop_targets_;
    void *native_drop_window_ = nullptr;
    std::optional<FileDropHit> native_drop_hit_;
    std::uint64_t native_drop_tab_hover_id_ = 0;
    int native_drop_tab_hover_pane_ = -1;
    Clock::time_point native_drop_tab_hover_since_{};
    std::string native_drop_hover_path_;
    int native_drop_hover_pane_ = -1;
    Clock::time_point native_drop_hover_since_{};
    bool outbound_right_drag_ = false;
    bool outbound_bookmark_only_ = false;
    std::vector<ViewAccess> views_;
#if defined(_WIN32)
    HWND icon_window_ = nullptr;
    std::function<void(bool)> native_menu_mode_callback(HWND window)
    {
        if (!app_ || window != static_cast<HWND>((*app_)->window().win32_hwnd())) {
            return {};
        }
        return [this](bool active) { native_menu_mode_changed(active); };
    }

    void update_native_window_chrome(HWND window, const ThemeData &theme)
    {
        if (!window) return;
        auto found = std::find_if(wheel_speed_filters_.begin(), wheel_speed_filters_.end(),
            [window](const auto &filter) { return filter->window() == window; });
        if (found == wheel_speed_filters_.end()) {
            wheel_speed_filters_.push_back(std::make_unique<NativeWindowFilter>(
                window, settings_.scroll_speed, native_menu_mode_callback(window)));
            found = std::prev(wheel_speed_filters_.end());
        }
        std::optional<platform::NativeChromeColors> colors;
        if (theme.colors.contains("titlebar.bg")) {
            const auto native_color = [&theme](const char *key, const char *fallback) {
                const auto color = theme_color(theme, key, theme_color(theme, fallback));
                return RGB(color.red(), color.green(), color.blue());
            };
            colors = platform::NativeChromeColors{
                native_color("titlebar.bg", "window.bg"),
                native_color("titlebar.text", "text.primary"),
                native_color("menubar.bg", "toolbar.bg"),
                native_color("menubar.hover", "list.row.hover"),
                native_color("menubar.disabled", "text.muted")};
        }
        (*found)->set_chrome(colors);
    }

    void install_native_window_filters()
    {
        std::erase_if(wheel_speed_filters_, [](const auto &filter) { return !filter->window(); });
        std::vector<HWND> windows;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
            reinterpret_cast<std::vector<HWND> *>(data)->push_back(window);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&windows));
        for (const auto window : windows) {
            if (std::none_of(wheel_speed_filters_.begin(), wheel_speed_filters_.end(),
                [window](const auto &filter) { return filter->window() == window; })) {
                wheel_speed_filters_.push_back(std::make_unique<NativeWindowFilter>(
                    window, settings_.scroll_speed, native_menu_mode_callback(window)));
                update_native_window_chrome(window, current_theme_);
            }
        }
        NativeWindowFilter::recover_taskbar(windows);
    }
    std::vector<std::unique_ptr<NativeWindowFilter>> wheel_speed_filters_;
#endif

    int active_pane_ = 0;
    int translation_revision_ = 1;
    std::shared_ptr<ApplicationServices> application_services_;
    std::shared_ptr<script::ObjectModel> script_objects_;
    std::unique_ptr<script::ScriptHost> script_host_;
    std::unique_ptr<script::MacroRegistry> macro_registry_;
    script::MacroRegistrySnapshot macro_snapshot_;
    std::vector<std::optional<KeyStroke>> macro_shortcuts_;
    std::unordered_map<std::string, std::size_t> macro_shortcut_lookup_;
    std::atomic<std::uint64_t> active_script_run_{0};
    bool macro_visible_ = false;
    bool macro_running_ = false;
    bool python_unavailable_ = false;
    bool python_factory_refresh_pending_ = false;
    int macro_selected_ = -1;
    std::string macro_title_;
    std::string macro_status_;
    std::string python_unavailable_error_;
    bool settings_visible_ = false;
    std::optional<std::array<bool, 3>> folder_options_draft_;
    int folder_options_revision_ = 0;
    std::string settings_title_;
    bool default_filer_change_pending_ = false;
    std::optional<Settings> settings_draft_;
    bool column_settings_visible_ = false;
    int column_settings_selected_ = -1;
    int column_settings_pane_ = 0;
    std::optional<std::vector<ColumnSettings>> column_settings_draft_;
    std::optional<std::vector<ColumnSettings>> column_settings_clipboard_;
    bool bookmark_organizer_visible_ = false;
    std::string bookmark_transfer_status_;
    std::shared_ptr<std::atomic_bool> bookmark_async_alive_ = std::make_shared<std::atomic_bool>(true);
    std::shared_ptr<std::mutex> bookmark_async_dispatch_mutex_ = std::make_shared<std::mutex>();
    std::unique_ptr<LatestTaskWorker> bookmark_import_worker_;
    std::unique_ptr<LatestTaskWorker> bookmark_metadata_worker_;
    std::unordered_map<std::string, BookmarkMetadata> bookmark_metadata_;
    std::uint64_t bookmark_import_generation_ = 0;
    std::uint64_t bookmark_metadata_generation_ = 0;
    bool bookmark_import_busy_ = false;

    int bookmark_organizer_selected_ = -1;
    int bookmark_organizer_pane_ = 0;
    std::optional<std::vector<BookmarkSettings>> bookmark_organizer_backup_;
    bool bookmark_properties_visible_ = false;
    int bookmark_properties_pane_ = 0;
    std::string bookmark_properties_id_;
    std::string bookmark_properties_name_;
    bool bookmark_properties_show_name_ = true;
    std::string bookmark_properties_icon_;
    std::string bookmark_properties_type_ = "folder";
    std::string bookmark_properties_path_;
    std::string bookmark_properties_arguments_;
    bool bookmark_properties_administrator_ = false;
    slint::Image bookmark_properties_preview_icon_;
    bool dialog_visible_ = false;
    bool dialog_input_visible_ = false;
    int dialog_pane_ = 0;
    std::deque<std::pair<int, platform::FileFailure>> file_errors_;
    std::shared_ptr<slint::VectorModel<FileErrorDetail>> file_error_model_ = std::make_shared<slint::VectorModel<FileErrorDetail>>();
    std::shared_ptr<std::atomic_bool> file_error_alive_ = std::make_shared<std::atomic_bool>(true);
    std::unique_ptr<LatestTaskWorker> file_error_worker_;
    std::uint64_t file_error_generation_ = 0;
    std::vector<platform::FileUser> file_error_users_;
    platform::FileFailure file_error_failure_;
    bool file_quit_pending_ = false;
    std::string dialog_kind_;
    std::string dialog_title_;
    std::string dialog_message_;
    std::string dialog_input_;
    std::string dialog_secondary_input_;
    std::string dialog_secondary_placeholder_;
    std::string dialog_option_label_;
    bool dialog_secondary_visible_ = false;
    bool dialog_option_visible_ = false;
    bool dialog_option_checked_ = false;
    std::shared_ptr<ScriptPromptState> script_prompt_;
    int dialog_tab_index_ = -1;
    std::string dialog_bookmark_id_;
    std::string pending_bookmark_parent_;
    std::size_t bookmark_sequence_ = 0;
    std::optional<RenamePreview> pending_rename_preview_;
    bool toast_visible_ = false;
    std::string toast_text_;

    std::mutex operation_mutex_;
    static inline thread_local TransferJob *current_transfer_job_ = nullptr;
    std::map<std::uint64_t, std::unique_ptr<TransferJob>> transfer_jobs_;
    std::vector<TransferInfo> transfer_rows_;
    std::shared_ptr<slint::VectorModel<TransferInfo>> transfer_model_ =
        std::make_shared<slint::VectorModel<TransferInfo>>();
    std::uint64_t next_transfer_id_ = 0;
    slint::Timer transfer_timer_;
    std::condition_variable_any operation_ready_;
    std::optional<PendingOperation> pending_operation_;
    std::jthread operation_thread_;
    std::atomic<bool> operation_active_{false};
    std::stop_source operation_stop_source_;
    bool operation_visible_ = false;
    bool operation_cancellable_ = false;
    bool operation_indeterminate_ = true;
    float operation_progress_ = 0.0f;
    std::string operation_title_;
    std::string operation_message_;

    slint::Timer initial_scan_timer_;
    slint::Timer rename_click_timer_;
    slint::Timer native_drop_timer_;
    slint::Timer modifier_timer_;
#if defined(_WIN32)
    slint::Timer wheel_speed_timer_;
#endif
    slint::Timer hot_reload_timer_;
    slint::Timer drive_refresh_timer_;
    slint::Timer system_drive_refresh_timer_;
    slint::Timer system_folder_options_timer_;
    int system_folder_options_poll_count_ = 0;
    slint::Timer toast_timer_;
    slint::Timer screenshot_timer_;
    slint::Timer thumbnail_resume_timer_;
    slint::Timer visible_images_timer_;
    slint::Timer thumbnail_view_timer_;
    slint::Timer directory_size_timer_;
    std::array<slint::Timer, 4> directory_size_viewport_timers_;
    slint::Timer window_size_timer_;
    slint::Timer startup_window_size_timer_;
    slint::Timer operation_show_timer_;
    slint::Timer update_start_timer_;
    slint::Timer update_prompt_timer_;
    slint::Timer update_result_timer_;
    std::optional<slint::PhysicalSize> last_observed_window_size_;
    std::optional<slint::PhysicalSize> last_saved_window_size_;
    Clock::time_point window_size_changed_at_{};
    std::optional<slint::PhysicalPosition> last_observed_window_position_;
    std::optional<slint::PhysicalPosition> last_saved_window_position_;
    Clock::time_point window_position_changed_at_{};
    std::array<slint::Timer, 4> watch_refresh_timers_;
    std::array<slint::Timer, 4> marquee_selection_timers_;
    int native_drop_attempts_ = 0;
};

namespace {

int pane_index(script::ObjectId pane)
{
    return pane >= 1 && pane <= 4 ? static_cast<int>(pane - 1) : -1;
}

std::int64_t safe_int64(std::uintmax_t value)
{
    return value > static_cast<std::uintmax_t>(
                       std::numeric_limits<std::int64_t>::max())
        ? std::numeric_limits<std::int64_t>::max()
        : static_cast<std::int64_t>(value);
}

std::int64_t unix_milliseconds(std::filesystem::file_time_type value)
{
    const auto system_value = std::chrono::time_point_cast<std::chrono::milliseconds>(
        value - std::filesystem::file_time_type::clock::now()
        + std::chrono::system_clock::now());
    return system_value.time_since_epoch().count();
}

script::FileRecord to_file_record(const FileEntry &entry)
{
    script::FileRecord record;
    record.path = path::to_utf8(entry.path);
    record.name = entry.name;
    record.extension = entry.extension;
    record.directory = entry.directory;
    record.size = entry.size;
    record.modified_unix_ms = unix_milliseconds(entry.modified);
    record.attributes.emplace("symlink", entry.symlink);
    record.attributes.emplace("hidden", entry.hidden);
    record.attributes.emplace("readOnly", entry.read_only);
    if (entry.grep_result) {
        record.attributes.emplace("line", static_cast<std::int64_t>(entry.line));
        record.attributes.emplace("column",
                                  static_cast<std::int64_t>(entry.byte_column));
        record.attributes.emplace("excerpt", entry.excerpt);
    }
    return record;
}

std::optional<bool> option_bool(const script::ValueObject &options,
                                std::string_view key)
{
    const auto found = options.find(key);
    if (found == options.end()) return std::nullopt;
    if (const auto value = std::get_if<bool>(&found->second.data)) return *value;
    return std::nullopt;
}

std::optional<std::string> option_string(const script::ValueObject &options,
                                         std::string_view key)
{
    const auto found = options.find(key);
    if (found == options.end()) return std::nullopt;
    if (const auto value = std::get_if<std::string>(&found->second.data)) return *value;
    return std::nullopt;
}

platform::CollisionPolicy collision_policy(const script::ValueObject &options)
{
    const auto value = option_string(options, "collision").value_or("ask");
    if (value == "replace") return platform::CollisionPolicy::Replace;
    if (value == "keepBoth" || value == "keep-both") {
        return platform::CollisionPolicy::KeepBoth;
    }
    if (value == "skip") return platform::CollisionPolicy::Skip;
    return platform::CollisionPolicy::Ask;
}

script::ActionResult operation_action(platform::OperationResult result)
{
    script::ValueObject value;
    value.emplace("succeeded", static_cast<std::int64_t>(result.succeeded));
    value.emplace("failed", static_cast<std::int64_t>(result.failed));
    value.emplace("skipped", static_cast<std::int64_t>(result.skipped));
    value.emplace("total", static_cast<std::int64_t>(result.total));
    value.emplace("cancelled", result.cancelled);
    if (result.completed_bytes) {
        value.emplace("completedBytes", safe_int64(*result.completed_bytes));
    }
    if (result.total_bytes) {
        value.emplace("totalBytes", safe_int64(*result.total_bytes));
    }
    script::ActionResult action;
    action.success = !result.cancelled && result.failed == 0;
    action.value = std::move(value);
    if (!action.success) {
        action.error = !result.message.empty() ? std::move(result.message)
            : result.cancelled ? "operation cancelled"
                               : "one or more file operations failed";
    }
    return action;
}

std::optional<std::string> value_string(const script::Value &value)
{
    if (const auto text = std::get_if<std::string>(&value.data)) return *text;
    return std::nullopt;
}

std::optional<std::int64_t> value_integer(const script::Value &value)
{
    if (const auto integer = std::get_if<std::int64_t>(&value.data)) return *integer;
    return std::nullopt;
}

std::optional<bool> value_boolean(const script::Value &value)
{
    if (const auto boolean = std::get_if<bool>(&value.data)) return *boolean;
    return std::nullopt;
}

} // namespace

ApplicationServices::ApplicationServices(Controller &controller) noexcept
    : controller_(controller)
{
}

std::string ApplicationServices::version() const
{
    return PBFILER_VERSION;
}

script::ActionResult ApplicationServices::execute_command(
    std::string_view command, const script::ValueObject &arguments,
    const script::ExecutionControl &control)
{
    control.throw_if_interrupted();
    const std::string requested(command);
    int pane = controller_.active_pane_;
    if (const auto found = arguments.find("pane"); found != arguments.end()) {
        if (const auto value = value_integer(found->second)) {
            const auto requested_pane = pane_index(static_cast<script::ObjectId>(*value));
            if (requested_pane >= 0) pane = requested_pane;
        }
    }
    try {
        return controller_.invoke_ui([this, pane, requested] {
            if (!controller_.valid_pane(pane)
                || pane >= controller_.settings_.pane_count) {
                return script::ActionResult::failure("pane does not exist");
            }
            bool handled = controller_.dispatch_command(pane, requested);
            if (!handled && requested.starts_with("app.")) {
                controller_.perform_action(pane, requested);
                handled = requested == "app.theme" || requested == "app.language"
                    || requested == "app.settings" || requested == "app.macros"
                    || requested == "app.macro-help" || requested == "app.about";
            }
            return handled ? script::ActionResult::ok()
                           : script::ActionResult::failure("unknown command: "
                                                          + requested);
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

void ApplicationServices::request_exit()
{
    try {
        controller_.invoke_ui([] { slint::quit_event_loop(); });
    } catch (...) {
    }
}

std::vector<script::ObjectId> ApplicationServices::ids() const
{
    try {
        return controller_.invoke_ui([this] {
            std::vector<script::ObjectId> result;
            for (int pane = 0; pane < controller_.settings_.pane_count; ++pane) {
                result.push_back(static_cast<script::ObjectId>(pane + 1));
            }
            return result;
        });
    } catch (...) {
        return {};
    }
}

std::optional<script::ObjectId> ApplicationServices::focused() const
{
    try {
        return controller_.invoke_ui([this]() -> std::optional<script::ObjectId> {
            return static_cast<script::ObjectId>(controller_.active_pane_ + 1);
        });
    } catch (...) {
        return std::nullopt;
    }
}

script::ActionResult ApplicationServices::create(
    std::optional<script::ObjectId> split_from, script::PaneSplit)
{
    try {
        return controller_.invoke_ui([this, split_from] {
            if (split_from) {
                const auto source = pane_index(*split_from);
                if (source < 0 || source >= controller_.settings_.pane_count) {
                    return script::ActionResult::failure("split source pane does not exist");
                }
            }
            if (controller_.settings_.pane_count >= 4) {
                return script::ActionResult::failure("pane limit reached");
            }
            const int pane = controller_.settings_.pane_count;
            controller_.set_pane_count(pane + 1);
            controller_.active_pane_ = pane;
            controller_.push_shell_state();
            return script::ActionResult::ok(
                static_cast<std::int64_t>(pane + 1));
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::close(script::ObjectId object)
{
    try {
        return controller_.invoke_ui([this, object] {
            if (object >= 1 && object <= 4) {
                const int pane = pane_index(object);
                if (controller_.settings_.pane_count <= 1) {
                    return script::ActionResult::failure("at least one pane is required");
                }
                if (pane != controller_.settings_.pane_count - 1) {
                    return script::ActionResult::failure(
                        "only the last visible pane can be closed");
                }
                controller_.set_pane_count(controller_.settings_.pane_count - 1);
                return script::ActionResult::ok();
            }
            const auto location = controller_.locate_tab(object);
            if (!location) return script::ActionResult::failure("tab does not exist");
            const auto [pane, index] = *location;
            if (!controller_.panes_[pane].close_tab(index)) {
                return script::ActionResult::failure(
                    "the last or a pinned tab cannot be closed");
            }
            controller_.update_pane_view(pane);
            controller_.scan_active_tab(pane);
            return script::ActionResult::ok();
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::focus(script::ObjectId pane)
{
    try {
        return controller_.invoke_ui([this, pane] {
            const int index = pane_index(pane);
            if (index < 0 || index >= controller_.settings_.pane_count) {
                return script::ActionResult::failure("pane does not exist");
            }
            controller_.active_pane_ = index;
            controller_.push_shell_state();
            return script::ActionResult::ok();
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

std::vector<script::ObjectId> ApplicationServices::ids(
    script::ObjectId pane) const
{
    try {
        return controller_.invoke_ui([this, pane] {
            std::vector<script::ObjectId> result;
            const int index = pane_index(pane);
            if (index < 0 || index >= controller_.settings_.pane_count) return result;
            for (const auto &tab : controller_.panes_[index].tabs()) {
                result.push_back(tab.id);
            }
            return result;
        });
    } catch (...) {
        return {};
    }
}

std::optional<script::ObjectId> ApplicationServices::active(
    script::ObjectId pane) const
{
    try {
        return controller_.invoke_ui([this, pane]() -> std::optional<script::ObjectId> {
            const int index = pane_index(pane);
            if (index < 0 || index >= controller_.settings_.pane_count) {
                return std::nullopt;
            }
            const auto *tab = controller_.panes_[index].active_tab();
            return tab ? std::optional<script::ObjectId>(tab->id) : std::nullopt;
        });
    } catch (...) {
        return std::nullopt;
    }
}

script::ActionResult ApplicationServices::open(
    script::ObjectId pane, std::string_view target, bool activate_tab)
{
    const auto requested = path::from_utf8(target);
    try {
        return controller_.invoke_ui([this, pane, requested, activate_tab] {
            const int index = pane_index(pane);
            if (index < 0 || index >= controller_.settings_.pane_count) {
                return script::ActionResult::failure("pane does not exist");
            }
            if (!is_browsable_directory(requested)) {
                return script::ActionResult::failure("tab path is not a directory");
            }
            if (const auto location = controller_.existing_folder_tab(index, requested)) {
                const auto [existing_pane, existing_index] = *location;
                const auto id = controller_.panes_[existing_pane].tabs()[existing_index].id;
                if (activate_tab) controller_.reuse_folder_tab(index, requested);
                return script::ActionResult::ok(static_cast<std::int64_t>(id));
            }
            if (controller_.panes_[index].full()) {
                return script::ActionResult::failure("tab limit reached");
            }
            const auto previous = controller_.panes_[index].active_tab()
                ? controller_.panes_[index].active_tab()->id : 0;
            const auto created = controller_.panes_[index].new_tab(requested).id;
            if (!activate_tab && previous) {
                controller_.panes_[index].activate_id(previous);
            }
            controller_.update_pane_view(index);
            if (activate_tab) controller_.scan_active_tab(index);
            return script::ActionResult::ok(static_cast<std::int64_t>(created));
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::activate(script::ObjectId tab)
{
    try {
        return controller_.invoke_ui([this, tab] {
            const auto location = controller_.locate_tab(tab);
            if (!location) return script::ActionResult::failure("tab does not exist");
            const auto [pane, index] = *location;
            controller_.panes_[pane].activate(index);
            controller_.active_pane_ = pane;
            controller_.update_pane_view(pane);
            controller_.scan_active_tab(pane);
            controller_.push_shell_state();
            return script::ActionResult::ok();
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::move(
    script::ObjectId tab, script::ObjectId destination_pane,
    std::size_t destination_index)
{
    try {
        return controller_.invoke_ui(
            [this, tab, destination_pane, destination_index] {
                const auto location = controller_.locate_tab(tab);
                const int destination = pane_index(destination_pane);
                if (!location || destination < 0
                    || destination >= controller_.settings_.pane_count) {
                    return script::ActionResult::failure("tab or pane does not exist");
                }
                const auto [pane, index] = *location;
                if (pane != destination) {
                    return script::ActionResult::failure(
                        "cross-pane tab moves are not supported");
                }
                const auto count = controller_.panes_[pane].tabs().size();
                if (!count) return script::ActionResult::failure("tab does not exist");
                const auto target = std::min(destination_index, count - 1);
                if (target != index
                    && !controller_.panes_[pane].move_tab(index, target)) {
                    return script::ActionResult::failure("tab could not be moved");
                }
                controller_.update_pane_view(pane);
                controller_.push_shell_state();
                return script::ActionResult::ok();
            });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

std::optional<std::string> ApplicationServices::path(
    script::ObjectId tab) const
{
    try {
        return controller_.invoke_ui([this, tab]() -> std::optional<std::string> {
            const auto location = controller_.locate_tab(tab);
            if (!location) return std::nullopt;
            const auto [pane, index] = *location;
            return pbfiler::path::to_utf8(controller_.panes_[pane].tabs()[index].directory);
        });
    } catch (...) {
        return std::nullopt;
    }
}

script::ActionResult ApplicationServices::navigate(
    script::ObjectId tab, std::string_view target)
{
    const auto requested = pbfiler::path::from_utf8(target);
    try {
        return controller_.invoke_ui([this, tab, requested] {
            const auto location = controller_.locate_tab(tab);
            if (!location) return script::ActionResult::failure("tab does not exist");
            if (!is_browsable_directory(requested)) {
                return script::ActionResult::failure("target is not a directory");
            }
            const auto [pane, index] = *location;
            if (controller_.reuse_folder_tab(pane, requested)) return script::ActionResult::ok();
            controller_.panes_[pane].tabs()[index].navigate(requested);
            if (controller_.panes_[pane].active_index() == index) {
                controller_.update_pane_view(pane);
                controller_.scan_active_tab(pane);
            }
            return script::ActionResult::ok();
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

std::vector<script::FileRecord> ApplicationServices::entries(
    script::ObjectId tab) const
{
    try {
        return controller_.invoke_ui([this, tab] {
            std::vector<script::FileRecord> result;
            const auto location = controller_.locate_tab(tab);
            if (!location) return result;
            const auto [pane, index] = *location;
            const auto &files = controller_.panes_[pane].tabs()[index].files;
            result.reserve(files.visible_count());
            for (std::size_t row = 0; row < files.visible_count(); ++row) {
                if (const auto *entry = files.visible_entry(row)) {
                    result.push_back(to_file_record(*entry));
                }
            }
            return result;
        });
    } catch (...) {
        return {};
    }
}

std::vector<std::string> ApplicationServices::selected_paths(
    script::ObjectId tab) const
{
    try {
        return controller_.invoke_ui([this, tab] {
            std::vector<std::string> result;
            const auto location = controller_.locate_tab(tab);
            if (!location) return result;
            const auto [pane, index] = *location;
            for (const auto &selected :
                 controller_.panes_[pane].tabs()[index].files.selected_paths()) {
                result.push_back(pbfiler::path::to_utf8(selected));
            }
            return result;
        });
    } catch (...) {
        return {};
    }
}

script::ActionResult ApplicationServices::select(
    script::ObjectId tab, const std::vector<std::string> &paths, bool replace)
{
    try {
        return controller_.invoke_ui([this, tab, paths, replace] {
            const auto location = controller_.locate_tab(tab);
            if (!location) return script::ActionResult::failure("tab does not exist");
            const auto [pane, index] = *location;
            auto &files = controller_.panes_[pane].tabs()[index].files;
            std::unordered_set<std::string> requested;
            for (const auto &item : paths) {
                requested.insert(pbfiler::path::to_utf8(
                    pbfiler::path::normalize(pbfiler::path::from_utf8(item))));
            }
            if (replace) files.clear_selection();
            for (std::size_t row = 0; row < files.visible_count(); ++row) {
                const auto *entry = files.visible_entry(row);
                if (!entry) continue;
                const auto key = pbfiler::path::to_utf8(
                    pbfiler::path::normalize(entry->path));
                if (requested.contains(key) && !files.is_selected(row)) {
                    files.toggle_selection(row);
                }
            }
            controller_.update_pane_view(pane);
            return script::ActionResult::ok(
                static_cast<std::int64_t>(files.selected_count()));
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::SortSpec ApplicationServices::sort(script::ObjectId tab) const
{
    try {
        return controller_.invoke_ui([this, tab] {
            script::SortSpec result;
            const auto location = controller_.locate_tab(tab);
            if (!location) return result;
            const auto [pane, index] = *location;
            const auto &files = controller_.panes_[pane].tabs()[index].files;
            switch (files.sort_column()) {
            case SortColumn::Name: result.column = "name"; break;
            case SortColumn::Type: result.column = "type"; break;
            case SortColumn::Size: result.column = "size"; break;
            case SortColumn::Modified: result.column = "modified"; break;
            case SortColumn::SizeAll: result.column = "size_all"; break;
            }
            result.direction = files.ascending()
                ? script::SortDirection::Ascending
                : script::SortDirection::Descending;
            return result;
        });
    } catch (...) {
        return {};
    }
}

script::ActionResult ApplicationServices::set_sort(
    script::ObjectId tab, const script::SortSpec &spec)
{
    try {
        return controller_.invoke_ui([this, tab, spec] {
            const auto location = controller_.locate_tab(tab);
            if (!location) return script::ActionResult::failure("tab does not exist");
            SortColumn column;
            if (spec.column == "name") column = SortColumn::Name;
            else if (spec.column == "type" || spec.column == "extension") {
                column = SortColumn::Type;
            } else if (spec.column == "size") column = SortColumn::Size;
            else if (spec.column == "size_all") column = SortColumn::SizeAll;
            else if (spec.column == "modified" || spec.column == "date") {
                column = SortColumn::Modified;
            } else {
                return script::ActionResult::failure("unknown sort column");
            }
            const auto [pane, index] = *location;
            controller_.panes_[pane].tabs()[index].files.set_sort(
                column, spec.direction == script::SortDirection::Ascending);
            controller_.update_pane_view(pane);
            return script::ActionResult::ok();
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

std::string ApplicationServices::filter(script::ObjectId tab) const
{
    try {
        return controller_.invoke_ui([this, tab] {
            const auto location = controller_.locate_tab(tab);
            if (!location) return std::string{};
            const auto [pane, index] = *location;
            return controller_.panes_[pane].tabs()[index].filter;
        });
    } catch (...) {
        return {};
    }
}

script::ActionResult ApplicationServices::set_filter(
    script::ObjectId tab, std::string_view value)
{
    const std::string requested(value);
    try {
        return controller_.invoke_ui([this, tab, requested] {
            const auto location = controller_.locate_tab(tab);
            if (!location) return script::ActionResult::failure("tab does not exist");
            const auto [pane, index] = *location;
            auto &state = controller_.panes_[pane].tabs()[index];
            state.filter = requested;
            state.files.set_filter(requested);
            controller_.update_pane_view(pane);
            return script::ActionResult::ok();
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::add_custom_column(
    const script::CustomColumn &)
{
    return script::ActionResult::failure(
        "custom columns are not supported by the current file-list view");
}

script::ActionResult ApplicationServices::set_custom_column_values(
    script::ObjectId, std::string_view,
    const std::map<std::string, script::Value, std::less<>> &)
{
    return script::ActionResult::failure(
        "custom columns are not supported by the current file-list view");
}

bool ApplicationServices::exists(std::string_view target) const
{
    std::error_code error;
    return std::filesystem::exists(pbfiler::path::from_utf8(target), error)
        && !error;
}

std::optional<script::FileRecord> ApplicationServices::stat(
    std::string_view target) const
{
    try {
        const auto requested = pbfiler::path::from_utf8(target);
        std::error_code error;
        const auto symlink_status = std::filesystem::symlink_status(requested, error);
        if (error || symlink_status.type() == std::filesystem::file_type::not_found) {
            return std::nullopt;
        }
        const auto status = std::filesystem::status(requested, error);
        if (error) return std::nullopt;
        script::FileRecord record;
        record.path = pbfiler::path::to_utf8(requested);
        record.name = pbfiler::path::to_utf8(requested.filename());
        record.extension = pbfiler::path::to_utf8(requested.extension());
        record.directory = std::filesystem::is_directory(status);
        if (std::filesystem::is_regular_file(status)) {
            record.size = std::filesystem::file_size(requested, error);
            if (error) record.size = 0;
        }
        error.clear();
        const auto modified = std::filesystem::last_write_time(requested, error);
        if (!error) record.modified_unix_ms = unix_milliseconds(modified);
        const auto permissions = status.permissions();
        constexpr auto write_permissions = std::filesystem::perms::owner_write
            | std::filesystem::perms::group_write
            | std::filesystem::perms::others_write;
        record.attributes.emplace("symlink",
            std::filesystem::is_symlink(symlink_status));
        record.attributes.emplace("hidden",
            !record.name.empty() && record.name.front() == '.');
        record.attributes.emplace("readOnly",
            (permissions & write_permissions) == std::filesystem::perms::none);
        return record;
    } catch (...) {
        return std::nullopt;
    }
}

script::ActionResult ApplicationServices::transfer(
    const std::vector<std::string> &sources, std::string_view destination,
    platform::ClipboardAction action, const script::ValueObject &options,
    const script::ProgressCallback &progress,
    const script::ExecutionControl &control)
{
    if (sources.empty()) return script::ActionResult::failure("no source paths");
    control.throw_if_interrupted();
    std::vector<std::filesystem::path> requested;
    requested.reserve(sources.size());
    for (const auto &source : sources) {
        requested.push_back(pbfiler::path::from_utf8(source));
    }
    std::stop_source operation_stop;
    std::jthread interruption_monitor(
        [&control, &operation_stop](std::stop_token stop) {
            while (!stop.stop_requested() && !control.interrupted()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (control.interrupted()) operation_stop.request_stop();
        });
    platform::OperationControl operation_control{
        operation_stop.get_token(),
        [this, &progress](const platform::OperationProgress &value) {
            controller_.report_operation_progress(value);
            if (!progress) return;
            script::FsProgress converted;
            converted.completed_items = value.completed_items;
            converted.total_items = value.total_items;
            converted.completed_bytes = value.completed_bytes.value_or(0);
            converted.total_bytes = value.total_bytes.value_or(0);
            converted.current_path = pbfiler::path::to_utf8(value.current_path);
            try {
                progress(converted);
            } catch (...) {
            }
        }};
    auto result = platform::shell_copy_or_move(
        requested, pbfiler::path::from_utf8(destination), action,
        collision_policy(options), operation_control);
    interruption_monitor.request_stop();
    if (control.interrupted()) result.cancelled = true;
    return operation_action(std::move(result));
}

script::ActionResult ApplicationServices::copy(
    const std::vector<std::string> &sources, std::string_view destination,
    const script::ValueObject &options, const script::ProgressCallback &progress,
    const script::ExecutionControl &control)
{
    try {
        return transfer(sources, destination, platform::ClipboardAction::Copy,
                        options, progress, control);
    } catch (const script::ScriptInterrupted &) {
        throw;
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::move(
    const std::vector<std::string> &sources, std::string_view destination,
    const script::ValueObject &options, const script::ProgressCallback &progress,
    const script::ExecutionControl &control)
{
    const bool confirmed = option_bool(options, "confirmed").value_or(false)
        || option_bool(options, "confirm").value_or(false);
    if (!confirmed) {
        return script::ActionResult::failure(
            "move requires options.confirmed = true");
    }
    try {
        return transfer(sources, destination, platform::ClipboardAction::Move,
                        options, progress, control);
    } catch (const script::ScriptInterrupted &) {
        throw;
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::remove(
    const std::vector<std::string> &targets, const script::ValueObject &options,
    const script::ProgressCallback &progress,
    const script::ExecutionControl &control)
{
    const bool confirmed = option_bool(options, "confirmed").value_or(false)
        || option_bool(options, "confirm").value_or(false);
    if (!confirmed) {
        return script::ActionResult::failure(
            "destructive operation requires options.confirmed = true");
    }
    if (targets.empty()) return script::ActionResult::failure("no paths to remove");
    control.throw_if_interrupted();
    try {
        std::vector<std::filesystem::path> requested;
        requested.reserve(targets.size());
        for (const auto &target : targets) {
            requested.push_back(pbfiler::path::from_utf8(target));
        }
        std::stop_source operation_stop;
        std::jthread interruption_monitor(
            [&control, &operation_stop](std::stop_token stop) {
                while (!stop.stop_requested() && !control.interrupted()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (control.interrupted()) operation_stop.request_stop();
            });
        platform::OperationControl operation_control{
            operation_stop.get_token(),
            [this, &progress](const platform::OperationProgress &value) {
                controller_.report_operation_progress(value);
                if (!progress) return;
                script::FsProgress converted;
                converted.completed_items = value.completed_items;
                converted.total_items = value.total_items;
                converted.completed_bytes = value.completed_bytes.value_or(0);
                converted.total_bytes = value.total_bytes.value_or(0);
                converted.current_path = pbfiler::path::to_utf8(value.current_path);
                try {
                    progress(converted);
                } catch (...) {
                }
            }};
        auto result = FileOps::trash(requested, operation_control);
        interruption_monitor.request_stop();
        if (control.interrupted()) result.cancelled = true;
        return operation_action(std::move(result));
    } catch (const script::ScriptInterrupted &) {
        throw;
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::create_directory(std::string_view target)
{
    try {
        const auto requested = pbfiler::path::from_utf8(target);
        std::error_code error;
        if (std::filesystem::exists(requested, error)) {
            return std::filesystem::is_directory(requested, error)
                ? script::ActionResult::ok(pbfiler::path::to_utf8(requested))
                : script::ActionResult::failure("path already exists");
        }
        if (!std::filesystem::create_directories(requested, error) || error) {
            return script::ActionResult::failure(error
                ? error.message() : "directory could not be created");
        }
        return script::ActionResult::ok(pbfiler::path::to_utf8(requested));
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::write_text(
    std::string_view target, std::string_view utf8, bool overwrite)
{
    try {
        const auto requested = pbfiler::path::from_utf8(target);
        std::error_code error;
        if (!overwrite && std::filesystem::exists(requested, error)) {
            return script::ActionResult::failure(
                "target exists; explicit overwrite is required");
        }
        if (!requested.parent_path().empty()
            && !std::filesystem::is_directory(requested.parent_path(), error)) {
            return script::ActionResult::failure("parent directory does not exist");
        }
        std::ofstream output(requested, std::ios::binary | std::ios::trunc);
        if (!output) return script::ActionResult::failure("file could not be opened");
        output.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        output.flush();
        if (!output) return script::ActionResult::failure("file could not be written");
        return script::ActionResult::ok(static_cast<std::int64_t>(utf8.size()));
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::set_attributes(
    std::string_view target, const script::ValueObject &attributes)
{
    try {
        const auto requested = pbfiler::path::from_utf8(target);
        std::error_code error;
        if (!std::filesystem::exists(requested, error)) {
            return script::ActionResult::failure("path does not exist");
        }
        const auto read_only = option_bool(attributes, "readOnly");
        if (!read_only) {
            return script::ActionResult::failure(
                "only the readOnly attribute is portable and supported");
        }
        constexpr auto write_permissions = std::filesystem::perms::owner_write
            | std::filesystem::perms::group_write
            | std::filesystem::perms::others_write;
        std::filesystem::permissions(requested, write_permissions,
            *read_only ? std::filesystem::perm_options::remove
                       : std::filesystem::perm_options::add,
            error);
        return error ? script::ActionResult::failure(error.message())
                     : script::ActionResult::ok();
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

void ApplicationServices::message(std::string_view title, std::string_view text)
{
    const std::string safe_title(title);
    const std::string safe_text(text);
    try {
        controller_.invoke_ui([this, safe_title, safe_text] {
            controller_.show_dialog("script-message", controller_.active_pane_,
                                    safe_title, safe_text, {}, false);
        });
    } catch (...) {
    }
}

std::optional<std::string> ApplicationServices::input(
    std::string_view title, std::string_view prompt, std::string_view initial)
{
    if (std::this_thread::get_id() == controller_.ui_thread_id_) {
        return std::nullopt;
    }
    auto state = std::make_shared<ScriptPromptState>();
    const std::string safe_title(title);
    const std::string safe_prompt(prompt);
    const std::string safe_initial(initial);
    try {
        const bool shown = controller_.invoke_ui(
            [this, state, safe_title, safe_prompt, safe_initial] {
                if (controller_.dialog_visible_ || controller_.script_prompt_) {
                    return false;
                }
                controller_.script_prompt_ = state;
                controller_.show_dialog("script-input", controller_.active_pane_,
                    safe_title, safe_prompt, safe_initial, true);
                return true;
            });
        if (!shown) return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }

    std::stop_token stop;
    {
        std::lock_guard lock(controller_.operation_mutex_);
        stop = controller_.operation_stop_source_.get_token();
    }
    std::stop_callback cancel(stop, [state] { state->finish(false); });
    std::unique_lock lock(state->mutex);
    state->ready.wait(lock, stop, [&] { return state->done; });
    const bool accepted = state->done && state->accepted;
    auto response = state->value;
    lock.unlock();
    try {
        controller_.invoke_ui([this, state] {
            if (controller_.script_prompt_ != state) return;
            controller_.script_prompt_.reset();
            if (controller_.dialog_kind_ == "script-input") {
                controller_.dialog_visible_ = false;
                controller_.push_shell_state();
            }
        });
    } catch (...) {
    }
    return accepted ? std::optional<std::string>(std::move(response))
                    : std::nullopt;
}

std::optional<std::size_t> ApplicationServices::choose(
    std::string_view title, const std::vector<std::string> &items,
    std::optional<std::size_t> initial)
{
    if (items.empty() || std::this_thread::get_id() == controller_.ui_thread_id_) {
        return std::nullopt;
    }
    std::string choices;
    const auto visible_count = std::min<std::size_t>(items.size(), 200);
    for (std::size_t index = 0; index < visible_count; ++index) {
        if (!choices.empty()) choices += '\n';
        choices += std::to_string(index + 1) + ". " + items[index];
    }
    if (visible_count < items.size()) {
        choices += "\n... (" + std::to_string(items.size() - visible_count)
            + " more)";
    }
    auto state = std::make_shared<ScriptPromptState>();
    const std::string safe_title(title);
    const std::string initial_text = initial && *initial < items.size()
        ? std::to_string(*initial + 1) : std::string{};
    try {
        const bool shown = controller_.invoke_ui(
            [this, state, safe_title, choices = std::move(choices), initial_text] {
                if (controller_.dialog_visible_ || controller_.script_prompt_) {
                    return false;
                }
                controller_.script_prompt_ = state;
                controller_.show_dialog("script-choose", controller_.active_pane_,
                    safe_title, choices, initial_text, true);
                return true;
            });
        if (!shown) return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }

    std::stop_token stop;
    {
        std::lock_guard lock(controller_.operation_mutex_);
        stop = controller_.operation_stop_source_.get_token();
    }
    std::stop_callback cancel(stop, [state] { state->finish(false); });
    std::unique_lock lock(state->mutex);
    state->ready.wait(lock, stop, [&] { return state->done; });
    const bool accepted = state->done && state->accepted;
    const auto response = state->value;
    lock.unlock();
    try {
        controller_.invoke_ui([this, state] {
            if (controller_.script_prompt_ != state) return;
            controller_.script_prompt_.reset();
            if (controller_.dialog_kind_ == "script-choose") {
                controller_.dialog_visible_ = false;
                controller_.push_shell_state();
            }
        });
    } catch (...) {
    }
    if (!accepted) return std::nullopt;
    try {
        std::size_t consumed = 0;
        const auto number = std::stoull(response, &consumed);
        if (consumed == response.size() && number >= 1 && number <= items.size()) {
            return static_cast<std::size_t>(number - 1);
        }
    } catch (...) {
    }
    const auto match = std::find(items.begin(), items.end(), response);
    return match == items.end()
        ? std::nullopt
        : std::optional<std::size_t>(
              static_cast<std::size_t>(match - items.begin()));
}

script::ObjectId ApplicationServices::begin_progress(
    std::string_view title, bool cancellable)
{
    const auto id = next_progress_.fetch_add(1, std::memory_order_relaxed);
    active_progress_.store(id, std::memory_order_release);
    const std::string safe_title(title);
    try {
        controller_.invoke_ui([this, safe_title, cancellable] {
            controller_.operation_show_timer_.stop();
            controller_.operation_title_ = safe_title;
            controller_.operation_message_ = controller_.i18n_.text(
                "status.operation_preparing");
            controller_.operation_indeterminate_ = true;
            controller_.operation_cancellable_ = cancellable;
            controller_.operation_visible_ = true;
            controller_.push_shell_state();
        });
    } catch (...) {
    }
    return id;
}

bool ApplicationServices::update_progress(
    script::ObjectId progress_id, const script::FsProgress &value)
{
    if (active_progress_.load(std::memory_order_acquire) != progress_id) return false;
    platform::OperationProgress converted;
    converted.completed_items = static_cast<std::size_t>(value.completed_items);
    converted.total_items = static_cast<std::size_t>(value.total_items);
    converted.current_path = pbfiler::path::from_utf8(value.current_path);
    if (value.completed_bytes || value.total_bytes) {
        converted.completed_bytes = value.completed_bytes;
        converted.total_bytes = value.total_bytes;
    }
    controller_.report_operation_progress(std::move(converted));
    std::lock_guard lock(controller_.operation_mutex_);
    return !controller_.operation_stop_source_.stop_requested();
}

void ApplicationServices::end_progress(script::ObjectId progress_id)
{
    script::ObjectId expected = progress_id;
    if (!active_progress_.compare_exchange_strong(
            expected, 0, std::memory_order_acq_rel)) {
        return;
    }
    // The operation worker owns final overlay dismissal. This only resets the
    // custom progress identity, avoiding a race with macro completion.
}

void ApplicationServices::set_status(std::string_view text)
{
    const std::string safe_text(text);
    try {
        controller_.invoke_ui([this, safe_text] {
            controller_.macro_status_ = safe_text;
            if (controller_.operation_active_.load(std::memory_order_acquire)) {
                controller_.operation_message_ = safe_text;
            }
            controller_.push_shell_state();
        });
    } catch (...) {
    }
}

void ApplicationServices::toast(std::string_view text)
{
    const std::string safe_text(text);
    try {
        controller_.invoke_ui(
            [this, safe_text] { controller_.show_toast(safe_text); });
    } catch (...) {
    }
}

script::Value ApplicationServices::get(std::string_view key) const
{
    const std::string requested(key);
    try {
        return controller_.invoke_ui([this, requested]() -> script::Value {
            const auto &settings = controller_.settings_;
            if (requested == "theme") return settings.theme;
            if (requested == "language") return settings.language;
            if (requested == "density") return settings.density;
            if (requested == "renderer") return settings.renderer;
            if (requested == "editorCommand") return settings.editor_command;
            if (requested == "pythonRuntime") return settings.python_runtime;
            if (requested == "fontSize") return static_cast<double>(settings.font_size);
            if (requested == "paneCount") {
                return static_cast<std::int64_t>(settings.pane_count);
            }
            if (requested == "followSystemTheme") {
                return settings.follow_system_theme;
            }
            return {};
        });
    } catch (...) {
        return {};
    }
}

script::ActionResult ApplicationServices::set(
    std::string_view key, script::Value value)
{
    const std::string requested(key);
    try {
        return controller_.invoke_ui(
            [this, requested, value = std::move(value)]() mutable {
                auto &settings = controller_.settings_;
                if (requested == "theme") {
                    const auto text = value_string(value);
                    if (!text) return script::ActionResult::failure("theme must be a string");
                    try {
                        settings.follow_system_theme = false;
                        settings.theme = *text;
                        controller_.load_theme();
                        controller_.apply_theme_to_views();
                    } catch (const std::exception &exception) {
                        return script::ActionResult::failure(exception.what());
                    }
                } else if (requested == "language") {
                    const auto text = value_string(value);
                    if (!text) return script::ActionResult::failure("language must be a string");
                    std::string error;
                    if (!controller_.i18n_.load(*text, error)) {
                        return script::ActionResult::failure(
                            error.empty() ? "language could not be loaded" : error);
                    }
                    settings.language = controller_.i18n_.language();
                    ++controller_.translation_revision_;
                    for (int pane = 0; pane < 4; ++pane) {
                        controller_.update_pane_view(pane);
                    }
                } else if (requested == "density") {
                    const auto text = value_string(value);
                    if (!text || (*text != "compact" && *text != "standard"
                                  && *text != "relaxed")) {
                        return script::ActionResult::failure("invalid density");
                    }
                    settings.density = *text;
                    controller_.apply_theme_to_views();
                } else if (requested == "renderer") {
                    const auto text = value_string(value);
                    if (!text || (*text != "auto" && *text != "gpu"
                                  && *text != "software")) {
                        return script::ActionResult::failure("invalid renderer");
                    }
                    settings.renderer = *text;
                } else if (requested == "editorCommand") {
                    const auto text = value_string(value);
                    if (!text) {
                        return script::ActionResult::failure(
                            "editorCommand must be a string");
                    }
                    settings.editor_command = *text;
                } else if (requested == "pythonRuntime") {
                    const auto text = value_string(value);
                    if (!text) {
                        return script::ActionResult::failure(
                            "pythonRuntime must be a string");
                    }
                    settings.python_runtime = *text;
                    // ScriptHost holds the current language's engine slot
                    // while this call runs. Replacing the Python factory here
                    // could self-deadlock for a Python macro, so completion
                    // applies it after execute() has released that slot.
                    controller_.python_factory_refresh_pending_ = true;
                } else if (requested == "fontSize") {
                    double font_size = 0;
                    if (const auto integer = value_integer(value)) {
                        font_size = static_cast<double>(*integer);
                    } else if (const auto real = std::get_if<double>(&value.data)) {
                        font_size = *real;
                    } else {
                        return script::ActionResult::failure("fontSize must be numeric");
                    }
                    if (font_size < 13 || font_size > 72) {
                        return script::ActionResult::failure("fontSize is out of range");
                    }
                    settings.font_size = static_cast<float>(font_size);
                    controller_.apply_theme_to_views();
                } else if (requested == "paneCount") {
                    const auto count = value_integer(value);
                    if (!count || *count < 1 || *count > 4) {
                        return script::ActionResult::failure("paneCount is out of range");
                    }
                    controller_.set_pane_count(static_cast<int>(*count));
                } else if (requested == "followSystemTheme") {
                    const auto enabled = value_boolean(value);
                    if (!enabled) {
                        return script::ActionResult::failure(
                            "followSystemTheme must be a boolean");
                    }
                    settings.follow_system_theme = *enabled;
                    controller_.load_theme();
                    controller_.apply_theme_to_views();
                } else {
                    return script::ActionResult::failure("unknown configuration key");
                }
                controller_.push_shell_state();
                return script::ActionResult::ok();
            });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

script::ActionResult ApplicationServices::erase(std::string_view key)
{
    if (key == "editorCommand" || key == "pythonRuntime") {
        return set(key, std::string{});
    }
    if (key == "followSystemTheme") return set(key, false);
    if (key == "fontSize") return set(key, 13.0);
    if (key == "paneCount") return set(key, std::int64_t{1});
    if (key == "theme") return set(key, std::string("light"));
    if (key == "language") return set(key, std::string("ja"));
    if (key == "density") return set(key, std::string("standard"));
    if (key == "renderer") return set(key, std::string("auto"));
    return script::ActionResult::failure("unknown configuration key");
}

script::ActionResult ApplicationServices::save()
{
    try {
        return controller_.invoke_ui([this] {
            std::string error;
            if (!controller_.save_settings(&error)) {
                return script::ActionResult::failure(error.empty()
                    ? "failed to save settings" : std::move(error));
            }
            return script::ActionResult::ok(
                pbfiler::path::to_utf8(controller_.settings_store_.active_path()));
        });
    } catch (const std::exception &exception) {
        return script::ActionResult::failure(exception.what());
    }
}

std::string ApplicationServices::active_theme() const
{
    try {
        return controller_.invoke_ui([this] { return controller_.settings_.theme; });
    } catch (...) {
        return {};
    }
}

script::ActionResult ApplicationServices::set_active_theme(std::string_view id)
{
    return set("theme", std::string(id));
}

script::ObjectId ApplicationServices::subscribe(
    script::EventKind kind, script::EventCallback callback)
{
    if (!callback) return 0;
    std::lock_guard lock(event_mutex_);
    const auto id = next_subscription_++;
    subscriptions_.emplace(id, std::pair{kind, std::move(callback)});
    return id;
}

void ApplicationServices::unsubscribe(script::ObjectId subscription)
{
    std::lock_guard lock(event_mutex_);
    subscriptions_.erase(subscription);
}

void ApplicationServices::emit(script::EventPayload payload)
{
    std::vector<script::EventCallback> callbacks;
    {
        std::lock_guard lock(event_mutex_);
        for (const auto &[id, subscription] : subscriptions_) {
            (void)id;
            if (subscription.first == payload.kind) {
                callbacks.push_back(subscription.second);
            }
        }
    }
    for (const auto &callback : callbacks) {
        try {
            callback(payload);
        } catch (...) {
        }
    }
}

} // namespace

int run_application(int argc, char **argv)
{
    const auto options = parse_options(argc, argv);
    StartupTrace trace(options.startup_trace, options.startup_trace_path);
    trace.mark("process entered");
    try {
        Controller controller(options, trace);
        return controller.run();
    } catch (const std::exception &exception) {
        std::fprintf(stderr, "pbFiler: %s\n", exception.what());
        return 1;
    }
}

} // namespace pbfiler
