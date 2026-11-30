#pragma once

#include <windows.h>
#include <optional>
#include <string>

namespace pbfiler::platform {

struct NativeChromeColors {
    COLORREF caption, text, menu, hover, disabled;
};

// Muda already uses these Windows menu paint messages for its dark menu bar.
// Handle the same messages without replacing menu items, commands, or mnemonics.
class NativeWindowChrome {
public:
    void set_colors(HWND window, std::optional<NativeChromeColors> colors)
    {
        HIGHCONTRASTW contrast{sizeof(contrast)};
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0)
            && (contrast.dwFlags & HCF_HIGHCONTRASTON)) colors.reset();
        colors_ = colors;
        if (!colors_) return;
        if (const auto dwm = LoadLibraryW(L"dwmapi.dll")) {
            using SetAttribute = HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
            if (const auto set = reinterpret_cast<SetAttribute>(
                    GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
                set(window, 35, &colors_->caption, sizeof(COLORREF));
                set(window, 36, &colors_->text, sizeof(COLORREF));
            }
            FreeLibrary(dwm);
        }
        DrawMenuBar(window);
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME);
    }

    bool paint(HWND window, UINT message, LPARAM lparam)
    {
        if (!colors_ || !GetMenu(window)) return false;
        if (message == 0x0091 && lparam) { // WM_UAHDRAWMENU
            const auto &menu = *reinterpret_cast<const MenuPaint *>(lparam);
            MENUBARINFO info{sizeof(info)};
            RECT bounds{};
            if (!GetMenuBarInfo(window, OBJID_MENU, 0, &info)
                || !GetWindowRect(window, &bounds)) return false;
            OffsetRect(&info.rcBar, -bounds.left, -bounds.top);
            --info.rcBar.top;
            fill(menu.dc, info.rcBar, colors_->menu);
            return true;
        }
        if (message == 0x0092 && lparam) { // WM_UAHDRAWMENUITEM
            const auto &item = *reinterpret_cast<const ItemPaint *>(lparam);
            MENUITEMINFOW info{sizeof(info)};
            info.fMask = MIIM_STRING;
            if (!GetMenuItemInfoW(item.menu.menu, item.position, TRUE, &info)) return false;
            std::wstring label(info.cch + 1, L'\0');
            info.dwTypeData = label.data();
            ++info.cch;
            if (!GetMenuItemInfoW(item.menu.menu, item.position, TRUE, &info)) return false;
            const bool disabled = item.draw.itemState & (ODS_GRAYED | ODS_DISABLED);
            const bool selected = item.draw.itemState & (ODS_HOTLIGHT | ODS_SELECTED);
            fill(item.menu.dc, item.draw.rcItem,
                 selected && !disabled ? colors_->hover : colors_->menu);
            const int saved = SaveDC(item.menu.dc);
            SetBkMode(item.menu.dc, TRANSPARENT);
            SetTextColor(item.menu.dc, disabled ? colors_->disabled : colors_->text);
            RECT text = item.draw.rcItem;
            DrawTextW(item.menu.dc, label.data(), info.cch, &text,
                DT_CENTER | DT_SINGLELINE | DT_VCENTER
                | ((item.draw.itemState & ODS_NOACCEL) ? DT_HIDEPREFIX : 0));
            RestoreDC(item.menu.dc, saved);
            return true;
        }
        return false;
    }

    void paint_separator(HWND window)
    {
        if (!colors_ || !GetMenu(window)) return;
        RECT client{}, bounds{};
        if (!GetClientRect(window, &client) || !GetWindowRect(window, &bounds)) return;
        MapWindowPoints(window, nullptr, reinterpret_cast<POINT *>(&client), 2);
        OffsetRect(&client, -bounds.left, -bounds.top);
        client.bottom = client.top;
        --client.top;
        if (const auto dc = GetWindowDC(window)) {
            fill(dc, client, colors_->menu);
            ReleaseDC(window, dc);
        }
    }

private:
    struct MenuPaint { HMENU menu; HDC dc; DWORD flags; };
    struct ItemPaint { DRAWITEMSTRUCT draw; MenuPaint menu; UINT position; };
    static void fill(HDC dc, const RECT &rect, COLORREF color)
    {
        if (const auto brush = CreateSolidBrush(color)) {
            FillRect(dc, &rect, brush);
            DeleteObject(brush);
        }
    }
    std::optional<NativeChromeColors> colors_;
};

} // namespace pbfiler::platform
