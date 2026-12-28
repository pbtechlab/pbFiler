#include "platform/platform_actions.h"

#include "core/path.h"
#include "ops/file_history.h"
#include "platform/win/default_filer.h"
#include "platform/win/background_menu.h"
#include "platform/win/long_path_transfer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <lm.h>
#include <winnetwk.h>
#include <objbase.h>
#include <shellapi.h>
#include <sherrors.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <uxtheme.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pbfiler::platform {
namespace {

template <typename T>
class ComPtr {
public:
    ~ComPtr() { if (value_) value_->Release(); }
    T **put() { if (value_) { value_->Release(); value_ = nullptr; } return &value_; }
    T *get() const { return value_; }
    T *operator->() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }
private:
    T *value_ = nullptr;
};

class ComApartment {
public:
    ComApartment()
    {
        const auto result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        uninitialize_ = SUCCEEDED(result);
    }
    ~ComApartment() { if (uninitialize_) CoUninitialize(); }
private:
    bool uninitialize_ = false;
};

class ClipboardOwner {
public:
    ClipboardOwner() : window(CreateWindowExW(0, L"STATIC", L"pbFiler file clipboard",
        0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr)) {}
    ~ClipboardOwner() { if (window) DestroyWindow(window); }
    HWND window = nullptr;
};

std::string win_error(DWORD code)
{
    wchar_t *buffer = nullptr;
    const DWORD size = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER
            | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t *>(&buffer), 0, nullptr);
    std::wstring message = size && buffer ? std::wstring(buffer, size) : L"Windows error";
    if (buffer) {
        LocalFree(buffer);
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, message.data(),
        static_cast<int>(message.size()), nullptr, 0, nullptr, nullptr);
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, message.data(), static_cast<int>(message.size()),
        result.data(), bytes, nullptr, nullptr);
    return result;
}

bool supports_safe_removal(const std::filesystem::path &requested)
{
    const auto root = path::normalize(requested).root_path();
    const auto native = root.native();
    if (native.size() < 2 || native[1] != L':') return false;
    if (GetDriveTypeW(native.c_str()) == DRIVE_REMOVABLE) return true;

    const std::wstring device = LR"(\\.\)" + native.substr(0, 2);
    const HANDLE handle = CreateFileW(device.c_str(), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    STORAGE_HOTPLUG_INFO information{};
    information.Size = sizeof(information);
    DWORD returned = 0;
    const bool supported = DeviceIoControl(handle,
        IOCTL_STORAGE_GET_HOTPLUG_INFO, nullptr, 0, &information,
        sizeof(information), &returned, nullptr)
        && (information.MediaRemovable || information.DeviceHotplug);
    CloseHandle(handle);
    return supported;
}

std::string hresult_error(HRESULT result)
{
    return win_error(static_cast<DWORD>(result));
}

bool shell_item(const std::filesystem::path &path, ComPtr<IShellItem> &item,
                std::string &error, HRESULT *failure = nullptr)
{
    const auto native_path = path::for_shell(path::normalize(path));
    const auto result = SHCreateItemFromParsingName(native_path.c_str(), nullptr,
        IID_PPV_ARGS(item.put()));
    if (FAILED(result)) {
        if (failure) *failure = result;
        error = hresult_error(result);
        return false;
    }
    return true;
}

DWORD flags_for(CollisionPolicy collisions)
{
    // Let Explorer own collision/error UI and its session-wide undo stack.
    DWORD flags = FOF_NOCONFIRMMKDIR | FOF_ALLOWUNDO | FOFX_ADDUNDORECORD;
    if (collisions == CollisionPolicy::KeepBoth) {
        flags |= FOF_RENAMEONCOLLISION | FOFX_PRESERVEFILEEXTENSIONS;
    } else if (collisions == CollisionPolicy::Replace) {
        flags |= FOF_NOCONFIRMATION;
    }
    return flags;
}

constexpr HRESULT cancelled_hresult() noexcept
{
    return HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

bool is_cancelled_hresult(HRESULT result) noexcept
{
    return result == cancelled_hresult() || result == E_ABORT
        || result == COPYENGINE_E_USER_CANCELLED
        || result == COPYENGINE_E_CANCELLED;
}

std::filesystem::path shell_item_path(IShellItem *item) noexcept
{
    if (!item) {
        return {};
    }
    PWSTR raw = nullptr;
    HRESULT result = item->GetDisplayName(SIGDN_FILESYSPATH, &raw);
    if (FAILED(result)) {
        CoTaskMemFree(raw);
        raw = nullptr;
        result = item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &raw);
    }
    std::filesystem::path value;
    if (SUCCEEDED(result) && raw) {
        try {
            value = std::filesystem::path(raw);
        } catch (...) {
            value.clear();
        }
    }
    CoTaskMemFree(raw);
    return value;
}

std::optional<std::uintmax_t> estimate_total_bytes(
    const std::vector<std::filesystem::path> &sources,
    std::stop_token stop) noexcept
{
    std::uintmax_t total = 0;
    for (const auto &source : sources) {
        if (stop.stop_requested()) {
            return std::nullopt;
        }
        std::error_code error;
        if (!std::filesystem::is_regular_file(path::for_io(source), error) || error) {
            return std::nullopt;
        }
        const auto bytes = std::filesystem::file_size(path::for_io(source), error);
        if (error || bytes > std::numeric_limits<std::uintmax_t>::max() - total) {
            return std::nullopt;
        }
        total += bytes;
    }
    return total;
}

void notify_progress(const OperationControl &control,
                     const OperationResult &report,
                     const std::filesystem::path &current) noexcept
{
    if (!control.progress) {
        return;
    }
    try {
        control.progress({report.total,
            report.succeeded + report.failed + report.skipped,
            current, report.completed_bytes, report.total_bytes});
    } catch (...) {
        // Observers cannot unwind through the filesystem or COM boundary.
    }
}

enum class FileOperationKind {
    Copy,
    Move,
    Delete
};

std::wstring operation_path_key(const std::filesystem::path &value)
{
    auto key = path::for_shell(path::normalize(value)).native();
    std::transform(key.begin(), key.end(), key.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return key;
}

AccessIssue shell_access_issue(HRESULT hr)
{
    switch (hr) {
    case COPYENGINE_E_ACCESS_DENIED_SRC:
    case COPYENGINE_E_ACCESS_DENIED_DEST: return AccessIssue::Denied;
    case COPYENGINE_E_SHARING_VIOLATION_SRC:
    case COPYENGINE_E_SHARING_VIOLATION_DEST: return AccessIssue::Sharing;
    case COPYENGINE_E_ACCESSDENIED_READONLY: return AccessIssue::ReadOnly;
    default: return HRESULT_FACILITY(hr) == FACILITY_WIN32
        ? access_issue({static_cast<int>(HRESULT_CODE(hr)), std::system_category()}) : AccessIssue::Other;
    }
}

class FileOperationProgressSink final : public IFileOperationProgressSink {
public:
    FileOperationProgressSink(
        const std::vector<std::filesystem::path> &sources,
                              std::optional<std::uintmax_t> total_bytes,
                              FileOperationKind kind,
                              const OperationControl &control,
                              std::shared_ptr<FileHistory::Transaction> history = {})
        : kind_(kind), control_(control), requested_(sources),
          requested_completed_(sources.size(), false), history_(std::move(history))
    {
        for (std::size_t index = 0; index < requested_.size(); ++index) {
            requested_index_[operation_path_key(requested_[index])].push_back(index);
        }
        report_.total = sources.size();
        report_.total_bytes = total_bytes;
        if (total_bytes) {
            report_.completed_bytes = 0;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id,
                                             void **object) override
    {
        if (!object) {
            return E_POINTER;
        }
        *object = nullptr;
        if (IsEqualIID(interface_id, IID_IUnknown)
            || IsEqualIID(interface_id, IID_IFileOperationProgressSink)) {
            *object = static_cast<IFileOperationProgressSink *>(this);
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
        const auto remaining = references_.fetch_sub(
            1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE StartOperations() override
    {
        publish();
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT result) override
    {
        note_operation_result(result, FALSE, S_OK);
        publish();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem *, LPCWSTR) override
    {
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PostRenameItem(
        DWORD, IShellItem *, LPCWSTR, HRESULT, IShellItem *) override
    {
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PreMoveItem(
        DWORD, IShellItem *item, IShellItem *destination, LPCWSTR name) override
    {
        if (kind_ == FileOperationKind::Move) {
            const auto prepared = prepare_history(item, destination, name, true);
            if (FAILED(prepared)) return prepared;
        }
        return kind_ == FileOperationKind::Move
            ? begin_item(item) : cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PostMoveItem(
        DWORD, IShellItem *item, IShellItem *destination, LPCWSTR name,
        HRESULT result, IShellItem *created) override
    {
        if (FAILED(result) && kind_ == FileOperationKind::Move) {
            try {
                const auto source = shell_item_path(item);
                const auto parent = shell_item_path(destination);
                remember_failure(source, parent.empty() ? parent : parent / (name && *name
                    ? std::filesystem::path(name) : source.filename()), hresult_error(result), result);
            } catch (...) {}
        }
        if (kind_ == FileOperationKind::Move) finish_history(item, created, result, true);
        return kind_ == FileOperationKind::Move
            ? finish_item(item, result) : cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PreCopyItem(
        DWORD, IShellItem *item, IShellItem *destination, LPCWSTR name) override
    {
        if (kind_ == FileOperationKind::Copy) {
            const auto prepared = prepare_history(item, destination, name, false);
            if (FAILED(prepared)) return prepared;
        }
        return kind_ == FileOperationKind::Copy
            ? begin_item(item) : cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PostCopyItem(
        DWORD, IShellItem *item, IShellItem *, LPCWSTR,
        HRESULT result, IShellItem *created) override
    {
        if (kind_ == FileOperationKind::Copy) finish_history(item, created, result, false);
        return kind_ == FileOperationKind::Copy
            ? finish_item(item, result) : cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem *item) override
    {
        if (history_ && find_unfinished_requested(shell_item_path(item))) {
            try { history_->capture(shell_item_path(item)); }
            catch (const std::system_error &error) {
                report_.message = error.what();
                remember_failure(shell_item_path(item), {}, report_.message, HRESULT_FROM_WIN32(error.code().value()));
                return E_ABORT;
            } catch (const std::exception &error) { report_.message=error.what(); return E_ABORT; }
        }
        return kind_ == FileOperationKind::Delete
            ? begin_item(item) : cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PostDeleteItem(
        DWORD, IShellItem *item, HRESULT result, IShellItem *created) override
    {
        if (kind_ == FileOperationKind::Delete && SUCCEEDED(result)
            && result != COPYENGINE_S_USER_IGNORED) {
            try {
                const auto source=shell_item_path(item), target=shell_item_path(created);
                if (history_) history_->trashed(source,target);
                if (control_.trashed) control_.trashed(source,target);
            } catch (...) { }
        }
        return kind_ == FileOperationKind::Delete
            ? finish_item(item, result) : cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PreNewItem(
        DWORD, IShellItem *, LPCWSTR) override
    {
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PostNewItem(
        DWORD, IShellItem *, LPCWSTR, LPCWSTR, DWORD,
        HRESULT, IShellItem *) override
    {
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override
    {
        publish();
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE ResetTimer() override
    {
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE PauseTimer() override
    {
        return cancellation_status();
    }

    HRESULT STDMETHODCALLTYPE ResumeTimer() override
    {
        return cancellation_status();
    }

    void publish_initial() noexcept { publish(true); }

    void remember_failure(const std::filesystem::path &source, const std::filesystem::path &target,
                          const std::string &message, HRESULT hr)
    {
        if (kind_ == FileOperationKind::Copy || report_.first_failure || is_cancelled_hresult(hr)) return;
        report_.first_failure = FileFailure{kind_ == FileOperationKind::Delete ? "history.delete" : "history.move",
                                            source, target, message, shell_access_issue(hr)};
    }

    void record_failed(const std::filesystem::path &source,
                       std::string message, HRESULT hr = E_FAIL) noexcept
    {
        try {
            remember_failure(source, {}, message, hr);
            current_ = source;
            mark_requested_completed(source);
            if (report_.message.empty()) {
                report_.message = std::move(message);
            }
        } catch (...) {
        }
        ++report_.failed;
        publish();
    }

    void record_all_failed(std::string message) noexcept
    {
        const auto completed = report_.succeeded + report_.failed + report_.skipped;
        if (report_.total > completed) {
            report_.failed += report_.total - completed;
        }
        try {
            if (report_.message.empty()) {
                report_.message = std::move(message);
            }
        } catch (...) {
        }
        publish();
    }

    void record_skipped(const std::filesystem::path &source) noexcept
    {
        try {
            current_ = source;
            mark_requested_completed(source);
        } catch (...) {
            current_.clear();
        }
        ++report_.skipped;
        publish();
    }

    void mark_cancelled() noexcept
    {
        report_.cancelled = true;
        publish();
    }

    void note_operation_result(HRESULT perform_result, BOOL aborted,
                               HRESULT aborted_query_result) noexcept
    {
        if (aborted != FALSE || control_.stop.stop_requested()
            || is_cancelled_hresult(perform_result)) {
            report_.cancelled = true;
        }
        try {
            if (FAILED(perform_result) && !is_cancelled_hresult(perform_result)
                && report_.message.empty()) {
                report_.message = hresult_error(perform_result);
                const auto source = requested_.size() == 1 ? requested_.front()
                    : find_unfinished_requested(current_).has_value() ? current_ : std::filesystem::path{};
                remember_failure(source, {}, report_.message, perform_result);
            } else if (FAILED(aborted_query_result) && report_.message.empty()) {
                report_.message = hresult_error(aborted_query_result);
            }
        } catch (...) {
        }
    }

    void note_unadvise_result(HRESULT result) noexcept
    {
        if (FAILED(result)) {
            try {
                if (report_.message.empty()) {
                    report_.message = hresult_error(result);
                }
            } catch (...) {
            }
        }
    }

    OperationResult take_result() noexcept
    {
        publish(true);
        return std::move(report_);
    }

private:
    ~FileOperationProgressSink() = default;

    HRESULT prepare_history(IShellItem *item, IShellItem *destination, LPCWSTR name, bool moved) noexcept
    {
        if (!history_) return S_OK;
        try {
            const auto source=shell_item_path(item);
            if (!find_unfinished_requested(source)) return S_OK;
            const auto target=shell_item_path(destination)/(name&&*name?std::filesystem::path(name):source.filename());
            if (moved) history_->capture(source,std::filesystem::is_directory(source));
            history_->capture(target);
            return S_OK;
        } catch (const std::system_error &error) {
                report_.message = error.what();
                remember_failure(shell_item_path(item), {}, report_.message, HRESULT_FROM_WIN32(error.code().value()));
                return E_ABORT;
            } catch (const std::exception &error) { report_.message=error.what(); return E_ABORT; }
    }
    void finish_history(IShellItem *item, IShellItem *created, HRESULT result, bool moved) noexcept
    {
        if (!history_ || FAILED(result) || result==COPYENGINE_S_USER_IGNORED) return;
        try {
            const auto source=shell_item_path(item);
            if (find_unfinished_requested(source)) history_->output(source,shell_item_path(created),moved);
        } catch (const std::exception &error) { report_.message=error.what(); }
    }
    std::shared_ptr<FileHistory::Transaction> history_;

    HRESULT cancellation_status() noexcept
    {
        if (control_.stop.stop_requested()) {
            report_.cancelled = true;
            return cancelled_hresult();
        }
        return S_OK;
    }

    HRESULT begin_item(IShellItem *item) noexcept
    {
        if (control_.stop.stop_requested()) {
            report_.cancelled = true;
            return cancelled_hresult();
        }
        try {
            current_ = shell_item_path(item);
            current_bytes_.reset();
            if (find_unfinished_requested(current_).has_value()
                && report_.total_bytes && report_.completed_bytes
                && !current_.empty()) {
                std::error_code error;
                const auto bytes = std::filesystem::file_size(path::for_io(current_), error);
                if (error) {
                    report_.completed_bytes.reset();
                } else {
                    current_bytes_ = bytes;
                }
            }
        } catch (...) {
            current_.clear();
            current_bytes_.reset();
            report_.completed_bytes.reset();
        }
        publish();
        return cancellation_status();
    }

    HRESULT finish_item(IShellItem *item, HRESULT result) noexcept
    {
        try {
            const auto reported_path = shell_item_path(item);
            if (!reported_path.empty()) {
                current_ = reported_path;
            }
            if (FAILED(result)) remember_failure(current_, {}, hresult_error(result), result);
            const auto requested_index = find_unfinished_requested(current_);
            if (!requested_index) {
                current_bytes_.reset();
                publish();
                return cancellation_status();
            }
            requested_completed_[*requested_index] = true;
            if (result == COPYENGINE_S_USER_IGNORED) {
                ++report_.skipped;
            } else if (SUCCEEDED(result)) {
                ++report_.succeeded;
                if (report_.completed_bytes && current_bytes_) {
                    const auto maximum = std::numeric_limits<std::uintmax_t>::max();
                    if (*current_bytes_ > maximum - *report_.completed_bytes) {
                        report_.completed_bytes.reset();
                    } else {
                        *report_.completed_bytes += *current_bytes_;
                    }
                }
            } else {
                ++report_.failed;
                if (is_cancelled_hresult(result)) {
                    report_.cancelled = true;
                }
                try {
                    if (report_.message.empty()) {
                        report_.message = hresult_error(result);
                    }
                } catch (...) {
                }
            }
        } catch (...) {
            ++report_.failed;
        }
        current_bytes_.reset();
        publish();
        return cancellation_status();
    }

    void publish(bool force = false) noexcept
    {
        // Shell callbacks can arrive for every nested file. Bound UI work
        // without slowing cancellation checks or dropping final counters.
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - last_publish_ < std::chrono::milliseconds(50)) return;
        last_publish_ = now;
        notify_progress(control_, report_, current_);
    }

    std::chrono::steady_clock::time_point last_publish_{};

    std::optional<std::size_t> find_unfinished_requested(
        const std::filesystem::path &candidate) const noexcept
    {
        if (candidate.empty()) {
            return std::nullopt;
        }
        try {
            const auto found = requested_index_.find(operation_path_key(candidate));
            if (found == requested_index_.end()) return std::nullopt;
            for (const auto index : found->second) {
                if (!requested_completed_[index]) return index;
            }
        } catch (...) {
        }
        return std::nullopt;
    }

    void mark_requested_completed(const std::filesystem::path &candidate) noexcept
    {
        if (const auto index = find_unfinished_requested(candidate)) {
            requested_completed_[*index] = true;
        }
    }

    std::atomic<ULONG> references_{1};
    FileOperationKind kind_;
    OperationControl control_;
    OperationResult report_;
    std::filesystem::path current_;
    std::optional<std::uintmax_t> current_bytes_;
    std::vector<std::filesystem::path> requested_;
    std::vector<bool> requested_completed_;
    std::unordered_map<std::wstring, std::vector<std::size_t>> requested_index_;
};

class FileOperationAdvice {
public:
    HRESULT connect(IFileOperation *operation,
                    IFileOperationProgressSink *sink) noexcept
    {
        operation_ = operation;
        const auto result = operation_->Advise(sink, &cookie_);
        connected_ = SUCCEEDED(result);
        return result;
    }

    HRESULT disconnect() noexcept
    {
        if (!connected_ || !operation_) {
            return S_OK;
        }
        connected_ = false;
        return operation_->Unadvise(cookie_);
    }

    ~FileOperationAdvice()
    {
        if (connected_ && operation_) {
            operation_->Unadvise(cookie_);
        }
    }

private:
    IFileOperation *operation_ = nullptr;
    DWORD cookie_ = 0;
    bool connected_ = false;
};

bool unsafe_destination(const std::filesystem::path &source,
                        const std::filesystem::path &destination,
                        ClipboardAction action) noexcept
{
    try {
        if (action == ClipboardAction::Move
            && path::equivalent_lexical(source.parent_path(), destination)) {
            return true;
        }
        std::error_code error;
        return std::filesystem::is_directory(path::for_io(source), error) && !error
            && path::is_same_or_descendant(destination, source);
    } catch (...) {
        return true;
    }
}

bool skip_existing_destination(const std::filesystem::path &source,
                               const std::filesystem::path &destination,
                               std::error_code &error) noexcept
{
    try {
        return std::filesystem::exists(
            path::for_io(path::normalize(destination) / source.filename()), error);
    } catch (const std::filesystem::filesystem_error &exception) {
        error = exception.code();
        return false;
    } catch (...) {
        error = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
}

OperationResult perform_file_operation(const std::vector<std::filesystem::path> &sources,
                                       const std::filesystem::path *destination,
                                       ClipboardAction action,
                                       CollisionPolicy collisions,
                                       bool deleting,
                                       const OperationControl &control)
{
    std::shared_ptr<FileHistory::Transaction> history;
    if (control.history) history=control.history->begin(deleting?"history.delete":
        action==ClipboardAction::Move?"history.move":"history.copy");
    const auto total_bytes = estimate_total_bytes(sources, control.stop);
    const auto kind = deleting ? FileOperationKind::Delete
        : action == ClipboardAction::Move
            ? FileOperationKind::Move : FileOperationKind::Copy;
    auto *progress = new (std::nothrow) FileOperationProgressSink(
        sources, total_bytes, kind, control, history);
    if (!progress) {
        OperationResult failed;
        failed.failed = sources.size();
        failed.total = sources.size();
        failed.total_bytes = total_bytes;
        if (total_bytes) {
            failed.completed_bytes = 0;
        }
        failed.cancelled = control.stop.stop_requested();
        failed.message = "file.operation_setup_failed";
        notify_progress(control, failed, {});
        return failed;
    }
    ComPtr<IFileOperationProgressSink> progress_owner;
    *progress_owner.put() = progress;
    progress->publish_initial();
    if (control.stop.stop_requested()) {
        progress->mark_cancelled();
        return progress->take_result();
    }

    ComApartment apartment;
    ComPtr<IFileOperation> operation;
    HRESULT result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                      IID_PPV_ARGS(operation.put()));
    if (FAILED(result)) {
        progress->record_all_failed(hresult_error(result));
        return progress->take_result();
    }
    DWORD flags = flags_for(collisions);
    if (deleting || action == ClipboardAction::Move) flags |= FOF_NOERRORUI;
    if (!control.native_progress && collisions != CollisionPolicy::Ask) flags |= FOF_SILENT | FOF_NOERRORUI;
    else if (!control.native_progress) flags |= FOF_SILENT;
    if (deleting) {
        flags |= FOF_ALLOWUNDO | FOF_WANTNUKEWARNING | FOFX_RECYCLEONDELETE;
    }
    result = operation->SetOperationFlags(flags);
    if (FAILED(result)) {
        progress->record_all_failed(hresult_error(result));
        return progress->take_result();
    }
    if (const auto owner = GetForegroundWindow()) {
        operation->SetOwnerWindow(owner);
    }

    FileOperationAdvice advice;
    result = advice.connect(operation.get(), progress_owner.get());
    if (FAILED(result)) {
        progress->record_all_failed(hresult_error(result));
        return progress->take_result();
    }

    ComPtr<IShellItem> destination_item;
    std::string error;
    if (destination && !shell_item(*destination, destination_item, error, &result)) {
        progress->remember_failure({}, *destination, error, result);
        progress->record_all_failed(error);
        const auto unadvise_result = advice.disconnect();
        progress->note_unadvise_result(unadvise_result);
        return progress->take_result();
    }
    std::size_t queued = 0;
    for (const auto &source : sources) {
        if (control.stop.stop_requested()) {
            progress->mark_cancelled();
            break;
        }
        if (destination && unsafe_destination(source, *destination, action)) {
            progress->record_failed(source,
                action == ClipboardAction::Move
                    && path::equivalent_lexical(source.parent_path(), *destination)
                    ? "file.same_destination" : "file.destination_inside_source");
            continue;
        }
        if (destination && collisions == CollisionPolicy::Skip) {
            std::error_code collision_error;
            if (skip_existing_destination(source, *destination, collision_error)) {
                progress->record_skipped(source);
                continue;
            }
            if (collision_error) {
                progress->record_failed(source, collision_error.message(), HRESULT_FROM_WIN32(collision_error.value()));
                continue;
            }
        }
        ComPtr<IShellItem> item;
        if (!shell_item(source, item, error, &result)) {
            progress->record_failed(source, error, result);
            continue;
        }
        if (deleting) {
            result = operation->DeleteItem(item.get(), nullptr);
        } else if (action == ClipboardAction::Move) {
            result = operation->MoveItem(item.get(), destination_item.get(), nullptr, nullptr);
        } else {
            result = operation->CopyItem(item.get(), destination_item.get(), nullptr, nullptr);
        }
        if (FAILED(result)) {
            progress->record_failed(source, hresult_error(result), result);
        } else {
            ++queued;
        }
    }
    bool performed = false;
    if (control.stop.stop_requested()) {
        progress->mark_cancelled();
    } else if (queued != 0) {
        performed = true;
        result = operation->PerformOperations();
    } else {
        result = S_OK;
    }
    BOOL aborted = FALSE;
    const auto aborted_result = performed
        ? operation->GetAnyOperationsAborted(&aborted) : S_OK;
    progress->note_operation_result(result, aborted, aborted_result);
    const auto unadvise_result = advice.disconnect();
    progress->note_unadvise_result(unadvise_result);
    return progress->take_result();
}

struct ShellSelection {
    ComPtr<IShellFolder> parent;
    std::vector<PIDLIST_ABSOLUTE> absolute;
    std::vector<PCUITEMID_CHILD> children;

    ~ShellSelection()
    {
        for (auto item : absolute) {
            CoTaskMemFree(item);
        }
    }
};

bool make_shell_selection(const std::vector<std::filesystem::path> &targets,
                          ShellSelection &selection, std::string &error)
{
    if (targets.empty()) {
        error = "No shell items were selected";
        return false;
    }
    const auto parent = path::normalize(targets.front().parent_path());
    for (const auto &target : targets) {
        if (!path::equivalent_lexical(parent, target.parent_path())) {
            error = "Shell items must have the same parent folder";
            return false;
        }
        PIDLIST_ABSOLUTE item = nullptr;
        const HRESULT parsed = SHParseDisplayName(target.c_str(), nullptr, &item, 0, nullptr);
        if (FAILED(parsed) || !item) {
            error = hresult_error(parsed);
            return false;
        }
        selection.absolute.push_back(item);
    }
    PCUITEMID_CHILD first_child = nullptr;
    const HRESULT bound = SHBindToParent(selection.absolute.front(),
        IID_PPV_ARGS(selection.parent.put()), &first_child);
    if (FAILED(bound) || !first_child) {
        error = hresult_error(bound);
        return false;
    }
    selection.children.reserve(selection.absolute.size());
    selection.children.push_back(first_child);
    for (std::size_t index = 1; index < selection.absolute.size(); ++index) {
        selection.children.push_back(ILFindLastID(selection.absolute[index]));
    }
    return true;
}

thread_local IContextMenu2 *active_context_menu2 = nullptr;
thread_local IContextMenu3 *active_context_menu3 = nullptr;
constexpr wchar_t shell_menu_window_class[] = L"pbFilerShellMenuWindow";

LRESULT CALLBACK shell_menu_window_proc(HWND window, UINT message,
                                        WPARAM wparam, LPARAM lparam)
{
    if (active_context_menu3) {
        LRESULT result = 0;
        if (SUCCEEDED(active_context_menu3->HandleMenuMsg2(
                message, wparam, lparam, &result))) {
            return result;
        }
    } else if (active_context_menu2
               && (message == WM_INITMENUPOPUP || message == WM_DRAWITEM
                   || message == WM_MEASUREITEM)) {
        if (SUCCEEDED(active_context_menu2->HandleMenuMsg(message, wparam, lparam))) {
            return 0;
        }
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

HWND create_shell_menu_window(HWND owner)
{
    static std::once_flag once;
    static bool registered = false;
    std::call_once(once, [] {
        WNDCLASSW window_class{};
        window_class.lpfnWndProc = shell_menu_window_proc;
        window_class.hInstance = GetModuleHandleW(nullptr);
        window_class.lpszClassName = shell_menu_window_class;
        registered = RegisterClassW(&window_class) != 0
            || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    });
    if (!registered) {
        return nullptr;
    }
    return CreateWindowExW(WS_EX_TOOLWINDOW, shell_menu_window_class, L"",
        WS_POPUP, 0, 0, 0, 0, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
}

bool track_shell_menu(IContextMenu *context_menu, bool extended, std::string &error,
                      FolderBackgroundAction *background_action = nullptr,
                      bool filesystem_background = false,
                      FileContextAction *item_action = nullptr, FileHistory *history = nullptr,
                      FileContextCommands *commands = nullptr)
{
    constexpr UINT menu_view_details = 0x8001;
    constexpr UINT menu_sort_name = 0x8011;
    constexpr UINT menu_sort_type = 0x8012;
    constexpr UINT menu_sort_size = 0x8013;
    constexpr UINT menu_sort_modified = 0x8014;
    constexpr UINT menu_refresh = 0x8020;
    if (background_action) *background_action = FolderBackgroundAction::None;
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        error = win_error(GetLastError());
        return false;
    }
    // Explorer adds view/sort/refresh itself; those commands are not supplied
    // by the folder's IContextMenu. Add the same host-level section before
    // appending registered Directory\Background shell extensions.
    if (background_action) {
        const bool japanese = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_JAPANESE;
        HMENU view = CreatePopupMenu();
        HMENU sort = CreatePopupMenu();
        if (!view || !sort) {
            if (view) DestroyMenu(view);
            if (sort) DestroyMenu(sort);
            DestroyMenu(menu);
            error = "Could not create the folder background menu";
            return false;
        }
        AppendMenuW(view, MF_STRING | MF_CHECKED, menu_view_details,
                    japanese ? L"詳細(&D)" : L"Details (&D)");
        AppendMenuW(sort, MF_STRING, menu_sort_name,
                    japanese ? L"名前(&N)" : L"Name (&N)");
        AppendMenuW(sort, MF_STRING, menu_sort_type,
                    japanese ? L"種類(&T)" : L"Type (&T)");
        AppendMenuW(sort, MF_STRING, menu_sort_size,
                    japanese ? L"サイズ(&S)" : L"Size (&S)");
        AppendMenuW(sort, MF_STRING, menu_sort_modified,
                    japanese ? L"更新日時(&M)" : L"Date modified (&M)");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(view),
                    japanese ? L"表示(&V)" : L"View (&V)");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sort),
                    japanese ? L"並べ替え(&O)" : L"Sort by (&O)");
        AppendMenuW(menu, MF_STRING, menu_refresh,
                    japanese ? L"最新の情報に更新(&E)" : L"Refresh (&E)");
        if (!append_background_paste_command(menu,
                filesystem_background && IsClipboardFormatAvailable(CF_HDROP), japanese)) {
            DestroyMenu(menu);
            error = "Could not create the folder paste command";
            return false;
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if(history){
            const auto state=history->state();
            AppendMenuW(menu,MF_STRING|(state.can_undo?MF_ENABLED:MF_GRAYED),background_undo_command,
                japanese?L"元に戻す(&U)\tCtrl+Z":L"Undo (&U)\tCtrl+Z");
            AppendMenuW(menu,MF_STRING|(state.can_redo?MF_ENABLED:MF_GRAYED),background_redo_command,
                japanese?L"やり直し(&R)\tCtrl+Y":L"Redo (&R)\tCtrl+Y");
            AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
        }
    }
    constexpr UINT first_macro_command = 0x9000;
    if (commands) {
        commands->selected.reset();
        const auto count = std::min<std::size_t>(commands->labels.size(), 0x10000 - first_macro_command);
        for (std::size_t i = 0; i < count; ++i) {
            auto label = path::from_utf8(commands->labels[i]).wstring();
            for (auto pos = label.find(L'&'); pos != std::wstring::npos; pos = label.find(L'&', pos + 2))
                label.insert(pos, 1, L'&');
            AppendMenuW(menu, MF_STRING, first_macro_command + i, label.c_str());
        }
        if (count) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    UINT flags = CMF_NORMAL | CMF_EXPLORE | CMF_CANRENAME;
    if (extended) {
        flags |= CMF_EXTENDEDVERBS;
    }
    HRESULT result = context_menu->QueryContextMenu(
        menu, static_cast<UINT>(GetMenuItemCount(menu)), 1, 0x7fff, flags);
    if (FAILED(result)) {
        error = hresult_error(result);
        DestroyMenu(menu);
        return false;
    }
    ComPtr<IContextMenu2> menu2;
    ComPtr<IContextMenu3> menu3;
    context_menu->QueryInterface(IID_PPV_ARGS(menu3.put()));
    if (!menu3) {
        context_menu->QueryInterface(IID_PPV_ARGS(menu2.put()));
    }
    active_context_menu2 = menu2.get();
    active_context_menu3 = menu3.get();
    HWND owner = GetForegroundWindow();
    HWND helper = create_shell_menu_window(owner);
    if (!helper) {
        active_context_menu2 = nullptr;
        active_context_menu3 = nullptr;
        DestroyMenu(menu);
        error = "Could not create the shell menu host window";
        return false;
    }
    POINT point{};
    GetCursorPos(&point);
    if (owner) {
        SetForegroundWindow(owner);
    }
    const UINT command = TrackPopupMenuEx(menu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN,
        point.x, point.y, helper, nullptr);
    active_context_menu2 = nullptr;
    active_context_menu3 = nullptr;
    bool invoked = true;
    if (commands && command >= first_macro_command
        && command - first_macro_command < commands->labels.size()) {
        commands->selected = command - first_macro_command;
    } else if (command >= 0x8000 && background_action) {
        switch (command) {
        case menu_sort_name: *background_action = FolderBackgroundAction::SortName; break;
        case menu_sort_type: *background_action = FolderBackgroundAction::SortType; break;
        case menu_sort_size: *background_action = FolderBackgroundAction::SortSize; break;
        case menu_sort_modified: *background_action = FolderBackgroundAction::SortModified; break;
        case menu_refresh: *background_action = FolderBackgroundAction::Refresh; break;
        case background_paste_command: *background_action = FolderBackgroundAction::Paste; break;
        case background_undo_command: *background_action = FolderBackgroundAction::Undo; break;
        case background_redo_command: *background_action = FolderBackgroundAction::Redo; break;
        default: *background_action = FolderBackgroundAction::None; break;
        }
    } else if (command && background_action
               && background_creation_action(context_menu, command - 1) != FolderBackgroundAction::None) {
        // Explorer's New handler expects an Explorer view to select and edit
        // its result. Let our host create and reveal these items itself.
        *background_action = background_creation_action(context_menu, command - 1);
    } else if(command && item_action && context_file_action(context_menu,command-1)!=FileContextAction::None){
        *item_action=context_file_action(context_menu,command-1);
    } else if (command) {
        CMINVOKECOMMANDINFOEX invoke{};
        invoke.cbSize = sizeof(invoke);
        invoke.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
        invoke.hwnd = owner;
        invoke.lpVerb = MAKEINTRESOURCEA(command - 1);
        invoke.lpVerbW = MAKEINTRESOURCEW(command - 1);
        invoke.nShow = SW_SHOWNORMAL;
        invoke.ptInvoke = point;
        result = context_menu->InvokeCommand(
            reinterpret_cast<LPCMINVOKECOMMANDINFO>(&invoke));
        if (FAILED(result)) {
            error = hresult_error(result);
            invoked = false;
        }
    }
    DestroyMenu(menu);
    DestroyWindow(helper);
    if (owner) {
        PostMessageW(owner, WM_NULL, 0, 0);
    }
    return invoked;
}

} // namespace

std::optional<std::filesystem::path> pick_file(FilePickerKind kind,
    void *owner, std::string_view title, const std::filesystem::path &initial,
    std::string &error)
{
    error.clear();
    ComApartment apartment;
    ComPtr<IFileDialog> dialog;
    const bool save = kind == FilePickerKind::BookmarkExport;
    HRESULT hr = CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog,
        nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()));
    if (FAILED(hr)) { error = "bookmark.file_dialog_failed"; return std::nullopt; }
    const auto caption = path::from_utf8(title).native();
    dialog->SetTitle(caption.c_str());
    FILEOPENDIALOGOPTIONS options = 0;
    dialog->GetOptions(&options);
    options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
    options |= save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST;
    dialog->SetOptions(options);
    const COMDLG_FILTERSPEC imports[] = {
        {L"pbFiler / Hidemaru Filer (*.json; *.hfcbook)", L"*.json;*.hfcbook"},
        {L"pbFiler (*.json)", L"*.json"}, {L"Hidemaru Filer (*.hfcbook)", L"*.hfcbook"}};
    const COMDLG_FILTERSPEC exports[] = {{L"pbFiler (*.json)", L"*.json"}};
    const COMDLG_FILTERSPEC icons[] = {
        {L"Images / Icons", L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff"},
        {L"PNG (*.png)", L"*.png"}, {L"Icons (*.ico)", L"*.ico"},
        {L"All files (*.*)", L"*.*"}};
    if (kind == FilePickerKind::BookmarkIcon) dialog->SetFileTypes(std::size(icons), icons);
    else if (save) dialog->SetFileTypes(std::size(exports), exports);
    else dialog->SetFileTypes(std::size(imports), imports);
    if (save) { dialog->SetDefaultExtension(L"json"); dialog->SetFileName(L"bookmarks.json"); }
    if (!initial.empty()) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.parent_path().c_str(), nullptr,
                IID_PPV_ARGS(folder.put())))) dialog->SetFolder(folder.get());
        if (save || kind == FilePickerKind::BookmarkIcon) dialog->SetFileName(initial.filename().c_str());
    }
    hr = dialog->Show(static_cast<HWND>(owner));
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;
    ComPtr<IShellItem> selected;
    PWSTR name = nullptr;
    if (FAILED(hr) || FAILED(dialog->GetResult(selected.put()))
        || FAILED(selected->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
        error = "bookmark.file_dialog_failed"; return std::nullopt;
    }
    std::filesystem::path result(name);
    CoTaskMemFree(name);
    return result;
}

std::filesystem::path executable_path()
{
    std::wstring buffer(512, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                                static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return {};
        }
        if (length < buffer.size() - 1) {
            buffer.resize(length);
            return buffer;
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::filesystem::path user_data_directory()
{
    if (const char *directory = std::getenv("PBFILER_DATA_DIR");
        directory && *directory) {
        return path::normalize(path::from_utf8(directory));
    }
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData,
                                       KF_FLAG_CREATE, nullptr, &raw))) {
        std::filesystem::path result(raw);
        CoTaskMemFree(raw);
        return result / "pbFiler";
    }
    return std::filesystem::temp_directory_path() / "pbFiler";
}

std::vector<KnownLocation> known_locations()
{
    struct Definition {
        const char *id;
        const char *label_key;
        const char *kind;
        const KNOWNFOLDERID *folder;
    };
    static const Definition definitions[] = {
        {"home", "sidebar.home", "home", &FOLDERID_Profile},
        {"desktop", "sidebar.desktop", "desktop", &FOLDERID_Desktop},
        {"documents", "sidebar.documents", "document", &FOLDERID_Documents},
        {"downloads", "sidebar.downloads", "download", &FOLDERID_Downloads},
    };
    std::vector<KnownLocation> result;
    result.push_back({"this-pc", "sidebar.this_pc", "desktop",
        path::normalize(L"shell:MyComputerFolder")});
    result.push_back({"control-panel", "sidebar.control_panel", "desktop",
        path::normalize(L"shell:ControlPanelFolder")});
    for (const auto &definition : definitions) {
        PWSTR raw = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(*definition.folder, KF_FLAG_DEFAULT,
                                           nullptr, &raw)) && raw) {
            result.push_back({definition.id, definition.label_key,
                              definition.kind, std::filesystem::path(raw)});
        }
        CoTaskMemFree(raw);
    }
    return result;
}

std::vector<std::filesystem::path> filesystem_roots()
{
    const DWORD required = GetLogicalDriveStringsW(0, nullptr);
    if (!required) {
        return {};
    }
    std::vector<wchar_t> buffer(static_cast<std::size_t>(required) + 1, L'\0');
    if (!GetLogicalDriveStringsW(required, buffer.data())) {
        return {};
    }
    std::vector<std::filesystem::path> result;
    for (const wchar_t *cursor = buffer.data(); *cursor;
         cursor += std::wcslen(cursor) + 1) {
        result.emplace_back(cursor);
    }
    return result;
}

std::vector<StorageVolume> storage_volumes()
{
    std::vector<StorageVolume> result;
    for (const auto &root : filesystem_roots()) {
        StorageVolume volume;
        volume.path = root;
        const auto native = root.native();
        std::array<wchar_t, MAX_PATH + 1> volume_name{};
        GetVolumeInformationW(native.c_str(), volume_name.data(),
            static_cast<DWORD>(volume_name.size()), nullptr, nullptr, nullptr,
            nullptr, 0);
        auto drive = native;
        while (!drive.empty() && (drive.back() == L'\\' || drive.back() == L'/'))
            drive.pop_back();
        std::wstring label = volume_name.front() ? volume_name.data() : L"Local Disk";
        if (!drive.empty()) label += L" (" + drive + L")";
        volume.label = path::to_utf8(std::filesystem::path(label));

        ULARGE_INTEGER available{}, capacity{}, free{};
        if (GetDiskFreeSpaceExW(native.c_str(), &available, &capacity, &free)) {
            volume.capacity = capacity.QuadPart;
            volume.available = available.QuadPart;
        }
        result.push_back(std::move(volume));
    }
    return result;
}

std::vector<RemovableDrive> removable_drives()
{
    std::vector<RemovableDrive> result;
    for (const auto &root : filesystem_roots()) {
        const auto native = root.native();
        if (!supports_safe_removal(root)) continue;
        std::array<wchar_t, MAX_PATH + 1> volume_name{};
        GetVolumeInformationW(native.c_str(), volume_name.data(),
            static_cast<DWORD>(volume_name.size()), nullptr, nullptr, nullptr,
            nullptr, 0);
        auto drive = native;
        while (!drive.empty() && (drive.back() == L'\\' || drive.back() == L'/'))
            drive.pop_back();
        std::wstring label = volume_name.front() ? volume_name.data() : L"Removable Disk";
        if (!drive.empty()) label += L" (" + drive + L")";
        result.push_back({path::to_utf8(std::filesystem::path(label)), root});
    }
    return result;
}

bool show_system_folder_options(void *owner, std::string &error)
{
    const auto result = reinterpret_cast<std::intptr_t>(ShellExecuteW(
        static_cast<HWND>(owner), L"open", L"control.exe", L"folders",
        nullptr, SW_SHOWNORMAL));
    if (result > 32) {
        error.clear();
        return true;
    }
    error = win_error(static_cast<DWORD>(result));
    return false;
}

bool read_system_folder_view_options(bool &show_hidden_files,
                                     bool &show_file_extensions,
                                     std::string &error)
{
    SHELLFLAGSTATE state{};
    SHGetSettings(&state, SSF_SHOWALLOBJECTS | SSF_SHOWEXTENSIONS);
    show_hidden_files = state.fShowAllObjects != 0;
    show_file_extensions = state.fShowExtensions != 0;
    error.clear();
    return true;
}

bool show_network_drive_dialog(void *owner, bool connect, std::string &error)
{
    const auto status = connect
        ? WNetConnectionDialog(static_cast<HWND>(owner), RESOURCETYPE_DISK)
        : WNetDisconnectDialog(static_cast<HWND>(owner), RESOURCETYPE_DISK);
    if (status == NO_ERROR || status == ERROR_CANCELLED) {
        error.clear();
        return true;
    }
    error = win_error(status);
    return false;
}

bool safely_remove_drive(const std::filesystem::path &requested, void *owner,
                         std::string &error)
{
    const auto root = path::normalize(requested).root_path();
    const auto native = root.native();
    if (native.empty() || !supports_safe_removal(root)) {
        error = "The selected drive is not removable.";
        return false;
    }
    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_INVOKEIDLIST;
    execute.hwnd = static_cast<HWND>(owner);
    execute.lpVerb = L"eject";
    execute.lpFile = native.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&execute)) {
        error.clear();
        return true;
    }
    error = win_error(GetLastError());
    return false;
}

std::vector<NetworkShare> network_shares(
    const std::filesystem::path &server_root, std::error_code &error)
{
    error.clear();
    if (!path::is_unc_server_root(server_root)) {
        error = std::make_error_code(std::errc::invalid_argument);
        return {};
    }

    auto server = server_root.native();
    std::replace(server.begin(), server.end(), L'/', L'\\');
    while (server.size() > 2 && server.back() == L'\\') {
        server.pop_back();
    }

    std::vector<NetworkShare> result;
    DWORD resume = 0;
    NET_API_STATUS status = NERR_Success;
    do {
        LPBYTE raw = nullptr;
        DWORD read = 0;
        DWORD total = 0;
        status = NetShareEnum(server.data(), 1, &raw, MAX_PREFERRED_LENGTH,
                              &read, &total, &resume);
        if (status != NERR_Success && status != ERROR_MORE_DATA) {
            if (raw) NetApiBufferFree(raw);
            error = {static_cast<int>(status), std::system_category()};
            return {};
        }

        const auto *shares = reinterpret_cast<const SHARE_INFO_1 *>(raw);
        for (DWORD index = 0; index < read; ++index) {
            const auto &share = shares[index];
            if (!share.shi1_netname
                || (share.shi1_type & STYPE_MASK) != STYPE_DISKTREE) {
                continue;
            }
            std::filesystem::path share_path = server_root;
            share_path /= share.shi1_netname;
            result.push_back({
                path::to_utf8(std::filesystem::path(share.shi1_netname)),
                std::move(share_path)});
        }
        if (raw) NetApiBufferFree(raw);
    } while (status == ERROR_MORE_DATA);

    std::sort(result.begin(), result.end(),
              [](const NetworkShare &left, const NetworkShare &right) {
                  return _wcsicmp(left.path.filename().c_str(),
                                  right.path.filename().c_str()) < 0;
              });
    return result;
}

namespace {

bool ascii_starts_with_case_insensitive(std::string_view value,
                                        std::string_view prefix)
{
    if (value.size() < prefix.size()) return false;
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(value[index]))
            != std::tolower(static_cast<unsigned char>(prefix[index]))) {
            return false;
        }
    }
    return true;
}

std::optional<std::filesystem::path> smb_url_to_unc(std::string_view address)
{
    if (!ascii_starts_with_case_insensitive(address, "smb://")) {
        return std::nullopt;
    }
    std::string tail(address.substr(6));
    const auto authority_end = tail.find('/');
    const auto user_info = tail.find('@');
    if (user_info != std::string::npos
        && (authority_end == std::string::npos || user_info < authority_end)) {
        return std::nullopt;
    }
    if (const auto suffix = tail.find_first_of("?#"); suffix != std::string::npos) {
        tail.resize(suffix);
    }
    while (!tail.empty() && tail.front() == '/') tail.erase(tail.begin());
    if (tail.empty()) return std::nullopt;
    std::replace(tail.begin(), tail.end(), '/', '\\');
    return path::normalize(path::from_utf8("\\\\" + tail));
}

std::optional<std::wstring> unc_connection_target(
    const std::filesystem::path &network_path)
{
    auto value = network_path.native();
    std::replace(value.begin(), value.end(), L'/', L'\\');
    while (value.size() > 2 && value.back() == L'\\') value.pop_back();
    if (value.size() < 3 || value[0] != L'\\' || value[1] != L'\\'
        || value[2] == L'?' || value[2] == L'.') {
        return std::nullopt;
    }
    const auto server_end = value.find(L'\\', 2);
    if (server_end == std::wstring::npos) {
        return value + L"\\IPC$";
    }
    const auto share_begin = server_end + 1;
    if (share_begin >= value.size()) return value.substr(0, server_end) + L"\\IPC$";
    const auto share_end = value.find(L'\\', share_begin);
    return value.substr(0, share_end);
}

std::string network_error(DWORD status)
{
    if (status == ERROR_EXTENDED_ERROR) {
        DWORD extended = NO_ERROR;
        std::array<wchar_t, 1024> description{};
        std::array<wchar_t, 256> provider{};
        if (WNetGetLastErrorW(&extended, description.data(),
                static_cast<DWORD>(description.size()), provider.data(),
                static_cast<DWORD>(provider.size())) == NO_ERROR
            && description.front()) {
            return path::to_utf8(std::filesystem::path(description.data()));
        }
    }
    return win_error(status);
}

void show_network_error(void *owner, const std::filesystem::path &target,
                        const std::string &error)
{
    auto message = target.native();
    if (!message.empty()) message += L"\n\n";
    message += path::from_utf8(error).native();
    MessageBoxW(static_cast<HWND>(owner), message.c_str(), L"pbFiler",
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

} // namespace

bool is_network_mount_address(std::string_view address)
{
    return ascii_starts_with_case_insensitive(address, "smb://");
}

bool can_authenticate_network_path(const std::filesystem::path &network_path)
{
    return unc_connection_target(network_path).has_value();
}

bool is_network_authentication_error(const std::error_code &error)
{
    if (error == std::errc::permission_denied) return true;
    if (error.category() != std::system_category()) return false;
    switch (error.value()) {
    case ERROR_INVALID_PASSWORD:
    case ERROR_LOGON_FAILURE:
    case ERROR_NOT_AUTHENTICATED:
    case ERROR_INVALID_ACCOUNT_NAME:
    case ERROR_BAD_USERNAME:
    case ERROR_LOGON_TYPE_NOT_GRANTED:
        return true;
    default:
        return false;
    }
}

NetworkConnectionResult authenticate_network_path(
    const std::filesystem::path &network_path, void *owner)
{
    NetworkConnectionResult result;
    const auto remote = unc_connection_target(network_path);
    if (!remote) {
        result.error = "The location is not a UNC network path.";
        return result;
    }

    NETRESOURCEW resource{};
    resource.dwType = RESOURCETYPE_DISK;
    resource.lpRemoteName = const_cast<wchar_t *>(remote->c_str());
    DWORD connection_result = 0;
    const DWORD status = WNetUseConnectionW(static_cast<HWND>(owner), &resource,
        nullptr, nullptr, CONNECT_INTERACTIVE | CONNECT_TEMPORARY,
        nullptr, nullptr, &connection_result);
    if (status == NO_ERROR || status == ERROR_ALREADY_ASSIGNED
        || status == ERROR_DEVICE_ALREADY_REMEMBERED) {
        result.state = NetworkConnectionState::Connected;
        result.locations.push_back(path::normalize(network_path));
        return result;
    }
    if (status == ERROR_CANCELLED) {
        result.state = NetworkConnectionState::Cancelled;
        return result;
    }
    result.error = network_error(status);
    show_network_error(owner, network_path, result.error);
    return result;
}

NetworkConnectionResult mount_network_address(std::string_view address,
                                               void *owner)
{
    const auto target = smb_url_to_unc(address);
    if (!target) {
        NetworkConnectionResult result;
        result.error = "The SMB address is invalid.";
        show_network_error(owner, {}, result.error);
        return result;
    }
    const auto attributes = GetFileAttributesW(target->c_str());
    const auto status = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    if (attributes != INVALID_FILE_ATTRIBUTES
        && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        NetworkConnectionResult result;
        result.state = NetworkConnectionState::Connected;
        result.locations.push_back(*target);
        return result;
    }
    // A bare share may reject GetFileAttributes even when it can be mounted.
    // For a child, a missing path or a regular file cannot be fixed by login.
    const auto share = unc_connection_target(*target);
    if (!path::is_unc_server_root(*target) && share
        && !path::equivalent_lexical(*target, *share)
        && !is_network_authentication_error({static_cast<int>(status), std::system_category()})) {
        NetworkConnectionResult result;
        result.error = network_error(status == ERROR_SUCCESS ? ERROR_DIRECTORY : status);
        show_network_error(owner, *target, result.error);
        return result;
    }
    return authenticate_network_path(*target, owner);
}

std::chrono::milliseconds double_click_interval()
{
    return std::chrono::milliseconds(GetDoubleClickTime());
}

bool shift_key_pressed()
{
    return (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
}

std::filesystem::path home_directory()
{
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &raw))) {
        std::filesystem::path result(raw);
        CoTaskMemFree(raw);
        return result;
    }
    return executable_path().parent_path();
}

bool atomic_replace(const std::filesystem::path &temporary,
                    const std::filesystem::path &target,
                    std::string &error)
{
    if (MoveFileExW(temporary.c_str(), target.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    error = win_error(GetLastError());
    return false;
}

bool open_item(const std::filesystem::path &target, std::string &error)
{
    const auto result = reinterpret_cast<std::intptr_t>(ShellExecuteW(
        nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (result > 32) {
        return true;
    }
    error = win_error(static_cast<DWORD>(result));
    return false;
}

bool open_new_window(const std::filesystem::path &directory, std::string &error)
{
    const auto executable = executable_path();
    // A trailing separator immediately before a quote escapes that quote in
    // the Windows argument parser. Appending a dot keeps drive/UNC roots safe.
    auto target = directory.native();
    if (!target.empty() && (target.back() == L'\\' || target.back() == L'/')) target += L'.';
    std::wstring command = L"\"" + executable.native() + L"\" --new-window \"" + target + L"\"";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            0, nullptr, executable.parent_path().c_str(), &startup, &process)) {
        error = win_error(GetLastError()); return false;
    }
    // A worker's first input-idle can precede the main window. Confirm the
    // child's visible, responsive window before removing the source tab.
    struct WindowProbe { DWORD process_id; HWND window = nullptr; } probe{process.dwProcessId};
    const auto find_window = [](HWND window, LPARAM context) -> BOOL {
        auto &probe = *reinterpret_cast<WindowProbe *>(context);
        DWORD process_id = 0;
        GetWindowThreadProcessId(window, &process_id);
        if (process_id == probe.process_id && IsWindowVisible(window)
            && !GetWindow(window, GW_OWNER)) {
            wchar_t title[64]{};
            GetWindowTextW(window, title, 64);
            if (std::wstring_view(title).starts_with(L"pbFiler")) {
                probe.window = window;
                return FALSE;
            }
        }
        return TRUE;
    };
    bool started = false;
    const auto deadline = GetTickCount64() + 10000;
    while (GetTickCount64() < deadline) {
        if (WaitForSingleObject(process.hProcess, 0) != WAIT_TIMEOUT) break;
        EnumWindows(find_window, reinterpret_cast<LPARAM>(&probe));
        if (probe.window) {
            DWORD_PTR reply = 0;
            if (SendMessageTimeoutW(probe.window, WM_NULL, 0, 0,
                    SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &reply)) {
                started = true;
                break;
            }
        }
        if (WaitForSingleObject(process.hProcess, 25) != WAIT_TIMEOUT) break;
    }
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
    if (!started) {
        error = "New window did not become ready";
        return false;
    }
    error.clear(); return true;
}

bool open_in_browser(const std::filesystem::path &document, std::string &error)
{
    ComApartment apartment;
    wchar_t browser_class[256]{};
    DWORD count = static_cast<DWORD>(std::size(browser_class));
    const auto hr = AssocQueryStringW(ASSOCF_IS_PROTOCOL, ASSOCSTR_PROGID, L"https",
                                      nullptr, browser_class, &count);
    if (hr != S_OK) {
        error = "Cannot determine the default web browser";
        return false;
    }
    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_CLASSNAME | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    execute.lpClass = browser_class;
    execute.lpVerb = L"open";
    execute.lpFile = document.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&execute)) return true;
    error = win_error(GetLastError());
    return false;
}

bool launch_item(const std::filesystem::path &target, std::string_view arguments,
                 bool run_as_administrator, std::string &error)
{
    ComApartment apartment;
    const auto parameters = path::from_utf8(std::string(arguments)).wstring();
    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    execute.lpVerb = run_as_administrator ? L"runas" : L"open";
    execute.lpFile = target.c_str();
    execute.lpParameters = parameters.empty() ? nullptr : parameters.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&execute)) return true;
    error = win_error(GetLastError());
    return false;
}

bool open_in_editor(const std::filesystem::path &target,
                    std::uint64_t line, std::uint64_t column,
                    std::string_view command_template, std::string &error)
{
    if (command_template.empty()) {
        return open_item(target, error);
    }
    const auto quote_argument = [](std::string_view value) {
        std::string quoted = "\"";
        std::size_t backslashes = 0;
        for (const char character : value) {
            if (character == '\\') {
                ++backslashes;
            } else if (character == '"') {
                quoted.append(backslashes * 2 + 1, '\\');
                quoted.push_back('"');
                backslashes = 0;
            } else {
                quoted.append(backslashes, '\\');
                backslashes = 0;
                quoted.push_back(character);
            }
        }
        quoted.append(backslashes * 2, '\\');
        quoted.push_back('"');
        return quoted;
    };
    const auto replace_all = [](std::string &value, std::string_view needle,
                                std::string_view replacement) {
        bool replaced = false;
        std::size_t offset = 0;
        while ((offset = value.find(needle, offset)) != std::string::npos) {
            value.replace(offset, needle.size(), replacement);
            offset += replacement.size();
            replaced = true;
        }
        return replaced;
    };

    std::string command(command_template);
    const bool included_file = replace_all(command, "{file}",
        quote_argument(path::to_utf8(target)));
    replace_all(command, "{line}", std::to_string(std::max<std::uint64_t>(line, 1)));
    replace_all(command, "{column}",
                std::to_string(std::max<std::uint64_t>(column, 1)));
    if (!included_file) {
        command += ' ';
        command += quote_argument(path::to_utf8(target));
    }

    const int wide_size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        command.data(), static_cast<int>(command.size()), nullptr, 0);
    if (wide_size <= 0) {
        error = win_error(GetLastError());
        return false;
    }
    std::wstring wide_command(static_cast<std::size_t>(wide_size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, command.data(),
        static_cast<int>(command.size()), wide_command.data(), wide_size);
    wide_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const auto working_directory = target.parent_path().wstring();
    if (!CreateProcessW(nullptr, wide_command.data(), nullptr, nullptr, FALSE,
            CREATE_UNICODE_ENVIRONMENT, nullptr,
            working_directory.empty() ? nullptr : working_directory.c_str(),
            &startup, &process)) {
        error = win_error(GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool reveal_item(const std::filesystem::path &target, std::string &error)
{
    // The Shell can route a folder back to this process when pbFiler is the
    // default filer. Launch Explorer directly and do not wait for its window.
    if (target.empty() || target.native().find(L'"') != std::wstring::npos) {
        error = win_error(ERROR_INVALID_NAME);
        return false;
    }
    wchar_t directory[MAX_PATH]{};
    const auto count = GetSystemWindowsDirectoryW(directory, MAX_PATH);
    if (!count || count >= MAX_PATH) {
        error = win_error(count ? ERROR_INSUFFICIENT_BUFFER : GetLastError());
        return false;
    }
    const auto explorer = std::filesystem::path(directory) / L"explorer.exe";
    auto item = path::for_shell(target).make_preferred();
    if (!item.has_filename() && item.has_relative_path()) item = item.parent_path();
    std::wstring argument = item.native();
    if (argument.ends_with(L'\\')) argument += L'.';
    auto command = L"\"" + explorer.native() + (item == item.root_path() ? L"\" \"" : L"\" /select,\"")
        + argument + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(explorer.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        nullptr, &startup, &process)) {
        error = win_error(GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool show_properties(const std::vector<std::filesystem::path> &targets,
                     std::string &error)
{
    if (targets.empty()) {
        return false;
    }
    if (targets.size() == 1) {
        if (SHObjectProperties(GetForegroundWindow(), SHOP_FILEPATH,
                               targets.front().c_str(), nullptr)) {
            return true;
        }
        error = win_error(GetLastError());
        return false;
    }
    ComApartment apartment;
    ShellSelection selection;
    if (!make_shell_selection(targets, selection, error)) {
        return false;
    }
    ComPtr<IDataObject> data;
    const HRESULT object_result = selection.parent->GetUIObjectOf(
        GetForegroundWindow(), static_cast<UINT>(selection.children.size()),
        selection.children.data(), IID_IDataObject, nullptr,
        reinterpret_cast<void **>(data.put()));
    if (FAILED(object_result) || !data) {
        error = hresult_error(object_result);
        return false;
    }
    const HRESULT result = SHMultiFileProperties(data.get(), 0);
    if (FAILED(result)) {
        error = hresult_error(result);
        return false;
    }
    return true;
}

bool show_shell_context_menu(const std::vector<std::filesystem::path> &targets,
                             bool extended, std::string &error, FileContextAction *action, FileContextCommands *commands)
{
    if(action)*action=FileContextAction::None;
    error.clear();
    ComApartment apartment;
    ShellSelection selection;
    if (!make_shell_selection(targets, selection, error)) {
        return false;
    }
    ComPtr<IContextMenu> menu;
    const HRESULT result = selection.parent->GetUIObjectOf(
        GetForegroundWindow(), static_cast<UINT>(selection.children.size()),
        selection.children.data(), IID_IContextMenu, nullptr,
        reinterpret_cast<void **>(menu.put()));
    if (FAILED(result) || !menu) {
        error = hresult_error(result);
        return false;
    }
    return track_shell_menu(menu.get(), extended, error, nullptr, false, action, nullptr, commands);
}

bool show_folder_background_context_menu(const std::filesystem::path &folder,
                                         bool extended,
                                         FolderBackgroundAction &action,
                                         std::string &error, FileHistory *history)
{
    error.clear();
    action = FolderBackgroundAction::None;
    ComApartment apartment;
    PIDLIST_ABSOLUTE absolute = nullptr;
    HRESULT result = SHParseDisplayName(folder.c_str(), nullptr, &absolute,
                                        SFGAO_FOLDER, nullptr);
    if (FAILED(result) || !absolute) {
        error = hresult_error(result);
        return false;
    }
    ComPtr<IShellFolder> shell_folder;
    result = SHBindToObject(nullptr, absolute, nullptr,
                            IID_PPV_ARGS(shell_folder.put()));
    CoTaskMemFree(absolute);
    if (FAILED(result) || !shell_folder) {
        error = hresult_error(result);
        return false;
    }
    ComPtr<IContextMenu> menu;
    result = shell_folder->CreateViewObject(GetForegroundWindow(),
                                             IID_PPV_ARGS(menu.put()));
    if (FAILED(result) || !menu) {
        error = hresult_error(result);
        return false;
    }
    return track_shell_menu(menu.get(), extended, error, &action,
                            !path::is_shell_namespace(folder), nullptr, history);
}

bool invoke_file_manager_history(const std::filesystem::path &folder,
                                 bool redo, std::string &error)
{
    error.clear();
    ComApartment apartment;
    PIDLIST_ABSOLUTE absolute = nullptr;
    HRESULT result = SHParseDisplayName(folder.c_str(), nullptr, &absolute,
                                        SFGAO_FOLDER, nullptr);
    if (FAILED(result) || !absolute) {
        error = hresult_error(result);
        return false;
    }
    ComPtr<IShellFolder> shell_folder;
    result = SHBindToObject(nullptr, absolute, nullptr,
                            IID_PPV_ARGS(shell_folder.put()));
    CoTaskMemFree(absolute);
    if (FAILED(result) || !shell_folder) {
        error = hresult_error(result);
        return false;
    }
    ComPtr<IContextMenu> menu;
    const auto owner = GetForegroundWindow();
    result = shell_folder->CreateViewObject(owner, IID_PPV_ARGS(menu.put()));
    if (FAILED(result) || !menu) {
        error = hresult_error(result);
        return false;
    }
    HMENU popup = CreatePopupMenu();
    if (!popup) {
        error = win_error(GetLastError());
        return false;
    }
    result = menu->QueryContextMenu(popup, 0, 1, 0x7fff, CMF_NORMAL);
    DestroyMenu(popup);
    if (FAILED(result)) {
        error = hresult_error(result);
        return false;
    }
    CMINVOKECOMMANDINFOEX invoke{};
    invoke.cbSize = sizeof(invoke);
    invoke.fMask = CMIC_MASK_UNICODE;
    invoke.hwnd = owner;
    invoke.lpVerb = redo ? "redo" : "undo";
    invoke.lpVerbW = redo ? L"redo" : L"undo";
    invoke.nShow = SW_SHOWNORMAL;
    result = menu->InvokeCommand(
        reinterpret_cast<LPCMINVOKECOMMANDINFO>(&invoke));
    if (FAILED(result)) {
        error = hresult_error(result);
        return false;
    }
    return true;
}

bool set_file_clipboard(const std::vector<std::filesystem::path> &paths,
                        ClipboardAction action, std::string &error)
{
    if (paths.empty()) {
        return false;
    }
    std::size_t characters = 1;
    for (const auto &path : paths) {
        characters += path.native().size() + 1;
    }
    const SIZE_T bytes = sizeof(DROPFILES) + characters * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!data) {
        error = win_error(GetLastError());
        return false;
    }
    auto *drop = static_cast<DROPFILES *>(GlobalLock(data));
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    auto *cursor = reinterpret_cast<wchar_t *>(reinterpret_cast<BYTE *>(drop) + sizeof(DROPFILES));
    for (const auto &path : paths) {
        const auto &native = path.native();
        std::copy(native.begin(), native.end(), cursor);
        cursor += native.size() + 1;
    }
    GlobalUnlock(data);

    HGLOBAL effect_data = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (!effect_data) {
        GlobalFree(data);
        error = win_error(GetLastError());
        return false;
    }
    auto *effect = static_cast<DWORD *>(GlobalLock(effect_data));
    *effect = action == ClipboardAction::Move ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    GlobalUnlock(effect_data);
    const UINT effect_format = RegisterClipboardFormatW(L"Preferred DropEffect");

    // EmptyClipboard must associate ownership with a real window before writing.
    thread_local ClipboardOwner owner;
    if (!owner.window || !OpenClipboard(owner.window)) {
        GlobalFree(data);
        GlobalFree(effect_data);
        error = win_error(GetLastError());
        return false;
    }
    EmptyClipboard();
    const bool drop_set = SetClipboardData(CF_HDROP, data) != nullptr;
    const bool effect_set = drop_set
        && SetClipboardData(effect_format, effect_data) != nullptr;
    CloseClipboard();
    if (!drop_set) {
        GlobalFree(data);
        GlobalFree(effect_data);
        error = win_error(GetLastError());
        return false;
    }
    if (!effect_set) {
        GlobalFree(effect_data);
        error = win_error(GetLastError());
        return false;
    }
    return true;
}

std::vector<std::filesystem::path> get_file_clipboard(ClipboardAction &action,
                                                       std::string &error)
{
    std::vector<std::filesystem::path> result;
    action = ClipboardAction::Copy;
    if (!OpenClipboard(nullptr)) {
        error = win_error(GetLastError());
        return result;
    }
    if (auto data = GetClipboardData(CF_HDROP)) {
        auto drop = static_cast<HDROP>(data);
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            const UINT length = DragQueryFileW(drop, i, nullptr, 0);
            std::wstring value(length + 1, L'\0');
            DragQueryFileW(drop, i, value.data(), length + 1);
            value.resize(length);
            result.emplace_back(std::move(value));
        }
    }
    const UINT effect_format = RegisterClipboardFormatW(L"Preferred DropEffect");
    if (auto effect_data = GetClipboardData(effect_format)) {
        if (const auto *effect = static_cast<const DWORD *>(GlobalLock(effect_data))) {
            action = (*effect & DROPEFFECT_MOVE) ? ClipboardAction::Move : ClipboardAction::Copy;
            GlobalUnlock(effect_data);
        }
    }
    CloseClipboard();
    return result;
}

OperationResult shell_copy_or_move(const std::vector<std::filesystem::path> &sources,
                                   const std::filesystem::path &destination,
                                   ClipboardAction action,
                                   CollisionPolicy collisions)
{
    return shell_copy_or_move(sources, destination, action, collisions, {});
}

bool restore_trash_item(const std::filesystem::path &trashed,
                        const std::filesystem::path &original, std::string &error)
{
    error.clear(); ComApartment apartment;
    std::error_code ec;
    if (std::filesystem::exists(original,ec)) { error="history.conflict"; return false; }
    ComPtr<IShellFolder> desktop, recycle;
    PIDLIST_ABSOLUTE recycle_id=nullptr;
    HRESULT hr=SHGetDesktopFolder(desktop.put());
    if(SUCCEEDED(hr))hr=SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder,0,nullptr,&recycle_id);
    if(SUCCEEDED(hr))hr=desktop->BindToObject(recycle_id,nullptr,IID_PPV_ARGS(recycle.put()));
    if(recycle_id)CoTaskMemFree(recycle_id);
    if(FAILED(hr)){error=hresult_error(hr);return false;}
    ComPtr<IEnumIDList> items;
    hr=recycle->EnumObjects(nullptr,SHCONTF_FOLDERS|SHCONTF_NONFOLDERS|SHCONTF_INCLUDEHIDDEN,items.put());
    if(FAILED(hr)||!items){error="history.missing_backup";return false;}
    PITEMID_CHILD child=nullptr;
    while(items->Next(1,&child,nullptr)==S_OK){
        ComPtr<IShellItem> item;
        hr=SHCreateItemWithParent(nullptr,recycle.get(),child,IID_PPV_ARGS(item.put()));
        const bool matches=SUCCEEDED(hr)&&path::equivalent_lexical(shell_item_path(item.get()),trashed);
        if(!matches){CoTaskMemFree(child);child=nullptr;continue;}
        // Move the actual Recycle Bin namespace item, rather than its $R
        // filesystem path. Let the namespace maintain its own metadata.
        ComPtr<IShellItem> folder;
        hr=shell_item(original.parent_path(),folder,error)?S_OK:E_FAIL;
        ComPtr<IFileOperation> operation;
        if(SUCCEEDED(hr))hr=CoCreateInstance(CLSID_FileOperation,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(operation.put()));
        if(SUCCEEDED(hr))hr=operation->SetOperationFlags(FOF_SILENT|FOF_NOCONFIRMMKDIR|FOFX_EARLYFAILURE);
        if(SUCCEEDED(hr))hr=operation->MoveItem(item.get(),folder.get(),original.filename().c_str(),nullptr);
        if(SUCCEEDED(hr))hr=operation->PerformOperations();
        CoTaskMemFree(child);
        if(FAILED(hr)){error=hresult_error(hr);return false;}
        operation.put();folder.put();item.put();items.put();recycle.put();desktop.put();
        for(int attempt=0;attempt<1000;++attempt){
            if(std::filesystem::exists(original,ec)&&!std::filesystem::exists(trashed,ec))return true;
            MSG message;while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){TranslateMessage(&message);DispatchMessageW(&message);}
            Sleep(10);
        }
        error="history.restore_failed";return false;
    }
    error="history.missing_backup";return false;
}

OperationResult shell_copy_or_move(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    ClipboardAction action,
    CollisionPolicy collisions,
    const OperationControl &control)
{
    try {
        if (auto result = transfer_long_paths(sources, destination, action, collisions, control))
            return std::move(*result);
        return perform_file_operation(
            sources, &destination, action, collisions, false, control);
    } catch (const std::exception &error) {
        OperationResult result;
        result.failed = sources.size();
        result.total = sources.size();
        result.cancelled = control.stop.stop_requested();
        result.message = error.what();
        notify_progress(control, result, {});
        return result;
    } catch (...) {
        OperationResult result;
        result.failed = sources.size();
        result.total = sources.size();
        result.cancelled = control.stop.stop_requested();
        result.message = "file.operation_failed";
        notify_progress(control, result, {});
        return result;
    }
}

OperationResult create_file_links(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    const OperationControl &control)
{
    OperationResult result;
    result.total = sources.size();
    notify_progress(control, result, {});
    try {
        auto history=control.history?control.history->begin("history.link"):nullptr;
        ComApartment apartment;
        std::error_code directory_error;
        if (!std::filesystem::is_directory(destination, directory_error)
            || directory_error) {
            result.failed = sources.size();
            result.message = directory_error ? directory_error.message()
                                             : "file.destination_invalid";
            notify_progress(control, result, destination);
            return result;
        }
        for (const auto &source : sources) {
            if (control.stop.stop_requested()) {
                result.cancelled = true;
                break;
            }
            std::filesystem::path target = destination /
                (source.filename().wstring() + L".lnk");
            for (int copy = 2; std::filesystem::exists(target) && copy < 10000;
                 ++copy) {
                target = destination / (source.filename().wstring() + L" ("
                    + std::to_wstring(copy) + L").lnk");
            }
            ComPtr<IShellLinkW> link;
            HRESULT status = CoCreateInstance(CLSID_ShellLink, nullptr,
                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()));
            if (SUCCEEDED(status)) status = link->SetPath(source.c_str());
            if (SUCCEEDED(status)) {
                status = link->SetWorkingDirectory(source.parent_path().c_str());
            }
            ComPtr<IPersistFile> persist;
            if (SUCCEEDED(status)) {
                status = link->QueryInterface(IID_PPV_ARGS(persist.put()));
            }
            if (history && SUCCEEDED(status)) history->capture(target);
            if (SUCCEEDED(status)) status = persist->Save(target.c_str(), TRUE);
            if (SUCCEEDED(status)) {
                if(history)history->output({},target,false);
                ++result.succeeded;
            } else {
                ++result.failed;
                if (result.message.empty()) result.message = hresult_error(status);
            }
            notify_progress(control, result, source);
        }
    } catch (const std::exception &exception) {
        result.failed += result.total - result.succeeded - result.failed;
        result.message = exception.what();
    } catch (...) {
        result.failed += result.total - result.succeeded - result.failed;
        result.message = "file.operation_failed";
    }
    notify_progress(control, result, {});
    return result;
}

OperationResult move_to_trash(const std::vector<std::filesystem::path> &targets)
{
    return move_to_trash(targets, {});
}

OperationResult move_to_trash(const std::vector<std::filesystem::path> &targets,
                              const OperationControl &control)
{
    try {
        return perform_file_operation(targets, nullptr, ClipboardAction::Move,
                                      CollisionPolicy::Ask, true, control);
    } catch (const std::exception &error) {
        OperationResult result;
        result.failed = targets.size();
        result.total = targets.size();
        result.cancelled = control.stop.stop_requested();
        result.message = error.what();
        notify_progress(control, result, {});
        return result;
    } catch (...) {
        OperationResult result;
        result.failed = targets.size();
        result.total = targets.size();
        result.cancelled = control.stop.stop_requested();
        result.message = "file.operation_failed";
        notify_progress(control, result, {});
        return result;
    }
}

bool is_default_filer()
{
    const auto exe = executable_path();
    return !exe.empty() && default_filer::is_registered(HKEY_CLASSES_ROOT, exe.wstring());
}

static bool set_default_filer_sync(bool enable, std::string &error)
{
    error.clear();
    const auto exe = executable_path();
    const LONG status = default_filer::set_registered(HKEY_CURRENT_USER, exe.wstring(), enable);
    if (status != ERROR_SUCCESS) {
        error = win_error(status);
        return false;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
    if (enable && !is_default_filer()) {
        error = "Windows folder association could not be verified";
        return false;
    }
    return true;
}

void set_default_filer(bool enable, DefaultFilerCallback completion)
{
    std::string error;
    const bool succeeded = set_default_filer_sync(enable, error);
    completion(succeeded, std::move(error));
}

bool system_uses_dark_theme()
{
    DWORD value = 1;
    DWORD size = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value == 0;
}

int show_popup_menu(void *native_window, const std::vector<PopupMenuItem> &items) noexcept
{
    const auto owner = static_cast<HWND>(native_window);
    POINT point{};
    if (!owner || items.empty()) return -1;
    if (!GetCursorPos(&point)) {
        const auto pos = GetMessagePos();
        point = {static_cast<short>(LOWORD(pos)), static_cast<short>(HIWORD(pos))};
    }
    const auto menu = CreatePopupMenu();
    if (!menu) return -1;
    int result = -1;
    try {
        for (const auto &item : items) {
            const auto label = path::from_utf8(item.label);
            const auto flags = item.separator ? MF_SEPARATOR
                : MF_STRING | (item.enabled ? MF_ENABLED : MF_GRAYED);
            if (!AppendMenuW(menu, flags, item.id, label.c_str())) {
                DestroyMenu(menu);
                return -1;
            }
        }
        const auto command = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                               point.x, point.y, owner, nullptr);
        if (command) result = command;
    } catch (...) {
        // Failure to construct a native menu leaves the edit in progress.
    }
    DestroyMenu(menu);
    return result;
}

void apply_native_window_theme(void *native_window, bool dark) noexcept
{
    const auto window = static_cast<HWND>(native_window);

    // Set this before window creation when possible so HMENU starts with the
    // same appearance as the application rather than the desktop default.
    if (HMODULE theme = LoadLibraryW(L"uxtheme.dll")) {
        using SetPreferredAppMode = int (WINAPI *)(int);
        using AllowDarkModeForWindow = BOOL (WINAPI *)(HWND, BOOL);
        using FlushMenuThemes = void (WINAPI *)();
        const auto set_app_mode = reinterpret_cast<SetPreferredAppMode>(
            GetProcAddress(theme, MAKEINTRESOURCEA(135)));
        const auto allow_window = reinterpret_cast<AllowDarkModeForWindow>(
            GetProcAddress(theme, MAKEINTRESOURCEA(133)));
        const auto flush_menus = reinterpret_cast<FlushMenuThemes>(
            GetProcAddress(theme, MAKEINTRESOURCEA(136)));
        if (set_app_mode) set_app_mode(dark ? 2 : 3); // ForceDark / ForceLight
        if (window && allow_window) allow_window(window, dark ? TRUE : FALSE);
        if (window) {
            SetWindowTheme(window, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        }
        if (flush_menus) flush_menus();
        FreeLibrary(theme);
    }

    if (!window) return;

    if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
        using SetAttribute = HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
        if (const auto set_attribute = reinterpret_cast<SetAttribute>(
                GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
            const BOOL enabled = dark ? TRUE : FALSE;
            constexpr DWORD immersive_dark_mode = 20;
            if (FAILED(set_attribute(window, immersive_dark_mode,
                                     &enabled, sizeof(enabled)))) {
                constexpr DWORD immersive_dark_mode_before_20h1 = 19;
                set_attribute(window, immersive_dark_mode_before_20h1,
                              &enabled, sizeof(enabled));
            }
            constexpr DWORD caption_color_attribute = 35;
            constexpr DWORD text_color_attribute = 36;
            const COLORREF caption = dark ? RGB(31, 31, 33) : RGB(245, 245, 247);
            const COLORREF text = dark ? RGB(245, 245, 247) : RGB(29, 29, 31);
            set_attribute(window, caption_color_attribute,
                          &caption, sizeof(caption));
            set_attribute(window, text_color_attribute, &text, sizeof(text));
        }
        FreeLibrary(dwm);
    }

    SendMessageW(window, WM_THEMECHANGED, 0, 0);
    SendMessageW(window, WM_SETTINGCHANGE, 0,
                 reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    DrawMenuBar(window);
    RedrawWindow(window, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
}

void center_window_on_primary_display(void *native_window) noexcept
{
    const auto window = static_cast<HWND>(native_window);
    if (!window) return;
    RECT bounds{};
    MONITORINFO monitor{sizeof(monitor)};
    const auto primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!GetWindowRect(window, &bounds) || !GetMonitorInfoW(primary, &monitor)) return;
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    const int x = monitor.rcWork.left + ((monitor.rcWork.right - monitor.rcWork.left) - width) / 2;
    const int y = monitor.rcWork.top + ((monitor.rcWork.bottom - monitor.rcWork.top) - height) / 2;
    SetWindowPos(window, nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

std::size_t physical_core_count()
{
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0) {
        return std::max<std::size_t>(1, std::thread::hardware_concurrency());
    }
    std::vector<unsigned char> storage(bytes);
    auto *information = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
        storage.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, information, &bytes)) {
        return std::max<std::size_t>(1, std::thread::hardware_concurrency());
    }
    std::size_t count = 0;
    DWORD offset = 0;
    while (offset + sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX) <= bytes) {
        const auto *entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(
            storage.data() + offset);
        if (entry->Size == 0 || offset + entry->Size > bytes) break;
        if (entry->Relationship == RelationProcessorCore) ++count;
        offset += entry->Size;
    }
    return std::max<std::size_t>(count, 1);
}

} // namespace pbfiler::platform
