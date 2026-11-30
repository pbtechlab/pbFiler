#include "platform/win/long_path_transfer.h"
#include "core/path.h"
#include "ops/file_history.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <system_error>

namespace pbfiler::platform {
namespace {
namespace fs = std::filesystem;

[[noreturn]] void fail(DWORD code)
{
    throw std::system_error(static_cast<int>(code), std::system_category());
}

DWORD attributes(const fs::path &p)
{
    const auto attrs = GetFileAttributesW(path::for_io(p).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const auto error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) fail(error);
    }
    return attrs;
}

// Enumeration provides reparse attributes without an extra stat per child.
template<class Visit>
bool children(const fs::path &dir, Visit visit)
{
    WIN32_FIND_DATAW data{};
    struct Search {
        HANDLE handle;
        ~Search() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
    } search{FindFirstFileW(path::for_io(dir / L"*").c_str(), &data)};
    if (search.handle == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return true;
        fail(error);
    }
    do {
        const std::wstring_view name(data.cFileName);
        if (name != L"." && name != L".." && !visit(data)) return false;
    } while (FindNextFileW(search.handle, &data));
    const auto error = GetLastError();
    if (error != ERROR_NO_MORE_FILES) fail(error);
    return true;
}

struct Item { fs::path from, to; };

bool long_name(const fs::path &p) { return p.native().size() >= MAX_PATH - 12; }

bool needs_native(const Item &root, std::stop_token stop)
{
    if (long_name(root.from) || long_name(root.to)) return true;
    const auto attrs = attributes(root.from);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)
        || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    std::vector<Item> pending{root};
    while (!pending.empty()) {
        auto item = std::move(pending.back());
        pending.pop_back();
        const bool short_tree = children(item.from, [&](const auto &entry) {
            if (stop.stop_requested()) return false;
            Item child{item.from / entry.cFileName, item.to / entry.cFileName};
            if (long_name(child.from) || long_name(child.to)) return false;
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                && !(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                pending.push_back(std::move(child));
            return true;
        });
        if (!short_tree) return true;
    }
    return false;
}

class Progress {
public:
    explicit Progress(const OperationControl &control, std::size_t count) : control_(control)
    {
        report.total = count;
        apartment_ = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (control.native_progress && SUCCEEDED(CoCreateInstance(CLSID_ProgressDialog, nullptr,
                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog_)))) {
            dialog_->SetTitle(L"pbFiler");
            dialog_->StartProgressDialog(nullptr, nullptr, PROGDLG_NORMAL, nullptr);
        }
    }
    ~Progress() {
        if (dialog_) { dialog_->StopProgressDialog(); dialog_->Release(); }
        if (SUCCEEDED(apartment_)) CoUninitialize();
    }
    bool cancelled() const {
        return control_.stop.stop_requested() || (dialog_ && dialog_->HasUserCancelled());
    }
    void update(const fs::path &p) {
        const auto done = report.succeeded + report.skipped + report.failed;
        if (dialog_) {
            dialog_->SetLine(1, p.filename().c_str(), FALSE, nullptr);
            dialog_->SetProgress64(done, report.total);
        }
        if (control_.progress) {
            try { control_.progress({report.total, done, p, {}, {}}); } catch (...) {}
        }
        if (cancelled()) fail(ERROR_REQUEST_ABORTED);
    }
    Item current_item;
    OperationResult report;
private:
    const OperationControl &control_;
    HRESULT apartment_;
    IProgressDialog *dialog_ = nullptr;
};

DWORD CALLBACK on_copy(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER,
                       DWORD, DWORD, HANDLE, HANDLE, void *state)
{
    return static_cast<Progress *>(state)->cancelled() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

CollisionPolicy collision(const Item &item, CollisionPolicy policy, const OperationControl &control)
{
    if (policy != CollisionPolicy::Ask) return policy;
    if (control.resolve_collision) {
        auto answer = control.resolve_collision(item.from, item.to);
        if (!answer || *answer == CollisionPolicy::Ask) fail(ERROR_CANCELLED);
        return *answer;
    }
    if (!control.native_progress) return CollisionPolicy::KeepBoth;
    const bool ja = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_JAPANESE;
    auto message = item.to.filename().wstring() + (ja
        ? L" は既に存在します。上書きしますか？\n「いいえ」でスキップします。"
        : L" already exists. Replace it?\nChoose No to skip it.");
    switch (MessageBoxW(nullptr, message.c_str(), L"pbFiler", MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2)) {
    case IDYES: return CollisionPolicy::Replace;
    case IDNO: return CollisionPolicy::Skip;
    default: fail(ERROR_CANCELLED);
    }
}

fs::path copy_name(const fs::path &original, bool directory)
{
    const auto stem = directory ? original.filename() : original.stem();
    const auto ext = directory ? fs::path{} : original.extension();
    for (unsigned n = 2; n < 10000; ++n) {
        const auto candidate = original.parent_path() /
            (stem.wstring() + L" (" + std::to_wstring(n) + L")" + ext.wstring());
        if (attributes(candidate) == INVALID_FILE_ATTRIBUTES) return candidate;
    }
    fail(ERROR_ALREADY_EXISTS);
}

fs::path temporary_sibling(const fs::path &target)
{
    GUID id{};
    if (FAILED(CoCreateGuid(&id))) fail(ERROR_GEN_FAILURE);
    wchar_t name[40]{};
    StringFromGUID2(id, name, 40);
    return path::for_io(target.parent_path() / name);
}

// A failed copy or cancellation cannot truncate the current destination.
void copy_leaf(const Item &item, bool replace, Progress &progress)
{
    const auto from = path::for_io(item.from), to = path::for_io(item.to);
    if (!replace) {
        if (!CopyFileExW(from.c_str(), to.c_str(), on_copy, &progress, nullptr,
                         COPY_FILE_FAIL_IF_EXISTS | COPY_FILE_COPY_SYMLINK)) fail(GetLastError());
        return;
    }
    const auto temp = temporary_sibling(item.to);
    if (!CopyFileExW(from.c_str(), temp.c_str(), on_copy, &progress, nullptr,
                     COPY_FILE_FAIL_IF_EXISTS | COPY_FILE_COPY_SYMLINK)) fail(GetLastError());
    if (!MoveFileExW(temp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const auto error = GetLastError();
        if (!DeleteFileW(temp.c_str())) {
            SetFileAttributesW(temp.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(temp.c_str());
        }
        fail(error);
    }
}

bool transfer(Item root, ClipboardAction action, CollisionPolicy policy,
              const OperationControl &control, Progress &progress)
{
    struct Work {
        Item item;
        bool finish_directory = false;
        std::optional<fs::file_time_type> last_write;
    };
    const bool moving = action == ClipboardAction::Move;
    std::vector<Work> stack{{root}};
    bool skipped = false;
    while (!stack.empty()) {
        auto work = std::move(stack.back());
        stack.pop_back();
        auto &item = work.item;
        progress.current_item = item;
        progress.update(item.from);
        if (work.finish_directory) {
            if (work.last_write) fs::last_write_time(path::for_io(item.to), *work.last_write);
            if (moving && !RemoveDirectoryW(path::for_io(item.from).c_str())) {
                const auto e = GetLastError();
                if (!skipped || e != ERROR_DIR_NOT_EMPTY) fail(e);
            }
            continue;
        }
        const auto attrs = attributes(item.from);
        if (attrs == INVALID_FILE_ATTRIBUTES) fail(ERROR_FILE_NOT_FOUND);
        const bool directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        auto existing = attributes(item.to);
        if (existing != INVALID_FILE_ATTRIBUTES) {
            const auto decision = collision(item, policy, control);
            if (decision == CollisionPolicy::Skip) { skipped = true; continue; }
            if (decision == CollisionPolicy::KeepBoth) {
                item.to = copy_name(item.to, directory);
                existing = INVALID_FILE_ATTRIBUTES;
            } else {
                if (fs::equivalent(path::for_io(item.from), path::for_io(item.to))
                    || directory != bool(existing & FILE_ATTRIBUTE_DIRECTORY)
                    || (existing & FILE_ATTRIBUTE_REPARSE_POINT)) fail(ERROR_ALREADY_EXISTS);
            }
        }
        if (moving && (!directory || existing == INVALID_FILE_ATTRIBUTES)) {
            DWORD flags = directory ? 0 : MOVEFILE_COPY_ALLOWED;
            if (existing != INVALID_FILE_ATTRIBUTES) flags |= MOVEFILE_REPLACE_EXISTING;
            if (MoveFileWithProgressW(path::for_io(item.from).c_str(), path::for_io(item.to).c_str(),
                                      on_copy, &progress, flags)) {
                if (attributes(item.from) != INVALID_FILE_ATTRIBUTES) fail(ERROR_ACCESS_DENIED);
                continue;
            }
            const auto error = GetLastError();
            if (!directory || error != ERROR_NOT_SAME_DEVICE) fail(error);
        }
        if (!directory) { copy_leaf(item, existing != INVALID_FILE_ATTRIBUTES, progress); continue; }
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            // Copy the link itself. Never descend into a junction or symlink.
            fs::copy_symlink(path::for_io(item.from), path::for_io(item.to));
            if (moving && !RemoveDirectoryW(path::for_io(item.from).c_str())) fail(GetLastError());
            continue;
        }
        if (existing == INVALID_FILE_ATTRIBUTES &&
            !CreateDirectoryExW(path::for_io(item.from).c_str(), path::for_io(item.to).c_str(), nullptr))
            fail(GetLastError());
        if (existing == INVALID_FILE_ATTRIBUTES)
            stack.push_back({item, true, fs::last_write_time(path::for_io(item.from))});
        else if (moving) stack.push_back({item, true, {}});
        children(item.from, [&](const auto &entry) {
            if (progress.cancelled()) fail(ERROR_REQUEST_ABORTED);
            stack.push_back({{item.from / entry.cFileName, item.to / entry.cFileName}});
            return true;
        });
    }
    return !skipped;
}
}

std::optional<OperationResult> transfer_long_paths(
    const std::vector<fs::path> &sources, const fs::path &destination,
    ClipboardAction action, CollisionPolicy policy, const OperationControl &control)
{
    if (!std::any_of(sources.begin(), sources.end(), [&](const auto &p) {
        try { return needs_native({p, destination / p.filename()}, control.stop); }
        catch (const std::system_error &) { return false; } // Let the transfer report that item's error.
    })) return {};
    Progress progress(control, sources.size());
    auto history = control.history ? control.history->begin(
        action == ClipboardAction::Move ? "history.move" : "history.copy") : nullptr;
    for (const auto &source : sources) {
        try {
            progress.current_item = {source, destination / source.filename()};
            progress.update(source);
            const bool moving = action == ClipboardAction::Move;
            Item item{source, destination / source.filename()};
            auto existing = attributes(item.to);
            const auto source_attrs = attributes(source);
            if (source_attrs == INVALID_FILE_ATTRIBUTES) fail(ERROR_FILE_NOT_FOUND);
            const bool directory = (source_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if ((moving && path::equivalent_lexical(source.parent_path(), destination))
                || (directory && !(source_attrs & FILE_ATTRIBUTE_REPARSE_POINT)
                    && path::is_same_or_descendant(fs::canonical(path::for_io(destination)),
                                                   fs::canonical(path::for_io(source)))))
                fail(ERROR_INVALID_PARAMETER);
            auto decision = policy;
            if (existing != INVALID_FILE_ATTRIBUTES) {
                decision = collision(item, policy, control);
                if (decision == CollisionPolicy::Skip) { ++progress.report.skipped; continue; }
                if (decision == CollisionPolicy::KeepBoth) {
                    item.to = copy_name(item.to, directory);
                    existing = INVALID_FILE_ATTRIBUTES;
                }
            }
            if (history) {
                if (moving) history->capture(source, fs::is_directory(path::for_io(source)));
                history->capture(item.to);
            }
            bool complete = false;
            if (!moving && directory && existing == INVALID_FILE_ATTRIBUTES
                && !(source_attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                // Publish a new tree only after every child is present. Keep a
                // private container so cleanup can never touch a racing target.
                const auto staging = temporary_sibling(item.to);
                if (!CreateDirectoryW(staging.c_str(), nullptr)) fail(GetLastError());
                struct Cleanup {
                    const fs::path &p;
                    ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
                } cleanup{staging};
                const auto payload = staging / L"d";
                complete = transfer({source, payload}, action, CollisionPolicy::Skip, control, progress);
                if (complete && !MoveFileExW(payload.c_str(), path::for_io(item.to).c_str(), 0))
                    fail(GetLastError());
            } else {
                complete = transfer(item, action, decision, control, progress);
            }
            if (complete) {
                if (history) history->output(source, item.to, moving);
                ++progress.report.succeeded;
            } else ++progress.report.skipped;
        } catch (const std::system_error &e) {
            if (e.code().value() == ERROR_REQUEST_ABORTED || e.code().value() == ERROR_CANCELLED
                || progress.cancelled()) { progress.report.cancelled = true; break; }
            if (action == ClipboardAction::Move && !progress.report.first_failure)
                progress.report.first_failure = FileFailure{"history.move", progress.current_item.from,
                    progress.current_item.to, e.code().message(), access_issue(e.code())};
            ++progress.report.failed;
            if (progress.report.message.empty()) progress.report.message = e.what();
        }
    }
    return progress.report;
}
}
