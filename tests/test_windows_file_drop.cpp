#include "platform/win/windows_file_drag_drop_internal.h"
#include "platform/platform_actions.h"
#include <shlobj.h>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace pbfiler::platform;
namespace native = pbfiler::platform::windows_file_drag_drop_detail;
namespace fs = std::filesystem;
namespace {
void check(bool value, const char *message)
{
    if (!value) throw std::runtime_error(message);
}
template<class T> struct Com {
    T *value = nullptr;
    ~Com() { if (value) value->Release(); }
    T *operator->() const { return value; }
};
struct Fixture {
    fs::path root = fs::temp_directory_path() / (L"pbfiler-drop-" + std::to_wstring(GetCurrentProcessId()));
    fs::path output = root / L"received.bin";
    std::wstring old_output;
    bool had_output = false;
    Fixture()
    {
        fs::create_directories(root);
        wchar_t previous[32768]{};
        had_output = GetEnvironmentVariableW(L"PBFILER_DROP_TEST_OUTPUT", previous, 32768) != 0;
        old_output = previous;
        SetEnvironmentVariableW(L"PBFILER_DROP_TEST_OUTPUT", output.c_str());
    }
    ~Fixture()
    {
        SetEnvironmentVariableW(L"PBFILER_DROP_TEST_OUTPUT", had_output ? old_output.c_str() : nullptr);
        std::error_code error;
        fs::remove_all(root, error);
    }
    void wait_arguments(const std::vector<fs::path> &expected)
    {
        for (int i = 0; i < 500 && !fs::exists(output); ++i) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message); DispatchMessageW(&message);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(fs::exists(output), "Shell drop recipient ran");
        std::ifstream stream(output, std::ios::binary);
        int count = 0;
        stream.read(reinterpret_cast<char *>(&count), sizeof(count));
        check(count == static_cast<int>(expected.size()), "all drop arguments received");
        for (const auto &path : expected) {
            unsigned int size = 0;
            stream.read(reinterpret_cast<char *>(&size), sizeof(size));
            check(size < 32768, "bounded argument size");
            std::wstring value(size, L'\0');
            stream.read(reinterpret_cast<char *>(value.data()), size * sizeof(wchar_t));
            check(bool(stream), "complete argument data");
            std::error_code error;
            check(fs::equivalent(value, path, error) && !error, "exact Unicode/spaced file or folder argument");
        }
        stream.close();
        fs::remove(output);
    }
};

void make_shortcut(const fs::path &link, const fs::path &target)
{
    Com<IShellLinkW> shell;
    check(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&shell.value))), "create shortcut");
    check(SUCCEEDED(shell->SetPath(target.c_str())), "shortcut target");
    Com<IPersistFile> file;
    check(SUCCEEDED(shell->QueryInterface(IID_PPV_ARGS(&file.value))), "persist shortcut");
    check(SUCCEEDED(file->Save(link.c_str(), TRUE)), "save shortcut");
}

void test_explorer_source()
{
    Fixture f;
    const auto source = f.root / L"external 日本語.txt";
    const auto destination = f.root / L"destination";
    std::ofstream(source) << "Explorer data object";
    fs::create_directories(destination);
    PIDLIST_ABSOLUTE pidl = nullptr;
    check(SUCCEEDED(SHParseDisplayName(source.c_str(), nullptr, &pidl, 0, nullptr)), "parse external item");
    Com<IShellFolder> parent;
    PCUITEMID_CHILD child = nullptr;
    const auto bound = SHBindToParent(pidl, IID_PPV_ARGS(&parent.value), &child);
    Com<IDataObject> data;
    const auto created = SUCCEEDED(bound)
        ? parent->GetUIObjectOf(nullptr, 1, &child, IID_IDataObject, nullptr,
                               reinterpret_cast<void **>(&data.value)) : bound;
    CoTaskMemFree(pidl);
    check(SUCCEEDED(created), "Explorer-compatible Shell data object");
    bool entered = false, dropped = false;
    FileDropTargetOptions options;
    options.destination = [&](FileDropPoint) { return destination; };
    options.handler = [&](const FileDropEvent &event) {
        if (event.phase == FileDropPhase::Leave) return FileDragEffect::None;
        check(event.paths.size() == 1 && fs::equivalent(event.paths[0], source), "external file decoded");
        entered |= event.phase == FileDropPhase::Enter;
        if (event.phase == FileDropPhase::Drop) {
            dropped = true;
            // Also exercise paths accepted by std::filesystem but rejected by
            // the Shell unless normalized at the native-operation boundary.
            auto mixed = destination.generic_wstring();
            const auto result = shell_copy_or_move({source}, fs::path(mixed),
                ClipboardAction::Copy, CollisionPolicy::Skip);
            check(result.succeeded == 1 && !result.failed, "external copy reaches disk");
        }
        return event.proposed_effect;
    };
    Com<IDropTarget> target{native::make_drop_target(nullptr, std::move(options))};
    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    check(SUCCEEDED(target->DragEnter(data.value, MK_CONTROL | MK_LBUTTON, {}, &effect))
        && effect == DROPEFFECT_COPY && entered, "Explorer enter accepts CF_HDROP despite unsupported private format");
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    check(SUCCEEDED(target->Drop(data.value, MK_CONTROL, {}, &effect))
        && effect == DROPEFFECT_COPY && dropped, "Explorer drop accepted");
    check(fs::exists(source) && fs::exists(destination / source.filename()), "external copy preserves source");
}

// WinRAR offers relative archive names during hover, and replaces CF_HDROP
// after QueryContinueDrag permits the drop. Its temporary files cannot outlive
// Drop, so accepting a queued path-only copy is insufficient.
class DelayedArchiveData final : public IDataObject {
public:
    DelayedArchiveData(std::vector<fs::path> preview, std::vector<fs::path> extracted)
        : preview_(native::make_data_object(std::move(preview), DROPEFFECT_COPY, 0)),
          extracted_(native::make_data_object(std::move(extracted), DROPEFFECT_COPY, 0)) {}
    ~DelayedArchiveData() { preview_->Release(); extracted_->Release(); }
    bool materialized = false;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != IID_IUnknown && iid != IID_IDataObject) return E_NOINTERFACE;
        *result = static_cast<IDataObject *>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_; if (!remaining) delete this; return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC *format, STGMEDIUM *medium) override {
        if (!format || format->cfFormat != CF_HDROP) return DV_E_FORMATETC;
        return (materialized ? extracted_ : preview_)->GetData(format, medium);
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *format) override {
        return format && format->cfFormat == CF_HDROP ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC *format, STGMEDIUM *medium, BOOL release) override {
        return extracted_->SetData(format, medium, release);
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **result) override {
        if (direction != DATADIR_GET) return E_NOTIMPL;
        FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        return SHCreateStdEnumFmtEtc(1, &format, result);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override { return OLE_E_ADVISENOTSUPPORTED; }
private:
    ULONG references_ = 1;
    IDataObject *preview_;
    IDataObject *extracted_;
};

void test_delayed_archive_source()
{
    Fixture f;
    const auto staging = f.root / L"archive temporary";
    const auto destination = f.root / L"extracted";
    const fs::path name = L"payload 日本語.txt", folder = L"nested folder";
    fs::create_directories(staging / folder);
    fs::create_directory(destination);
    std::ofstream(staging / name) << "archive contents";
    std::ofstream(staging / folder / L"child.txt") << "nested contents";
    Com<DelayedArchiveData> data{new DelayedArchiveData({name, folder}, {staging / name, staging / folder})};
    bool entered = false, dropped = false, reject = false;
    FileDropTargetOptions options;
    options.delegate_file_targets = true;
    options.destination = [&](FileDropPoint) { return destination; };
    options.handler = [&](const FileDropEvent &event) {
        if (event.phase == FileDropPhase::Leave || reject) return FileDragEffect::None;
        check(event.shell_file_target && event.deferred_source_paths, "archive transfer uses original Shell data object");
        if (event.phase == FileDropPhase::Drop) {
            dropped = true;
            check(event.paths.size() == 2 && event.paths[0].is_absolute(), "drop re-reads extracted absolute paths");
        } else {
            entered = true;
            check(event.paths.empty(), "relative archive preview never reaches filesystem handler");
        }
        return event.proposed_effect;
    };
    Com<IDropTarget> target{native::make_drop_target(nullptr, options)};
    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    check(SUCCEEDED(target->DragEnter(data.value, MK_LBUTTON, {}, &effect))
        && effect == DROPEFFECT_COPY && entered, "relative archive preview is accepted before extraction");
    effect = DROPEFFECT_COPY;
    check(SUCCEEDED(target->DragOver(MK_LBUTTON, {}, &effect)) && effect == DROPEFFECT_COPY,
        "archive hover retains extraction cursor");
    target->DragLeave();
    check(fs::is_empty(destination) && !data->materialized && !dropped, "archive hover and cancel never transfer files");

    // UI paths may contain forward slashes. Shell handlers require the native
    // form, even though std::filesystem accepts either spelling.
    auto mixed_options = options;
    mixed_options.destination = [&](FileDropPoint) { return fs::path(destination.generic_wstring()); };
    Com<IDropTarget> mixed_target{native::make_drop_target(nullptr, mixed_options)};
    effect = DROPEFFECT_COPY;
    mixed_target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    check(effect == DROPEFFECT_COPY, "archive preview accepts mixed-separator destination");
    mixed_target->DragLeave();

    effect = DROPEFFECT_COPY;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    target->Drop(data.value, 0, {}, &effect);
    check(effect == DROPEFFECT_NONE && !dropped && fs::is_empty(destination), "unresolved relative paths are rejected at Drop");

    effect = DROPEFFECT_COPY;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    data->materialized = true;
    reject = true;
    target->Drop(data.value, 0, {}, &effect);
    check(effect == DROPEFFECT_NONE && !dropped && fs::is_empty(destination), "handler refusal prevents archive transfer");
    data->materialized = false;
    reject = false;
    effect = DROPEFFECT_COPY;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    data->materialized = true;
    target->Drop(data.value, 0, {}, &effect);
    check(effect == DROPEFFECT_COPY && dropped, "extracted archive is copied on drop");
    // The source may discard its extracted temporary directory immediately.
    check(fs::exists(destination / name) && fs::exists(destination / folder / L"child.txt"),
        "archive contents reach destination before Drop returns");
    fs::remove_all(staging);
    std::string content;
    std::ifstream(destination / name) >> content;
    check(content == "archive", "copied archive contents survive source cleanup");

    for (const fs::path invalid : {fs::path(L"..\\escape.txt"), fs::path(L"C:drive-relative.txt"),
                                  fs::path(L"\\root-relative.txt"), fs::path(L"bad:stream")}) {
        Com<DelayedArchiveData> bad{new DelayedArchiveData({invalid}, {destination / name})};
        entered = false;
        effect = DROPEFFECT_COPY;
        target->DragEnter(bad.value, MK_LBUTTON, {}, &effect);
        check(effect == DROPEFFECT_NONE && !entered, "unsafe relative archive previews are rejected");
        target->DragLeave();
    }
}

void test_external_shell_shortcuts()
{
    Fixture f;
    const auto source = f.root / L"shortcut 日本語.txt";
    const auto folder = f.root / L"source folder";
    const auto destination = f.root / L"shortcut destination";
    const auto other = f.root / L"other folder" / L"別のファイル.txt";
    std::ofstream(source) << "shortcut payload";
    fs::create_directories(folder);
    fs::create_directories(destination);
    fs::create_directories(other.parent_path());
    std::ofstream(other) << "another parent";
    std::ofstream(folder / "child.txt") << "folder payload";
    const std::vector<fs::path> originals{source, folder, other};
    Com<IDataObject> data{native::make_data_object(originals,
        DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, DROPEFFECT_NONE)};
    PIDLIST_ABSOLUTE pidl = nullptr;
    check(SUCCEEDED(SHParseDisplayName(destination.c_str(), nullptr, &pidl, 0, nullptr)),
          "parse external shortcut destination");
    Com<IShellFolder> parent;
    PCUITEMID_CHILD child = nullptr;
    const auto bound = SHBindToParent(pidl, IID_PPV_ARGS(&parent.value), &child);
    Com<IDropTarget> target;
    const auto created = SUCCEEDED(bound)
        ? parent->GetUIObjectOf(nullptr, 1, &child, IID_IDropTarget, nullptr,
                               reinterpret_cast<void **>(&target.value)) : bound;
    CoTaskMemFree(pidl);
    check(SUCCEEDED(created) && target.value, "get actual external Shell drop target");
    constexpr DWORD alt = 0x20; // MK_ALT in Shell drag-and-drop key states.
    Com<IShellFolder> desktop;
    Com<IDropTarget> desktop_target;
    check(SUCCEEDED(SHGetDesktopFolder(&desktop.value))
          && SUCCEEDED(desktop->CreateViewObject(nullptr, IID_IDropTarget,
                         reinterpret_cast<void **>(&desktop_target.value))),
          "get actual Desktop drop target without changing Desktop files");
    DWORD desktop_effect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    check(SUCCEEDED(desktop_target->DragEnter(data.value, MK_LBUTTON | alt, {}, &desktop_effect))
          && desktop_effect == DROPEFFECT_LINK, "Desktop accepts Alt shortcut feedback");
    desktop_target->DragLeave();
    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    check(SUCCEEDED(target->DragEnter(data.value, MK_LBUTTON | alt, {}, &effect))
          && effect == DROPEFFECT_LINK, "external Shell accepts Alt drag as a shortcut");
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    check(SUCCEEDED(target->DragOver(MK_LBUTTON | alt, {}, &effect))
          && effect == DROPEFFECT_LINK, "external Shell retains Alt shortcut feedback");
    effect = DROPEFFECT_LINK;
    check(SUCCEEDED(target->Drop(data.value, alt, {}, &effect))
          && effect == DROPEFFECT_LINK, "external Shell creates shortcuts on drop");
    std::vector<fs::path> targets;
    for (int attempt = 0; attempt < 200 && targets.size() != originals.size(); ++attempt) {
        targets.clear();
        for (const auto &entry : fs::directory_iterator(destination)) {
            if (entry.path().extension() != L".lnk") continue;
            Com<IShellLinkW> link;
            check(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                  IID_PPV_ARGS(&link.value))), "read external shortcut");
            Com<IPersistFile> persist;
            check(SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persist.value)))
                  && SUCCEEDED(persist->Load(entry.path().c_str(), STGM_READ)),
                  "load external shortcut file");
            wchar_t path[32768]{};
            check(SUCCEEDED(link->GetPath(path, 32768, nullptr, SLGP_RAWPATH)),
                  "read external shortcut target");
            targets.emplace_back(path);
        }
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        if (targets.size() != originals.size()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(targets.size() == originals.size(), "all external shortcuts were created");
    for (const auto &original : originals)
        check(std::count_if(targets.begin(), targets.end(), [&](const auto &target) {
                  return fs::equivalent(original, target);
              }) == 1, "each real shortcut points at its original file or folder");
    check(fs::exists(source) && fs::exists(folder / "child.txt") && fs::exists(other),
          "creating external shortcuts leaves original files intact");
}

void test_native_targets(const fs::path &recorder)
{
    Fixture f;
    const auto executable = f.root / L"記録 helper.exe";
    const auto com = f.root / L"record helper.com";
    fs::copy_file(recorder, executable);
    fs::copy_file(recorder, com);
    const auto bat = f.root / L"receive files.bat";
    const auto cmd = f.root / L"receive files.cmd";
    std::wstring script = L"@echo off\r\n\"" + executable.wstring() + L"\" %*\r\n";
    const int bytes = WideCharToMultiByte(932, 0, script.data(), static_cast<int>(script.size()), nullptr, 0, nullptr, nullptr);
    std::string encoded(bytes, '\0');
    WideCharToMultiByte(932, 0, script.data(), static_cast<int>(script.size()), encoded.data(), bytes, nullptr, nullptr);
    for (const auto &path : {bat, cmd}) std::ofstream(path, std::ios::binary) << encoded;
    const auto link = f.root / L"program shortcut.lnk";
    make_shortcut(link, executable);
    const auto source = f.root / L"日本語 file one.txt";
    const auto second = f.root / L"two & three.txt";
    const auto folder = f.root / L"日本語 folder";
    std::ofstream(source) << "first";
    std::ofstream(second) << "second";
    fs::create_directory(folder);
    const std::vector<fs::path> paths{source, second, folder};
    Com<IDataObject> data{native::make_data_object(paths,
        DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, 0)};
    check(data.value != nullptr, "production file data object");
    fs::path destination;
    bool reject = false;
    bool transfer_files = false;
    int ordinary_calls = 0;
    FileDropTargetOptions options;
    options.delegate_file_targets = true;
    options.allowed_effects = FileDragEffect::Copy | FileDragEffect::Move | FileDragEffect::Link;
    options.destination = [&](FileDropPoint) { return destination; };
    options.handler = [&](const FileDropEvent &event) {
        if (reject) return FileDragEffect::None;
        if (event.shell_file_target) return event.proposed_effect;
        if (event.phase != FileDropPhase::Leave) ++ordinary_calls;
        if (transfer_files && event.phase == FileDropPhase::Drop) {
            const auto result = shell_copy_or_move(
                std::vector<fs::path>(event.paths.begin(), event.paths.end()), event.destination,
                event.proposed_effect == FileDragEffect::Move ? ClipboardAction::Move : ClipboardAction::Copy,
                CollisionPolicy::Skip);
            check(result.failed == 0 && result.succeeded > 0, "folder transfer completed");
        }
        return event.proposed_effect;
    };
    Com<IDropTarget> target{native::make_drop_target(nullptr, std::move(options))};
    const auto all = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    for (const auto &path : {executable, com, bat, cmd, link}) {
        std::cout << "Checking native " << path.extension().string() << " recipient" << std::endl;
        destination = path;
        DWORD effect = all;
        check(SUCCEEDED(target->DragEnter(data.value, MK_LBUTTON, {}, &effect)) && effect, "program accepts native drop");
        check(!fs::exists(f.output), "hover never launches recipient");
        effect = all;
        target->DragOver(MK_LBUTTON, {}, &effect);
        check(effect != DROPEFFECT_NONE, "program hover stays accepted");
        effect = all;
        target->Drop(data.value, 0, {}, &effect);
        check(effect != DROPEFFECT_NONE, "program drop completed");
        f.wait_arguments(paths);
        check(fs::exists(source) && fs::exists(second) && fs::is_directory(folder), "program drops preserve sources");
    }
    check(ordinary_calls == 0, "file targets never become directory copy/move operations");

    // Leave, target changes, busy/rejected drops, and unsupported documents.
    destination = executable;
    DWORD effect = all;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    target->DragLeave();
    check(!fs::exists(f.output), "cancelled drag does not launch");
    effect = all;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    destination = bat;
    effect = all;
    target->DragOver(MK_LBUTTON, {}, &effect);
    check(effect != DROPEFFECT_NONE, "switch between file targets");
    reject = true;
    effect = all;
    target->Drop(data.value, 0, {}, &effect);
    check(effect == DROPEFFECT_NONE && !fs::exists(f.output), "handler rejection prevents launch");
    reject = false;
    const auto unsupported = f.root / L"unhandled.pbfiler-drop-unsupported";
    std::ofstream(unsupported) << "document";
    destination = unsupported;
    effect = all;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    check(effect == DROPEFFECT_NONE, "unsupported file rejected");
    effect = all;
    target->Drop(data.value, 0, {}, &effect);
    check(effect == DROPEFFECT_NONE && ordinary_calls == 0, "unsupported file never falls back to its parent");

    // A shortcut to a directory uses the Shell's real directory drop handler.
    const auto received = f.root / L"received folder";
    fs::create_directory(received);
    destination = f.root / L"folder shortcut.lnk";
    make_shortcut(destination, received);
    effect = all;
    target->DragEnter(data.value, MK_LBUTTON | MK_CONTROL, {}, &effect);
    check(effect == DROPEFFECT_COPY, "folder shortcut negotiates Ctrl copy");
    effect = all;
    target->Drop(data.value, MK_CONTROL, {}, &effect);
    check(effect == DROPEFFECT_COPY, "folder shortcut receives drop");
    for (int i = 0; i < 300 && !fs::exists(received / source.filename()); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(fs::exists(received / source.filename()) && fs::exists(source), "Shell copied into shortcut folder");

    // Ordinary folders retain native modifier negotiation and transfer jobs.
    destination = received;
    effect = all;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    check(effect == DROPEFFECT_MOVE, "same-volume folder defaults to move");
    effect = all;
    target->DragOver(MK_LBUTTON | MK_CONTROL, {}, &effect);
    check(effect == DROPEFFECT_COPY, "Ctrl requests folder copy");
    effect = all;
    target->DragOver(MK_LBUTTON | MK_SHIFT, {}, &effect);
    check(effect == DROPEFFECT_MOVE, "Shift requests folder move");
    target->DragLeave();
    destination = source;
    effect = all;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    check(effect == DROPEFFECT_NONE, "self drop rejected");
    target->DragLeave();
    destination = folder / L"child";
    fs::create_directory(destination);
    effect = all;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    check(effect == DROPEFFECT_NONE, "recursive directory drop rejected");
    target->DragLeave();
    const auto transfer = f.root / L"transfer.txt";
    std::ofstream(transfer) << "transfer payload";
    Com<IDataObject> transfer_data{native::make_data_object({transfer}, all, 0)};
    transfer_files = true;
    destination = f.root / L"copy destination";
    fs::create_directory(destination);
    effect = all;
    target->DragEnter(transfer_data.value, MK_LBUTTON | MK_CONTROL, {}, &effect);
    effect = all;
    target->Drop(transfer_data.value, MK_CONTROL, {}, &effect);
    check(effect == DROPEFFECT_COPY && fs::exists(transfer)
        && fs::exists(destination / transfer.filename()), "Ctrl folder drop copies the file");
    destination = f.root / L"move destination";
    fs::create_directory(destination);
    effect = all;
    target->DragEnter(transfer_data.value, MK_LBUTTON | MK_SHIFT, {}, &effect);
    effect = all;
    target->Drop(transfer_data.value, MK_SHIFT, {}, &effect);
    check(effect == DROPEFFECT_MOVE && !fs::exists(transfer)
        && fs::exists(destination / transfer.filename()), "Shift folder drop moves the file");
}
}

void test_tab_references()
{
    using namespace pbfiler::platform;
    Com<IDataObject> data{native::make_data_object({fs::path(L"C:\\Example")},
        DROPEFFECT_LINK, 0, true)};
    FORMATETC files{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    FORMATETC text{CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    check(FAILED(data->QueryGetData(&files)) && FAILED(data->QueryGetData(&text)),
        "tab reference must not expose transferable files or text to Explorer");
    Com<IEnumFORMATETC> formats;
    check(SUCCEEDED(data->EnumFormatEtc(DATADIR_GET, &formats.value)), "tab formats");
    FORMATETC format{}; ULONG fetched = 0;
    check(formats->Next(1, &format, &fetched) == S_OK && fetched == 1
        && format.cfFormat != CF_HDROP && format.cfFormat != CF_UNICODETEXT, "private tab format");
    bool entered = false, dropped = false;
    FileDropTargetOptions options;
    options.allowed_effects = FileDragEffect::Link;
    options.fallback_effect = FileDragEffect::Link;
    options.reject_recursive_drop = false;
    options.handler = [&](const FileDropEvent &event) {
        entered |= event.phase == FileDropPhase::Enter;
        dropped |= event.phase == FileDropPhase::Drop;
        check(event.paths.size() == 1 && event.paths[0] == fs::path(L"C:\\Example"), "private path decode");
        return FileDragEffect::Link;
    };
    Com<IDropTarget> target{native::make_drop_target(nullptr, std::move(options))};
    DWORD effect = DROPEFFECT_LINK;
    target->DragEnter(data.value, MK_LBUTTON, {}, &effect);
    check(effect == DROPEFFECT_LINK && entered, "tab bookmark target negotiation");
    effect = DROPEFFECT_LINK;
    target->Drop(data.value, 0, {}, &effect);
    check(effect == DROPEFFECT_LINK && dropped, "tab bookmark drop survives private format");
    Com<IDropSource> source{native::make_drop_source(nullptr)};
    check(source->QueryContinueDrag(TRUE, MK_LBUTTON) == DRAGDROP_S_CANCEL, "Esc cancels tab drag");
    check(source->QueryContinueDrag(FALSE, MK_LBUTTON) == S_OK, "tab drag continues while held");
    check(source->QueryContinueDrag(FALSE, 0) == DRAGDROP_S_DROP, "button release ends tab drag");

    HWND owner = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Tab drag fixture",
        WS_POPUP, 100, 100, 300, 200, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(owner != nullptr, "tab source owner fixture");
    RECT bounds{}; GetWindowRect(owner, &bounds);
    FileDropPoint pointer{bounds.left + 10, bounds.top + 10};
    bool outside = false;
    Com<IDropSource> tab_source{native::make_drop_source(owner, true,
        [&](bool value) { outside = value; }, [&]() { return std::optional{pointer}; })};
    check(tab_source->GiveFeedback(DROPEFFECT_NONE) == DRAGDROP_S_USEDEFAULTCURSORS
        && !outside, "inside rejection keeps standard cursor");
    pointer = {bounds.right + 10, bounds.top + 10};
    check(tab_source->GiveFeedback(DROPEFFECT_NONE) == S_OK && outside,
        "outside tab drag replaces the forbidden cursor with detach feedback");
    check(tab_source->GiveFeedback(DROPEFFECT_LINK) == S_OK && outside,
        "outside tab feedback remains detaching for external effects");
    check(tab_source->QueryContinueDrag(TRUE, MK_LBUTTON) == DRAGDROP_S_CANCEL,
        "outside Esc still cancels");
    pointer = {bounds.left + 10, bounds.top + 10};
    check(tab_source->GiveFeedback(DROPEFFECT_LINK) == DRAGDROP_S_USEDEFAULTCURSORS
        && !outside, "returning to the owner restores bookmark feedback");
    Com<IDropSource> files_source{native::make_drop_source(owner, false, {},
        [&]() { return std::optional{FileDropPoint{bounds.right + 10, bounds.bottom + 10}}; })};
    check(files_source->GiveFeedback(DROPEFFECT_NONE) == DRAGDROP_S_USEDEFAULTCURSORS,
        "ordinary file drags retain the forbidden cursor");
    DestroyWindow(owner);
}

int wmain(int argc, wchar_t **argv)
{
    if (argc == 2) {
        // BAT/CMD recipients can create console windows. Keep even those on an
        // unswitched desktop, including when CTest runs on a user's desktop.
        const std::wstring desktop_name = L"pbFilerDropTest" + std::to_wstring(GetCurrentProcessId());
        HDESK desktop = CreateDesktopW(desktop_name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!desktop) return 3;
        std::wstring command = L"\"" + std::wstring(argv[0]) + L"\" --isolated \"" + argv[1] + L"\"";
        STARTUPINFOW startup{sizeof(startup)};
        startup.lpDesktop = const_cast<wchar_t *>(desktop_name.c_str());
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION process{};
        DWORD result = 4;
        if (CreateProcessW(argv[0], command.data(), nullptr, nullptr, TRUE,
                CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
            if (WaitForSingleObject(process.hProcess, 40000) == WAIT_OBJECT_0)
                GetExitCodeProcess(process.hProcess, &result);
            else TerminateProcess(process.hProcess, result);
            CloseHandle(process.hThread); CloseHandle(process.hProcess);
        }
        CloseDesktop(desktop);
        return static_cast<int>(result);
    }
    if (argc != 3 || std::wstring(argv[1]) != L"--isolated" || FAILED(OleInitialize(nullptr))) return 2;
    int result = 0;
    try {
        test_native_targets(argv[2]);
        test_explorer_source();
        test_delayed_archive_source();
        test_external_shell_shortcuts();
        test_tab_references();
        std::cout << "Native file/folder drop targets passed without desktop input\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n'; result = 1;
    }
    OleUninitialize();
    return result;
}
