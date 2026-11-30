#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ole2.h>
#include <exdisp.h>
#include <shlobj.h>
#include <servprov.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <utility>

namespace pbfiler::platform {

// Advertise the displayed folder to the Windows Shell. Folder associations
// alone cannot receive the item selection made by Open Containing Folder.
// All methods and lifetime changes run on the window's COM STA.
class ShellWindow final : public IWebBrowserApp, public IServiceProvider,
                          public IShellBrowser, public IShellView, public IFolderView {
public:
    using Selection = std::function<void(std::filesystem::path, UINT)>;
    explicit ShellWindow(HWND window, Selection selection)
        : window_(window), selection_(std::move(selection)) {}

    HRESULT update(const std::filesystem::path &folder)
    {
        if (folder == folder_ && cookie_) return S_OK;
        const auto pidl = ILCreateFromPathW(folder.c_str());
        if (!pidl) return E_INVALIDARG;
        const auto result = update(folder, pidl);
        CoTaskMemFree(pidl);
        return result;
    }

    // The controller resolves filesystem PIDLs off the UI thread.
    HRESULT update(const std::filesystem::path &folder, PCIDLIST_ABSOLUTE pidl)
    {
        if (folder == folder_ && cookie_) return S_OK;
        revoke();
        folder_ = folder;
        if (!window_ || folder.empty()) return S_FALSE;
        HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                       IID_PPV_ARGS(&windows_));
        if (FAILED(hr)) return hr;
        VARIANT location{};
        if (!pidl) return E_INVALIDARG;
        hr = InitVariantFromBuffer(pidl, ILGetSize(pidl), &location);
        if (FAILED(hr)) return hr;
        VARIANT root{};
        long pending = 0;
        hr = windows_->RegisterPending(GetCurrentThreadId(), &location, &root,
                                        SWC_BROWSER, &pending);
        if (FAILED(hr)) { VariantClear(&location); return hr; }
        hr = windows_->Register(static_cast<IDispatch *>(this),
            static_cast<long>(reinterpret_cast<LONG_PTR>(window_)), SWC_BROWSER, &cookie_);
        if (FAILED(hr)) { windows_->Revoke(pending); cookie_ = 0; }
        else {
            if (pending != cookie_) windows_->Revoke(pending);
            hr = windows_->OnNavigate(cookie_, &location);
            if (FAILED(hr)) revoke();
        }
        VariantClear(&location);
        return hr;
    }

    void detach()
    {
        selection_ = {};
        revoke();
        window_ = nullptr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDispatch) *result = static_cast<IDispatch *>(this);
        else if (iid == IID_IWebBrowser || iid == IID_IWebBrowserApp) *result = static_cast<IWebBrowserApp *>(this);
        else if (iid == IID_IServiceProvider) *result = static_cast<IServiceProvider *>(this);
        else if (iid == IID_IShellBrowser || iid == IID_IOleWindow) *result = static_cast<IShellBrowser *>(this);
        else if (iid == IID_IShellView) *result = static_cast<IShellView *>(this);
        else if (iid == IID_IFolderView) *result = static_cast<IFolderView *>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto count = --references_;
        if (!count) delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *count) override
    { if (!count) return E_POINTER; *count = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **result) override
    { if (result) *result = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID, DISPID *) override
    { return DISP_E_UNKNOWNNAME; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS *, VARIANT *, EXCEPINFO *, UINT *) override
    { return DISP_E_MEMBERNOTFOUND; }
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID service, REFIID iid, void **result) override
    {
        if (service == SID_STopLevelBrowser || service == SID_SShellBrowser
            || service == IID_IShellView || service == IID_IFolderView)
            return QueryInterface(iid, result);
        if (result) *result = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetWindow(HWND *result) override
    { if (!result) return E_POINTER; *result = window_; return window_ ? S_OK : E_FAIL; }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE QueryActiveShellView(IShellView **view) override
    { return QueryInterface(IID_IShellView, reinterpret_cast<void **>(view)); }
    HRESULT STDMETHODCALLTYPE SelectItem(PCUITEMID_CHILD item, SVSIF flags) override
    {
        if (!selection_) return E_UNEXPECTED;
        if (!item) { selection_({}, flags); return S_OK; }
        // Shell callers may provide an absolute PIDL; IShellView also permits
        // a child PIDL relative to the currently displayed folder.
        const auto parent = ILCreateFromPathW(folder_.c_str());
        if (!parent) return E_INVALIDARG;
        const auto combined = ILIsParent(parent, item, TRUE) ? nullptr : ILCombine(parent, item);
        Microsoft::WRL::ComPtr<IShellItem> shell_item;
        HRESULT hr = SHCreateItemFromIDList(combined ? combined : item, IID_PPV_ARGS(&shell_item));
        PWSTR name = nullptr;
        if (SUCCEEDED(hr)) hr = shell_item->GetDisplayName(SIGDN_FILESYSPATH, &name);
        CoTaskMemFree(combined);
        CoTaskMemFree(parent);
        if (FAILED(hr)) return hr;
        std::filesystem::path path(name);
        CoTaskMemFree(name);
        selection_(std::move(path), flags);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMenuSB(HMENU, HOLEMENU, HWND) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveMenusSB(HMENU) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetStatusTextSB(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnableModelessSB(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE TranslateAcceleratorSB(MSG *, WORD) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE BrowseObject(PCUIDLIST_RELATIVE, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetViewStateStream(DWORD, IStream **stream) override
    { if (stream) *stream = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetControlWindow(UINT, HWND *window) override
    { if (window) *window = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT *result) override
    { if (result) *result = 0; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OnViewWindowActive(IShellView *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetToolbarItems(LPTBBUTTONSB, UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TranslateAccelerator(MSG *) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE EnableModeless(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UIActivate(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateViewWindow(IShellView *, LPCFOLDERSETTINGS, IShellBrowser *, RECT *, HWND *window) override
    { if (window) *window = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DestroyViewWindow() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurrentInfo(LPFOLDERSETTINGS settings) override
    { if (!settings) return E_POINTER; *settings = {FVM_DETAILS, FWF_AUTOARRANGE}; return S_OK; }
    HRESULT STDMETHODCALLTYPE AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SaveViewState() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetItemObject(UINT, REFIID, void **result) override
    { if (result) *result = nullptr; return E_NOINTERFACE; }

    // Newer shell clients obtain IFolderView through IWebBrowserApp.Document;
    // older clients use IShellBrowser.QueryActiveShellView instead.
    HRESULT STDMETHODCALLTYPE get_Document(IDispatch **result) override
    { return QueryInterface(IID_IDispatch, reinterpret_cast<void **>(result)); }
    HRESULT STDMETHODCALLTYPE get_Application(IDispatch **result) override { return get_Document(result); }
    HRESULT STDMETHODCALLTYPE get_Parent(IDispatch **result) override { return get_Document(result); }
    HRESULT STDMETHODCALLTYPE get_Container(IDispatch **result) override { return get_Document(result); }
    HRESULT STDMETHODCALLTYPE get_HWND(SHANDLE_PTR *result) override
    { if (!result) return E_POINTER; *result = reinterpret_cast<SHANDLE_PTR>(window_); return S_OK; }
    HRESULT STDMETHODCALLTYPE get_LocationName(BSTR *result) override { return string_result(folder_.filename().c_str(), result); }
    HRESULT STDMETHODCALLTYPE get_LocationURL(BSTR *result) override
    {
        if (!result) return E_POINTER;
        Microsoft::WRL::ComPtr<IShellItem> item;
        auto hr = SHCreateItemFromParsingName(folder_.c_str(), nullptr, IID_PPV_ARGS(&item));
        PWSTR url = nullptr;
        if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_URL, &url);
        *result = SUCCEEDED(hr) ? SysAllocString(url) : nullptr;
        CoTaskMemFree(url);
        return FAILED(hr) ? hr : *result ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE get_Name(BSTR *result) override { return string_result(L"pbFiler", result); }
    HRESULT STDMETHODCALLTYPE get_Type(BSTR *result) override { return string_result(L"Folder", result); }
    HRESULT STDMETHODCALLTYPE get_FullName(BSTR *result) override { return string_result(L"", result); }
    HRESULT STDMETHODCALLTYPE get_Path(BSTR *result) override { return string_result(folder_.c_str(), result); }
    HRESULT STDMETHODCALLTYPE get_StatusText(BSTR *result) override { return string_result(L"", result); }
    HRESULT STDMETHODCALLTYPE get_Visible(VARIANT_BOOL *result) override
    { if (!result) return E_POINTER; *result = IsWindowVisible(window_) ? VARIANT_TRUE : VARIANT_FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TopLevelContainer(VARIANT_BOOL *result) override
    { if (!result) return E_POINTER; *result = VARIANT_TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Busy(VARIANT_BOOL *result) override
    { if (!result) return E_POINTER; *result = VARIANT_FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GoBack() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoForward() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoHome() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoSearch() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Navigate(BSTR, VARIANT *, VARIANT *, VARIANT *, VARIANT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Refresh2(VARIANT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stop() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Left(long *value) override { return long_result(value); }
    HRESULT STDMETHODCALLTYPE put_Left(long) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Top(long *value) override { return long_result(value); }
    HRESULT STDMETHODCALLTYPE put_Top(long) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Width(long *value) override { return long_result(value); }
    HRESULT STDMETHODCALLTYPE put_Width(long) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Height(long *value) override { return long_result(value); }
    HRESULT STDMETHODCALLTYPE put_Height(long) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Quit() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ClientToWindow(int *, int *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE PutProperty(BSTR, VARIANT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetProperty(BSTR, VARIANT *value) override
    { if (value) VariantInit(value); return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_Visible(VARIANT_BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_StatusBar(VARIANT_BOOL *value) override { return get_Busy(value); }
    HRESULT STDMETHODCALLTYPE put_StatusBar(VARIANT_BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_StatusText(BSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_ToolBar(int *value) override
    { if (!value) return E_POINTER; *value = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_ToolBar(int) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_MenuBar(VARIANT_BOOL *value) override { return get_Busy(value); }
    HRESULT STDMETHODCALLTYPE put_MenuBar(VARIANT_BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_FullScreen(VARIANT_BOOL *value) override { return get_Busy(value); }
    HRESULT STDMETHODCALLTYPE put_FullScreen(VARIANT_BOOL) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE SelectAndPositionItems(UINT count, PCUITEMID_CHILD_ARRAY items,
                                                       POINT *, DWORD flags) override
    {
        if (count && !items) return E_POINTER;
        if (!count) return SelectItem(nullptr, static_cast<SVSIF>(flags));
        for (UINT i = 0; i < count; ++i) {
            const auto hr = SelectItem(items[i], static_cast<SVSIF>(
                i ? flags & ~SVSI_DESELECTOTHERS : flags));
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentViewMode(UINT *mode) override
    { if (!mode) return E_POINTER; *mode = FVM_DETAILS; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetCurrentViewMode(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFolder(REFIID, void **result) override
    { if (result) *result = nullptr; return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE Item(int, PITEMID_CHILD *item) override
    { if (item) *item = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ItemCount(UINT, int *count) override
    { if (count) *count = 0; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Items(UINT, REFIID, void **result) override
    { if (result) *result = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSelectionMarkedItem(int *item) override
    { if (item) *item = -1; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFocusedItem(int *item) override
    { if (item) *item = -1; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetItemPosition(PCUITEMID_CHILD, POINT *point) override
    { if (point) *point = {}; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSpacing(POINT *point) override
    { if (point) *point = {}; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDefaultSpacing(POINT *point) override
    { if (point) *point = {}; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAutoArrange() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SelectItem(int, DWORD) override { return E_NOTIMPL; }

private:
    static HRESULT string_result(const wchar_t *text, BSTR *result)
    { if (!result) return E_POINTER; *result = SysAllocString(text); return *result ? S_OK : E_OUTOFMEMORY; }
    static HRESULT long_result(long *result)
    { if (!result) return E_POINTER; *result = 0; return S_OK; }
    ~ShellWindow() = default;
    void revoke()
    {
        const auto cookie = std::exchange(cookie_, 0L);
        if (windows_ && cookie) windows_->Revoke(cookie);
        windows_.Reset();
    }
    std::atomic<ULONG> references_{1};
    HWND window_ = nullptr;
    Selection selection_;
    std::filesystem::path folder_;
    Microsoft::WRL::ComPtr<IShellWindows> windows_;
    long cookie_ = 0;
};

} // namespace pbfiler::platform
