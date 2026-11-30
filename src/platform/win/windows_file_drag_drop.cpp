#include "platform/file_drag_drop.h"
#include "core/path.h"

#include "platform/file_drag_drop_internal.h"
#include "platform/win/windows_file_drag_drop_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objidl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <string_view>
#include <utility>

namespace pbfiler::platform {
namespace {

using namespace file_drag_drop_detail;

constexpr DWORD known_drop_effects =
    DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;

UINT preferred_effect_format() noexcept
{
    static const UINT value = RegisterClipboardFormatW(L"Preferred DropEffect");
    return value;
}

UINT tab_reference_format() noexcept
{
    static const UINT value = RegisterClipboardFormatW(
        (L"pbFiler.TabReference." + std::to_wstring(GetCurrentProcessId())).c_str());
    return value;
}

UINT shell_id_list_format() noexcept
{
    static const UINT value = RegisterClipboardFormatW(L"Shell IDList Array");
    return value;
}

bool sanitize_tab_reference(const std::vector<std::filesystem::path> &input,
    std::vector<std::filesystem::path> &output, std::string &error)
{
    if (input.size() == 1 && path::is_shell_namespace(input.front())
        && input.front().native().find(L'\0') == std::wstring::npos) {
        output = input; error.clear(); return true;
    }
    return sanitize_paths(input, output, error);
}

UINT performed_effect_format() noexcept
{
    static const UINT value = RegisterClipboardFormatW(L"Performed DropEffect");
    return value;
}

UINT logical_performed_effect_format() noexcept
{
    static const UINT value =
        RegisterClipboardFormatW(L"Logical Performed DropEffect");
    return value;
}

UINT paste_succeeded_format() noexcept
{
    static const UINT value = RegisterClipboardFormatW(L"Paste Succeeded");
    return value;
}

DWORD native_effects(FileDragEffect effects) noexcept
{
    DWORD result = DROPEFFECT_NONE;
    if (has_file_drag_effect(effects, FileDragEffect::Copy)) {
        result |= DROPEFFECT_COPY;
    }
    if (has_file_drag_effect(effects, FileDragEffect::Move)) {
        result |= DROPEFFECT_MOVE;
    }
    if (has_file_drag_effect(effects, FileDragEffect::Link)) {
        result |= DROPEFFECT_LINK;
    }
    return result;
}

FileDragEffect portable_effects(DWORD effects) noexcept
{
    FileDragEffect result = FileDragEffect::None;
    if ((effects & DROPEFFECT_COPY) != 0) result |= FileDragEffect::Copy;
    if ((effects & DROPEFFECT_MOVE) != 0) result |= FileDragEffect::Move;
    if ((effects & DROPEFFECT_LINK) != 0) result |= FileDragEffect::Link;
    return result;
}

std::string windows_error(DWORD code)
{
    wchar_t *buffer = nullptr;
    const DWORD count = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER
            | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t *>(&buffer), 0, nullptr);
    std::wstring message = count && buffer
        ? std::wstring(buffer, count) : std::wstring(L"Windows error");
    if (buffer) LocalFree(buffer);
    while (!message.empty()
           && (message.back() == L'\r' || message.back() == L'\n'
               || message.back() == L' ' || message.back() == L'.')) {
        message.pop_back();
    }
    if (message.empty()) message = L"Windows error";
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        message.data(), static_cast<int>(message.size()), nullptr, 0,
        nullptr, nullptr);
    if (bytes <= 0) return "Windows error " + std::to_string(code);
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, message.data(),
        static_cast<int>(message.size()), result.data(), bytes, nullptr, nullptr);
    return result;
}

std::string hresult_error(HRESULT result)
{
    return windows_error(static_cast<DWORD>(result));
}

class ScopedOleApartment {
public:
    ScopedOleApartment() noexcept
        : result_(OleInitialize(nullptr)), thread_(GetCurrentThreadId())
    {
        uninitialize_ = SUCCEEDED(result_);
    }

    ~ScopedOleApartment()
    {
        if (uninitialize_ && GetCurrentThreadId() == thread_) {
            OleUninitialize();
        }
    }

    bool ready() const noexcept { return SUCCEEDED(result_); }
    HRESULT result() const noexcept { return result_; }

private:
    HRESULT result_ = E_FAIL;
    DWORD thread_ = 0;
    bool uninitialize_ = false;
};

template <typename Interface>
class ScopedComReference {
public:
    explicit ScopedComReference(Interface *value = nullptr) noexcept
        : value_(value) {}
    ~ScopedComReference()
    {
        if (value_) {
            try {
                value_->Release();
            } catch (...) {
            }
        }
    }
    Interface *get() const noexcept { return value_; }
    Interface *operator->() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ != nullptr; }

private:
    Interface *value_ = nullptr;
};

class ScopedStgMedium {
public:
    ScopedStgMedium() = default;
    ~ScopedStgMedium() noexcept
    {
        if (active_) {
            try {
                ReleaseStgMedium(&value_);
            } catch (...) {
            }
        }
    }
    STGMEDIUM *put() noexcept
    {
        value_ = {};
        active_ = true;
        return &value_;
    }
    STGMEDIUM &get() noexcept { return value_; }
    void release() noexcept { active_ = false; }

private:
    STGMEDIUM value_{};
    bool active_ = false;
};

class ScopedGlobalLock {
public:
    explicit ScopedGlobalLock(HGLOBAL storage) noexcept
        : storage_(storage), value_(storage ? GlobalLock(storage) : nullptr) {}
    ~ScopedGlobalLock() { if (value_) GlobalUnlock(storage_); }

    void *get() const noexcept { return value_; }

private:
    HGLOBAL storage_ = nullptr;
    void *value_ = nullptr;
};

HRESULT make_hdrop_medium(const std::vector<std::filesystem::path> &paths,
                          STGMEDIUM *medium) noexcept
{
    if (!medium) return E_POINTER;
    *medium = {};
    try {
        std::size_t characters = 1; // final terminator after all path terminators
        for (const auto &path : paths) {
            const auto &native = path.native();
            if (native.size() > std::numeric_limits<std::size_t>::max()
                    - characters - 1) {
                return E_OUTOFMEMORY;
            }
            characters += native.size() + 1;
        }
        if (characters > (std::numeric_limits<SIZE_T>::max()
                - sizeof(DROPFILES)) / sizeof(wchar_t)) {
            return E_OUTOFMEMORY;
        }
        const SIZE_T bytes = sizeof(DROPFILES)
            + static_cast<SIZE_T>(characters * sizeof(wchar_t));
        HGLOBAL storage = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!storage) return E_OUTOFMEMORY;
        void *locked = GlobalLock(storage);
        if (!locked) {
            const DWORD error = GetLastError();
            GlobalFree(storage);
            return HRESULT_FROM_WIN32(error ? error : ERROR_LOCK_FAILED);
        }
        auto *drop = static_cast<DROPFILES *>(locked);
        drop->pFiles = sizeof(DROPFILES);
        drop->fWide = TRUE;
        auto *cursor = reinterpret_cast<wchar_t *>(
            static_cast<unsigned char *>(locked) + sizeof(DROPFILES));
        for (const auto &path : paths) {
            const auto &native = path.native();
            if (!native.empty()) {
                std::memcpy(cursor, native.data(), native.size() * sizeof(wchar_t));
            }
            cursor += native.size() + 1;
        }
        GlobalUnlock(storage);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = storage;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT make_dword_medium(DWORD value, STGMEDIUM *medium) noexcept
{
    if (!medium) return E_POINTER;
    *medium = {};
    HGLOBAL storage = GlobalAlloc(GMEM_MOVEABLE, sizeof(value));
    if (!storage) return E_OUTOFMEMORY;
    void *locked = GlobalLock(storage);
    if (!locked) {
        const DWORD error = GetLastError();
        GlobalFree(storage);
        return HRESULT_FROM_WIN32(error ? error : ERROR_LOCK_FAILED);
    }
    std::memcpy(locked, &value, sizeof(value));
    GlobalUnlock(storage);
    medium->tymed = TYMED_HGLOBAL;
    medium->hGlobal = storage;
    medium->pUnkForRelease = nullptr;
    return S_OK;
}

HRESULT make_shell_id_list_medium(
    const std::vector<std::filesystem::path> &paths, STGMEDIUM *medium) noexcept
{
    if (!medium) return E_POINTER;
    *medium = {};
    try {
        // An empty parent PIDL denotes the desktop. Absolute child PIDLs then
        // describe selections spanning multiple folders as well as one folder.
        struct PidlDeleter {
            using pointer = PIDLIST_ABSOLUTE;
            void operator()(pointer item) const noexcept { CoTaskMemFree(item); }
        };
        std::vector<std::unique_ptr<ITEMIDLIST, PidlDeleter>> items;
        const SIZE_T header_size = sizeof(UINT) + (paths.size() + 1) * sizeof(UINT);
        SIZE_T bytes = header_size + sizeof(USHORT);
        for (const auto &source : paths) {
            PIDLIST_ABSOLUTE item = nullptr;
            const auto normalized = path::normalize(source);
            const HRESULT parsed = SHParseDisplayName(normalized.c_str(), nullptr,
                                                      &item, 0, nullptr);
            if (FAILED(parsed)) return parsed;
            items.emplace_back(item);
            bytes += ILGetSize(item);
            if (bytes > std::numeric_limits<UINT>::max()) return E_OUTOFMEMORY;
        }
        HGLOBAL storage = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!storage) return E_OUTOFMEMORY;
        auto *cida = static_cast<CIDA *>(GlobalLock(storage));
        if (!cida) {
            GlobalFree(storage);
            return E_OUTOFMEMORY;
        }
        cida->cidl = static_cast<UINT>(items.size());
        cida->aoffset[0] = static_cast<UINT>(header_size);
        SIZE_T offset = header_size + sizeof(USHORT);
        for (std::size_t index = 0; index < items.size(); ++index) {
            cida->aoffset[index + 1] = static_cast<UINT>(offset);
            const auto size = ILGetSize(items[index].get());
            std::memcpy(reinterpret_cast<unsigned char *>(cida) + offset,
                        items[index].get(), size);
            offset += size;
        }
        GlobalUnlock(storage);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = storage;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT make_unicode_path_text_medium(
    const std::vector<std::filesystem::path> &paths,
    STGMEDIUM *medium) noexcept
{
    if (!medium) return E_POINTER;
    *medium = {};
    try {
        std::size_t characters = 1;
        for (std::size_t index = 0; index < paths.size(); ++index) {
            const auto &native = paths[index].native();
            const std::size_t separator = index == 0 ? 0 : 2;
            if (native.size() > std::numeric_limits<std::size_t>::max()
                    - characters - separator) {
                return E_OUTOFMEMORY;
            }
            characters += native.size() + separator;
        }
        if (characters > std::numeric_limits<SIZE_T>::max() / sizeof(wchar_t)) {
            return E_OUTOFMEMORY;
        }
        HGLOBAL storage = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT,
            static_cast<SIZE_T>(characters * sizeof(wchar_t)));
        if (!storage) return E_OUTOFMEMORY;
        auto *cursor = static_cast<wchar_t *>(GlobalLock(storage));
        if (!cursor) {
            const DWORD error = GetLastError();
            GlobalFree(storage);
            return HRESULT_FROM_WIN32(error ? error : ERROR_LOCK_FAILED);
        }
        for (std::size_t index = 0; index < paths.size(); ++index) {
            if (index != 0) {
                *cursor++ = L'\r';
                *cursor++ = L'\n';
            }
            const auto &native = paths[index].native();
            if (!native.empty()) {
                std::memcpy(cursor, native.data(), native.size() * sizeof(wchar_t));
                cursor += native.size();
            }
        }
        GlobalUnlock(storage);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = storage;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

std::optional<DWORD> dword_from_medium(const STGMEDIUM &medium) noexcept
{
    if (medium.tymed != TYMED_HGLOBAL || !medium.hGlobal
        || GlobalSize(medium.hGlobal) < sizeof(DWORD)) {
        return std::nullopt;
    }
    const void *locked = GlobalLock(medium.hGlobal);
    if (!locked) return std::nullopt;
    DWORD value = 0;
    std::memcpy(&value, locked, sizeof(value));
    GlobalUnlock(medium.hGlobal);
    return value & known_drop_effects;
}

bool format_matches(const FORMATETC *format, CLIPFORMAT expected) noexcept
{
    return format && format->cfFormat == expected
        && (format->tymed & TYMED_HGLOBAL) != 0
        && format->dwAspect == DVASPECT_CONTENT
        && format->lindex == -1;
}

class FormatEnumerator final : public IEnumFORMATETC {
public:
    explicit FormatEnumerator(std::vector<FORMATETC> formats,
                              std::size_t index = 0)
        : formats_(std::move(formats)), index_(index) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id,
                                             void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (IsEqualIID(interface_id, IID_IUnknown)
            || IsEqualIID(interface_id, IID_IEnumFORMATETC)) {
            *object = static_cast<IEnumFORMATETC *>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = references_.fetch_sub(
            1, std::memory_order_acq_rel) - 1;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG requested, FORMATETC *formats,
                                   ULONG *fetched) override
    {
        if (!formats || (requested != 1 && !fetched)) return E_POINTER;
        ULONG count = 0;
        while (count < requested && index_ < formats_.size()) {
            formats[count] = formats_[index_];
            formats[count].ptd = nullptr;
            ++count;
            ++index_;
        }
        if (fetched) *fetched = count;
        return count == requested ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG count) override
    {
        const auto available = formats_.size() - index_;
        const auto skipped = std::min<std::size_t>(count, available);
        index_ += skipped;
        return skipped == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Reset() override
    {
        index_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC **clone) override
    {
        if (!clone) return E_POINTER;
        *clone = nullptr;
        try {
            auto *copy = new (std::nothrow) FormatEnumerator(formats_, index_);
            if (!copy) return E_OUTOFMEMORY;
            *clone = copy;
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

private:
    std::atomic<ULONG> references_{1};
    std::vector<FORMATETC> formats_;
    std::size_t index_ = 0;
};

class FileDataObject final : public IDataObject {
public:
    FileDataObject(std::vector<std::filesystem::path> paths,
                   DWORD allowed, DWORD preferred, bool tab_reference = false)
        : paths_(std::move(paths)), allowed_(allowed), preferred_(preferred),
          tab_reference_(tab_reference) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id,
                                             void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (IsEqualIID(interface_id, IID_IUnknown)
            || IsEqualIID(interface_id, IID_IDataObject)) {
            *object = static_cast<IDataObject *>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = references_.fetch_sub(
            1, std::memory_order_acq_rel) - 1;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC *format,
                                      STGMEDIUM *medium) override
    {
        if (!format || !medium) return E_POINTER;
        if (format_matches(format, tab_reference_ ? static_cast<CLIPFORMAT>(tab_reference_format()) : CF_HDROP)) {
            return make_hdrop_medium(paths_, medium);
        }
        if (!tab_reference_ && format_matches(format, CF_UNICODETEXT)) {
            return make_unicode_path_text_medium(paths_, medium);
        }
        if (!tab_reference_ && format_matches(format,
                static_cast<CLIPFORMAT>(shell_id_list_format()))) {
            return make_shell_id_list_medium(paths_, medium);
        }
        if (format_matches(format,
                           static_cast<CLIPFORMAT>(preferred_effect_format()))
            && preferred_ != DROPEFFECT_NONE) {
            return make_dword_medium(preferred_, medium);
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override
    {
        return DATA_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *format) override
    {
        if (format_matches(format, tab_reference_ ? static_cast<CLIPFORMAT>(tab_reference_format()) : CF_HDROP)
            || (!tab_reference_ && format_matches(format, CF_UNICODETEXT))
            || (!tab_reference_ && format_matches(format,
                static_cast<CLIPFORMAT>(shell_id_list_format())))
            || (preferred_ != DROPEFFECT_NONE && format_matches(format,
                static_cast<CLIPFORMAT>(preferred_effect_format())))) {
            return S_OK;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(
        FORMATETC *, FORMATETC *canonical) override
    {
        if (!canonical) return E_POINTER;
        canonical->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    HRESULT STDMETHODCALLTYPE SetData(FORMATETC *format, STGMEDIUM *medium,
                                      BOOL release) override
    {
        if (!format || !medium) return E_POINTER;
        const UINT id = format->cfFormat;
        if (id != performed_effect_format()
            && id != logical_performed_effect_format()
            && id != paste_succeeded_format()) {
            return DV_E_FORMATETC;
        }
        const auto effect = dword_from_medium(*medium);
        if (!effect) return DV_E_TYMED;
        if (id != paste_succeeded_format()) {
            performed_.store(*effect & allowed_, std::memory_order_release);
        }
        if (release) {
            try {
                ReleaseStgMedium(medium);
            } catch (...) {
                return E_UNEXPECTED;
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction,
                                            IEnumFORMATETC **enumerator) override
    {
        if (!enumerator) return E_POINTER;
        *enumerator = nullptr;
        if (direction != DATADIR_GET) return E_NOTIMPL;
        try {
            std::vector<FORMATETC> formats{
                {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
                {CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
            };
            if (tab_reference_) formats = {{static_cast<CLIPFORMAT>(tab_reference_format()),
                nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}};
            else formats.push_back({static_cast<CLIPFORMAT>(shell_id_list_format()),
                nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            if (preferred_ != DROPEFFECT_NONE) {
                formats.push_back({
                    static_cast<CLIPFORMAT>(preferred_effect_format()), nullptr,
                    DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            }
            auto *value = new (std::nothrow) FormatEnumerator(std::move(formats));
            if (!value) return E_OUTOFMEMORY;
            *enumerator = value;
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *,
                                      DWORD *) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    DWORD performed_effect() const noexcept
    {
        return performed_.load(std::memory_order_acquire) & allowed_;
    }

private:
    std::atomic<ULONG> references_{1};
    std::vector<std::filesystem::path> paths_;
    DWORD allowed_ = DROPEFFECT_NONE;
    DWORD preferred_ = DROPEFFECT_NONE;
    bool tab_reference_ = false;
    std::atomic<DWORD> performed_{DROPEFFECT_NONE};
};

class FileDropSource final : public IDropSource {
public:
    explicit FileDropSource(void *owner = nullptr, bool tab_reference = false,
        std::function<void(bool)> feedback = {},
        std::function<std::optional<FileDropPoint>()> cursor_position = {})
        : owner_(static_cast<HWND>(owner)), tab_reference_(tab_reference),
          feedback_(std::move(feedback)), cursor_position_(std::move(cursor_position)) {}
    bool released_outside_owner() const { return released_outside_owner_; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id,
                                             void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (IsEqualIID(interface_id, IID_IUnknown)
            || IsEqualIID(interface_id, IID_IDropSource)) {
            *object = static_cast<IDropSource *>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = references_.fetch_sub(
            1, std::memory_order_acq_rel) - 1;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape_pressed,
                                                DWORD key_state) override
    {
        if (escape_pressed) return DRAGDROP_S_CANCEL;
        if ((key_state & (MK_LBUTTON | MK_RBUTTON)) == 0) {
            released_outside_owner_ = cursor_outside_owner();
            return DRAGDROP_S_DROP;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override
    {
        if (tab_reference_) {
            const bool outside = cursor_outside_owner();
            if (feedback_) {
                try { feedback_(outside); } catch (...) {}
            }
            if (outside) {
                // The app handles this release as a tab transfer. Returning
                // S_OK prevents OLE from replacing our arrow with IDC_NO.
                SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
                return S_OK;
            }
        }
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    bool cursor_outside_owner() const noexcept
    {
        POINT cursor{};
        RECT bounds{};
        bool positioned = false;
        try {
            if (cursor_position_) {
                if (const auto point = cursor_position_()) {
                    cursor = {point->screen_x, point->screen_y};
                    positioned = true;
                }
            } else positioned = GetCursorPos(&cursor) != FALSE;
        } catch (...) {}
        return owner_ && positioned
            && GetWindowRect(owner_, &bounds) && !PtInRect(&bounds, cursor);
    }
    std::atomic<ULONG> references_{1};
    HWND owner_ = nullptr;
    bool tab_reference_ = false;
    std::function<void(bool)> feedback_;
    std::function<std::optional<FileDropPoint>()> cursor_position_;
    bool released_outside_owner_ = false;
};

HRESULT paths_from_data_object(IDataObject *data,
                               std::vector<std::filesystem::path> &paths,
                               std::string &error,
                               bool *deferred_preview = nullptr)
{
    if (!data) return E_POINTER;
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    FORMATETC private_format{static_cast<CLIPFORMAT>(tab_reference_format()),
        nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    // Shell IDataObject returns S_FALSE for an unsupported registered format.
    // Only S_OK advertises our private tab payload; otherwise read CF_HDROP.
    if (data->QueryGetData(&private_format) == S_OK) format = private_format;
    ScopedStgMedium medium;
    HRESULT result = data->GetData(&format, medium.put());
    if (FAILED(result)) return result;
    auto &storage = medium.get();
    if (storage.tymed != TYMED_HGLOBAL || !storage.hGlobal
        || GlobalSize(storage.hGlobal) < sizeof(DROPFILES)) {
        return DV_E_TYMED;
    }
    const SIZE_T total_bytes = GlobalSize(storage.hGlobal);
    if (total_bytes > sizeof(DROPFILES) + maximum_payload_bytes
            + 2 * sizeof(wchar_t)) {
        error = "CF_HDROP payload is too large";
        return DV_E_FORMATETC;
    }
    ScopedGlobalLock locked(storage.hGlobal);
    if (!locked.get()) return HRESULT_FROM_WIN32(GetLastError());
    DROPFILES header{};
    std::memcpy(&header, locked.get(), sizeof(header));
    if (!header.fWide || header.pFiles < sizeof(DROPFILES)
        || header.pFiles > total_bytes
        || total_bytes - header.pFiles < 2 * sizeof(wchar_t)
        || (total_bytes - header.pFiles) % sizeof(wchar_t) != 0) {
        error = "CF_HDROP is malformed or is not Unicode";
        return DV_E_FORMATETC;
    }

    try {
        std::vector<std::filesystem::path> candidates;
        const auto *bytes = static_cast<const unsigned char *>(locked.get())
            + header.pFiles;
        const std::size_t characters =
            (total_bytes - header.pFiles) / sizeof(wchar_t);
        const auto character_at = [bytes](std::size_t index) noexcept {
            wchar_t value = L'\0';
            std::memcpy(&value, bytes + index * sizeof(wchar_t), sizeof(value));
            return value;
        };
        std::size_t position = 0;
        bool terminated = false;
        while (position < characters) {
            if (character_at(position) == L'\0') {
                terminated = true;
                break;
            }
            const std::size_t start = position;
            while (position < characters && character_at(position) != L'\0') {
                ++position;
            }
            const std::size_t length = position - start;
            if (position == characters || !length
                || length > maximum_path_bytes / sizeof(wchar_t)) {
                error = "CF_HDROP contains an invalid path";
                return DV_E_FORMATETC;
            }
            std::wstring value(length, L'\0');
            std::memcpy(value.data(), bytes + start * sizeof(wchar_t),
                        length * sizeof(wchar_t));
            candidates.emplace_back(std::move(value));
            if (candidates.size() > maximum_path_count) {
                error = "CF_HDROP contains too many paths";
                return DV_E_FORMATETC;
            }
            ++position; // separator; the next loop sees the final terminator
        }
        if (!terminated || candidates.empty()) {
            error = candidates.empty() ? "CF_HDROP contains no paths"
                                       : "CF_HDROP is not double-NUL terminated";
            return DV_E_FORMATETC;
        }
        // WinRAR advertises archive-relative names while hovering, then replaces
        // them with extracted absolute paths when IDropSource permits the drop.
        // These names are previews only: never resolve them against our cwd or
        // pass them to a filesystem operation. Drop always uses strict decoding.
        if (deferred_preview && format.cfFormat == CF_HDROP
            && std::all_of(candidates.begin(), candidates.end(), [](const auto &value) {
                if (value.empty() || value.has_root_path()) return false;
                if (value.native().find_first_of(L":*?\"<>|") != std::wstring::npos) return false;
                for (const auto &part : value)
                    if (part == L".." || part == L".") return false;
                return true;
            })) {
            *deferred_preview = true;
            paths = std::move(candidates);
            return S_OK;
        }
        const bool sanitized = format.cfFormat == tab_reference_format()
            ? sanitize_tab_reference(candidates, paths, error)
            : sanitize_paths(candidates, paths, error);
        if (!sanitized) return DV_E_FORMATETC;
        return S_OK;
    } catch (const std::exception &exception) {
        error = exception.what();
        return E_OUTOFMEMORY;
    } catch (...) {
        error = "CF_HDROP decoding failed";
        return E_UNEXPECTED;
    }
}

DWORD preferred_effect_from_data_object(IDataObject *data)
{
    if (!data || !preferred_effect_format()) return DROPEFFECT_NONE;
    FORMATETC format{static_cast<CLIPFORMAT>(preferred_effect_format()),
        nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    ScopedStgMedium medium;
    if (FAILED(data->GetData(&format, medium.put()))) return DROPEFFECT_NONE;
    const auto result = dword_from_medium(medium.get());
    return result.value_or(DROPEFFECT_NONE);
}

FileDropModifiers modifiers_from_key_state(DWORD key_state) noexcept
{
    return {
        (key_state & MK_SHIFT) != 0,
        (key_state & MK_CONTROL) != 0,
        (GetKeyState(VK_MENU) & 0x8000) != 0,
        (key_state & MK_LBUTTON) != 0,
        (key_state & MK_RBUTTON) != 0,
    };
}

FileDragEffect proposed_effect(DWORD key_state, DWORD available,
                               DWORD preferred,
                               FileDragEffect fallback) noexcept
{
    const auto modifiers = modifiers_from_key_state(key_state);
    FileDragEffect requested = FileDragEffect::None;
    if ((modifiers.control && modifiers.shift) || modifiers.alt) {
        requested = FileDragEffect::Link;
    } else if (modifiers.control) {
        requested = FileDragEffect::Copy;
    } else if (modifiers.shift) {
        requested = FileDragEffect::Move;
    } else {
        requested = portable_effects(preferred);
    }
    return choose_effect(requested, portable_effects(available), fallback);
}

std::optional<std::wstring> volume_root(
    const std::filesystem::path &path) noexcept
{
    wchar_t root[MAX_PATH]{};
    if (!GetVolumePathNameW(path.c_str(), root,
                            static_cast<DWORD>(std::size(root)))) {
        return std::nullopt;
    }
    return std::wstring(root);
}

bool same_destination_volume(
    std::span<const std::filesystem::path> sources,
    const std::filesystem::path &destination) noexcept
{
    const auto target = volume_root(destination);
    if (!target || sources.empty()) return false;
    for (const auto &source : sources) {
        const auto value = volume_root(source);
        if (!value || CompareStringOrdinal(value->c_str(), -1,
                target->c_str(), -1, TRUE) != CSTR_EQUAL) {
            return false;
        }
    }
    return true;
}

class NativeFileDropTarget final : public IDropTarget {
public:
    NativeFileDropTarget(HWND owner, FileDropTargetOptions options)
        : owner_(owner), options_(std::move(options)) {}
    ~NativeFileDropTarget() { reset_session(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id,
                                             void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (IsEqualIID(interface_id, IID_IUnknown)
            || IsEqualIID(interface_id, IID_IDropTarget)) {
            *object = static_cast<IDropTarget *>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = references_.fetch_sub(
            1, std::memory_order_acq_rel) - 1;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *data, DWORD key_state,
                                        POINTL point, DWORD *effect) override
    {
        return enter(data, key_state, point, effect);
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD key_state, POINTL point,
                                       DWORD *effect) override
    {
        if (!effect) return E_POINTER;
        try {
            *effect = negotiate(FileDropPhase::Over, key_state, point);
        } catch (...) {
            *effect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override
    {
        try {
            POINTL point{};
            static_cast<void>(negotiate(FileDropPhase::Leave, 0, point));
        } catch (...) {
        }
        reset_session();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject *data, DWORD key_state,
                                   POINTL point, DWORD *effect) override
    {
        if (!effect) return E_POINTER;
        try {
            std::string ignored;
            std::vector<std::filesystem::path> refreshed;
            if (FAILED(paths_from_data_object(data, refreshed, ignored))) {
                *effect = DROPEFFECT_NONE;
                reset_session();
                return S_OK;
            }
            cached_paths_ = std::move(refreshed);
            if (data != data_) {
                clear_shell_target();
                if (data_) data_->Release();
                data_ = data;
                if (data_) data_->AddRef();
            }
            *effect = negotiate(FileDropPhase::Drop, key_state, point);
        } catch (...) {
            *effect = DROPEFFECT_NONE;
        }
        reset_session();
        return S_OK;
    }

    // Kept separate so DragEnter can preserve the input value before changing
    // the caller's effect output.
    HRESULT enter(IDataObject *data, DWORD key_state,
                  POINTL point, DWORD *effect) noexcept
    {
        if (!effect) return E_POINTER;
        try {
            reset_session();
            data_ = data;
            if (data_) data_->AddRef();
            source_effects_ = *effect & known_drop_effects;
            preferred_effect_ = preferred_effect_from_data_object(data);
            std::string ignored;
            if (FAILED(paths_from_data_object(data, cached_paths_, ignored,
                                             &deferred_source_paths_))) {
                reset_session();
                *effect = DROPEFFECT_NONE;
                return S_OK;
            }
            *effect = negotiate(FileDropPhase::Enter, key_state, point);
        } catch (...) {
            reset_session();
            *effect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

private:
    void clear_shell_target() noexcept
    {
        if (shell_target_) {
            if (shell_entered_) shell_target_->DragLeave();
            shell_target_->Release();
        }
        shell_target_ = nullptr;
        shell_entered_ = false;
        shell_path_.clear();
    }

    void reset_session() noexcept
    {
        clear_shell_target();
        if (data_) data_->Release();
        data_ = nullptr;
        cached_paths_.clear();
        deferred_source_paths_ = false;
        source_effects_ = preferred_effect_ = DROPEFFECT_NONE;
        drag_buttons_ = 0;
    }

    DWORD shell_effect(const std::filesystem::path &destination,
                       DWORD key_state, POINTL point, DWORD available)
    {
        // std::filesystem accepts '/', while Shell parsing requires native
        // separators. Normalize before resolving a folder or file handler.
        const auto native_destination = path::normalize(destination);
        if (shell_path_ != native_destination) {
            clear_shell_target();
            shell_path_ = native_destination;
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(SHParseDisplayName(native_destination.c_str(), nullptr, &pidl, 0, nullptr))) {
                IShellFolder *parent = nullptr;
                PCUITEMID_CHILD child = nullptr;
                if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&parent), &child))) {
                    parent->GetUIObjectOf(owner_, 1, &child, IID_IDropTarget,
                        nullptr, reinterpret_cast<void **>(&shell_target_));
                    parent->Release();
                }
                CoTaskMemFree(pidl);
            }
        }
        if (!shell_target_ || !data_) return DROPEFFECT_NONE;
        DWORD effect = available;
        const HRESULT result = shell_entered_
            ? shell_target_->DragOver(key_state, point, &effect)
            : shell_target_->DragEnter(data_, key_state, point, &effect);
        if (FAILED(result)) {
            clear_shell_target();
            return DROPEFFECT_NONE;
        }
        shell_entered_ = true;
        return effect & available;
    }

    DWORD negotiate(FileDropPhase phase, DWORD key_state, POINTL point)
    {
        if (phase == FileDropPhase::Enter || phase == FileDropPhase::Over)
            drag_buttons_ = key_state & (MK_LBUTTON | MK_RBUTTON);
        const DWORD available_native = source_effects_
            & native_effects(options_.allowed_effects)
            & (deferred_source_paths_ ? DROPEFFECT_COPY : known_drop_effects);
        if (phase != FileDropPhase::Leave
            && (available_native == DROPEFFECT_NONE || cached_paths_.empty())) {
            return DROPEFFECT_NONE;
        }
        std::filesystem::path destination;
        const FileDropPoint screen_point{
            static_cast<std::int32_t>(point.x),
            static_cast<std::int32_t>(point.y)};
        if (options_.destination) destination = options_.destination(screen_point);
        const DWORD attributes = destination.empty() ? INVALID_FILE_ATTRIBUTES
            : GetFileAttributesW(destination.c_str());
        const bool file_target = phase != FileDropPhase::Leave
            && options_.delegate_file_targets && attributes != INVALID_FILE_ATTRIBUTES
            && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
        const bool deferred_target = phase != FileDropPhase::Leave
            && deferred_source_paths_ && options_.delegate_file_targets
            && attributes != INVALID_FILE_ATTRIBUTES && destination.is_absolute();
        if (file_target || deferred_target) {
            // The Shell handler decides which file types accept a drop and how
            // they consume it. Preserve IDataObject, modifiers, and lifecycle.
            std::string error;
            const bool preview = deferred_source_paths_ && phase != FileDropPhase::Drop;
            const DWORD negotiated = (preview
                || validate_destination(cached_paths_, destination, error))
                // Drop's key state has no pressed button. The final hover must
                // retain the initiating button or CExeDropTarget interprets a
                // left drag as a right drag and opens its context menu.
                ? shell_effect(destination, key_state | drag_buttons_, point, available_native)
                : DROPEFFECT_NONE;
            const auto proposed = clamp_effect(portable_effects(negotiated),
                                                portable_effects(available_native));
            const FileDropEvent event{phase,
                preview ? std::span<const std::filesystem::path>{} : cached_paths_, destination,
                portable_effects(source_effects_), proposed,
                modifiers_from_key_state(key_state), screen_point, true,
                deferred_source_paths_};
            const auto approved = options_.handler ? options_.handler(event) : FileDragEffect::None;
            DWORD effect = native_effects(approved) & negotiated;
            if (phase == FileDropPhase::Drop && effect && shell_target_ && shell_entered_) {
                const HRESULT result = shell_target_->Drop(data_, key_state, point, &effect);
                shell_entered_ = false; // Drop, rather than DragLeave, ends this session.
                if (FAILED(result)) effect = DROPEFFECT_NONE;
            }
            return effect & available_native;
        }
        // A deferred source has no stable filesystem reference for bookmarks,
        // virtual folders, or an asynchronous path-only transfer.
        if (deferred_source_paths_ && phase != FileDropPhase::Leave) {
            clear_shell_target();
            return DROPEFFECT_NONE;
        }
        clear_shell_target();
        auto proposed = phase == FileDropPhase::Leave
            ? FileDragEffect::None
            : proposed_effect(key_state, available_native,
                preferred_effect_, options_.fallback_effect);
        const auto modifiers = modifiers_from_key_state(key_state);
        if (phase != FileDropPhase::Leave && !modifiers.control
            && !modifiers.shift && !modifiers.alt) {
            proposed = choose_effect(
                same_destination_volume(cached_paths_, destination)
                    ? FileDragEffect::Move : FileDragEffect::Copy,
                portable_effects(available_native), options_.fallback_effect);
        }
        if (phase != FileDropPhase::Leave && options_.reject_recursive_drop
            && proposed != FileDragEffect::Link) {
            if (destination.empty()) return DROPEFFECT_NONE;
            std::string error;
            if (!validate_destination(cached_paths_, destination, error)) {
                return DROPEFFECT_NONE;
            }
        }
        if (!options_.handler) return DROPEFFECT_NONE;
        const FileDropEvent event{
            phase,
            std::span<const std::filesystem::path>(cached_paths_),
            std::move(destination),
            portable_effects(source_effects_),
            proposed,
            modifiers,
            screen_point,
        };
        const auto accepted = options_.handler(event);
        return native_effects(clamp_effect(
            accepted, portable_effects(available_native)));
    }

    std::atomic<ULONG> references_{1};
    HWND owner_ = nullptr;
    FileDropTargetOptions options_;
    IDataObject *data_ = nullptr;
    IDropTarget *shell_target_ = nullptr;
    std::filesystem::path shell_path_;
    bool shell_entered_ = false;
    bool deferred_source_paths_ = false;
    DWORD drag_buttons_ = 0;
    std::vector<std::filesystem::path> cached_paths_;
    DWORD source_effects_ = DROPEFFECT_NONE;
    DWORD preferred_effect_ = DROPEFFECT_NONE;
};

} // namespace

namespace windows_file_drag_drop_detail {
IDropTarget *make_drop_target(HWND owner, FileDropTargetOptions options)
{
    return new (std::nothrow) NativeFileDropTarget(owner, std::move(options));
}
IDataObject *make_data_object(std::vector<std::filesystem::path> paths,
                             DWORD allowed, DWORD preferred, bool tab_reference)
{
    return new (std::nothrow) FileDataObject(std::move(paths), allowed, preferred, tab_reference);
}
IDropSource *make_drop_source(HWND owner, bool tab_reference,
    std::function<void(bool)> feedback,
    std::function<std::optional<FileDropPoint>()> cursor_position)
{
    return new (std::nothrow) FileDropSource(owner, tab_reference, std::move(feedback),
        std::move(cursor_position));
}
}

struct FileDropTargetRegistration::Impl {
    HWND window = nullptr;
    IDropTarget *target = nullptr;
    DWORD thread = 0;
    bool registered = false;
    bool ole_uninitialize = false;
    std::string error;

    ~Impl() { reset(); }

    void reset() noexcept
    {
        const bool same_thread = !thread || GetCurrentThreadId() == thread;
        if (registered && window) {
            const HRESULT result = RevokeDragDrop(window);
            if (FAILED(result) && error.empty()) {
                try {
                    error = hresult_error(result);
                } catch (...) {
                }
            }
            registered = false;
        }
        if (target) {
            target->Release();
            target = nullptr;
        }
        window = nullptr;
        if (ole_uninitialize && same_thread) OleUninitialize();
        ole_uninitialize = false;
        if (!same_thread && error.empty()) {
            try {
                error =
                    "drop target must be destroyed on its registering UI thread";
            } catch (...) {
            }
        }
    }
};

FileDragResult begin_file_drag(const FileDragRequest &request) noexcept
{
    FileDragResult result;
    try {
        std::vector<std::filesystem::path> paths;
        const bool sanitized = request.tab_reference
            ? sanitize_tab_reference(request.paths, paths, result.error)
            : sanitize_paths(request.paths, paths, result.error);
        if (!sanitized) return result;
        const DWORD allowed = native_effects(request.allowed_effects);
        if (allowed == DROPEFFECT_NONE) {
            result.error = "file drag has no allowed copy/move/link effect";
            return result;
        }
        if (request.owner_native_window) {
            const auto window = static_cast<HWND>(request.owner_native_window);
            if (!IsWindow(window)) {
                result.error = "file drag owner is not a valid HWND";
                return result;
            }
            if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) {
                result.error = "file drag must start on the owner window's UI thread";
                return result;
            }
        }
        ScopedOleApartment apartment;
        if (!apartment.ready()) {
            result.error = apartment.result() == RPC_E_CHANGED_MODE
                ? "file drag requires an OLE STA UI thread"
                : hresult_error(apartment.result());
            return result;
        }
        const auto preferred = request.preferred_effect == FileDragEffect::None
            ? DROPEFFECT_NONE
            : native_effects(choose_effect(request.preferred_effect,
                request.allowed_effects, FileDragEffect::Copy));
        ScopedComReference data(new (std::nothrow) FileDataObject(
            std::move(paths), allowed, preferred, request.tab_reference));
        ScopedComReference source(new (std::nothrow) FileDropSource(
            request.owner_native_window, request.tab_reference, request.tab_feedback));
        if (!data || !source) {
            result.error = "file drag allocation failed";
            return result;
        }
        DWORD performed = DROPEFFECT_NONE;
        const HRESULT drag_result = request.owner_native_window
            ? SHDoDragDrop(static_cast<HWND>(request.owner_native_window),
                data.get(), source.get(), allowed, &performed)
            : DoDragDrop(data.get(), source.get(), allowed, &performed);
        const DWORD reported = data->performed_effect();
        result.released_outside_owner = request.tab_reference
            && source->released_outside_owner();
        if (drag_result == DRAGDROP_S_DROP) {
            result.status = FileDragStatus::Dropped;
            result.effect = portable_effects(reported ? reported : performed);
        } else if (drag_result == DRAGDROP_S_CANCEL) {
            result.status = FileDragStatus::Cancelled;
        } else {
            result.error = hresult_error(drag_result);
        }
    } catch (const std::exception &exception) {
        result.error = exception.what();
    } catch (...) {
        result.error = "unexpected exception while starting file drag";
    }
    return result;
}

FileDropDecodeResult decode_slint_file_drop(
    const SlintFileDropInput &input) noexcept
{
    return decode_slint_input(input);
}

bool validate_file_drop_destination(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    std::string &error) noexcept
{
    return validate_destination(sources, destination, error);
}

std::optional<FileDropLogicalPoint> file_drop_point_to_window(
    void *native_window, FileDropPoint point) noexcept
{
    const auto window = static_cast<HWND>(native_window);
    if (!window || !IsWindow(window)) return std::nullopt;
    POINT client{point.screen_x, point.screen_y};
    if (!ScreenToClient(window, &client)) return std::nullopt;
    const UINT dpi = GetDpiForWindow(window);
    const float scale = static_cast<float>(dpi ? dpi : 96U) / 96.0f;
    return FileDropLogicalPoint{client.x / scale, client.y / scale};
}

FileDropTargetRegistration::FileDropTargetRegistration() noexcept = default;
FileDropTargetRegistration::~FileDropTargetRegistration() = default;
FileDropTargetRegistration::FileDropTargetRegistration(
    FileDropTargetRegistration &&) noexcept = default;
FileDropTargetRegistration &FileDropTargetRegistration::operator=(
    FileDropTargetRegistration &&) noexcept = default;

FileDropTargetRegistration::FileDropTargetRegistration(
    std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

bool FileDropTargetRegistration::valid() const noexcept
{
    return impl_ && impl_->registered;
}

const std::string &FileDropTargetRegistration::error() const noexcept
{
    static const std::string empty;
    return impl_ ? impl_->error : empty;
}

void FileDropTargetRegistration::reset() noexcept
{
    if (impl_) impl_->reset();
}

FileDropTargetRegistration register_file_drop_target(
    void *native_window, FileDropTargetOptions options) noexcept
{
    std::unique_ptr<FileDropTargetRegistration::Impl> impl;
    try {
        impl = std::make_unique<FileDropTargetRegistration::Impl>();
        impl->thread = GetCurrentThreadId();
        impl->window = static_cast<HWND>(native_window);
        if (!impl->window || !IsWindow(impl->window)) {
            impl->error = "drop target requires a valid HWND";
            return FileDropTargetRegistration(std::move(impl));
        }
        if (GetWindowThreadProcessId(impl->window, nullptr) != impl->thread) {
            impl->error = "drop target must be registered on the HWND UI thread";
            return FileDropTargetRegistration(std::move(impl));
        }
        if (!options.handler) {
            impl->error = "drop target requires an event handler";
            return FileDropTargetRegistration(std::move(impl));
        }
        const HRESULT ole_result = OleInitialize(nullptr);
        if (FAILED(ole_result)) {
            impl->error = ole_result == RPC_E_CHANGED_MODE
                ? "drop target requires an OLE STA UI thread"
                : hresult_error(ole_result);
            return FileDropTargetRegistration(std::move(impl));
        }
        impl->ole_uninitialize = true;
        const bool replace_existing = options.replace_existing_target;
        impl->target = windows_file_drag_drop_detail::make_drop_target(
            impl->window, std::move(options));
        if (!impl->target) {
            impl->error = "drop target allocation failed";
            return FileDropTargetRegistration(std::move(impl));
        }
        HRESULT registration = RegisterDragDrop(impl->window, impl->target);
        if (registration == DRAGDROP_E_ALREADYREGISTERED && replace_existing) {
            const HRESULT revoke = RevokeDragDrop(impl->window);
            if (FAILED(revoke)) {
                impl->error = hresult_error(revoke);
                return FileDropTargetRegistration(std::move(impl));
            }
            registration = RegisterDragDrop(impl->window, impl->target);
        }
        if (FAILED(registration)) {
            impl->error = registration == DRAGDROP_E_ALREADYREGISTERED
                ? "HWND already has an OLE drop target"
                : hresult_error(registration);
            return FileDropTargetRegistration(std::move(impl));
        }
        impl->registered = true;
        return FileDropTargetRegistration(std::move(impl));
    } catch (const std::exception &exception) {
        if (impl) {
            try {
                impl->error = exception.what();
            } catch (...) {
            }
            return FileDropTargetRegistration(std::move(impl));
        }
        return {};
    } catch (...) {
        if (impl) {
            try {
                impl->error =
                    "drop target registration raised an unexpected exception";
            } catch (...) {
            }
            return FileDropTargetRegistration(std::move(impl));
        }
        return {};
    }
}

} // namespace pbfiler::platform
