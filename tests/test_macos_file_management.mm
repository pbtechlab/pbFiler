#include "core/path.h"
#include "core/scan_worker.h"
#include "ops/search_engine.h"
#include "ops/file_ops.h"
#include "ops/grep_engine.h"
#include "platform/platform_actions.h"
#include "platform/mac/default_filer.h"
#include "platform/mac/launch_arguments.h"
#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <mutex>
#include <iostream>
#include <set>
#include <stdexcept>
#include <thread>

@interface PBFilerAssociationWorkspace : NSWorkspace
@property(nonatomic, strong) NSURL *handler;
@property(nonatomic, strong) NSURL *finder;
@property(nonatomic) bool reject;
@property(nonatomic) bool ignoreChange;
@property(nonatomic) int changes;
@end
@implementation PBFilerAssociationWorkspace
- (NSURL *)URLForApplicationToOpenContentType:(UTType *)type { return self.handler; }
- (NSURL *)URLForApplicationWithBundleIdentifier:(NSString *)identifier { return self.finder; }
- (void)setDefaultApplicationAtURL:(NSURL *)url toOpenContentType:(UTType *)type
    completionHandler:(void (^)(NSError *))completion
{
    ++self.changes;
    if (self.reject) completion([NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil]);
    else {
        if (!self.ignoreChange) self.handler = url;
        completion(nil);
    }
}
@end

namespace {
using namespace pbfiler;
using namespace pbfiler::platform;
void check(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
void pump_until(const std::function<bool()> &done)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!done() && std::chrono::steady_clock::now() < end)
        [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode
            beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    check(done(), "asynchronous operation timed out");
}
NSURL *url(const std::filesystem::path &p) { return [NSURL fileURLWithPath:[NSString stringWithUTF8String:p.c_str()]]; }
void write(const std::filesystem::path &p, const std::string &s) { std::ofstream(p) << s; }
std::string read(const std::filesystem::path &p) { std::ifstream f(p); return {std::istreambuf_iterator<char>(f), {}}; }

void test_associations(const std::filesystem::path &root)
{
    const auto app = root / "test.app";
    std::filesystem::create_directories(app / "Contents");
    NSDictionary *plist = @{ @"CFBundleIdentifier": @"com.pbtechlab.pbFiler.tests", @"CFBundlePackageType": @"APPL" };
    [plist writeToURL:url(app / "Contents/Info.plist") atomically:YES];
    NSBundle *bundle = [NSBundle bundleWithURL:url(app)];
    check(bundle != nil, "test app bundle could not be read");
    check(is_file_package(app) && !is_file_package(root), "app bundle was not distinguished from a folder");
    PBFilerAssociationWorkspace *workspace = [PBFilerAssociationWorkspace new];
    workspace.finder = [NSURL fileURLWithPath:@"/System/Library/CoreServices/Finder.app"];
    const auto old_app = root / "previous.app";
    std::filesystem::create_directory(old_app);
    workspace.handler = url(old_app);
    NSString *suite = [@"com.pbtechlab.pbFiler.tests." stringByAppendingString:NSUUID.UUID.UUIDString];
    NSUserDefaults *defaults = [[NSUserDefaults alloc] initWithSuiteName:suite];
    NSString *viewer_domain = [suite stringByAppendingString:@".viewer"];
    [defaults setPersistentDomain:@{@"NSFileViewer": @"com.example.previous", @"UnrelatedPreference": @42}
                         forName:viewer_domain];
    const auto change = [&](bool enable, bool expected) {
        bool finished = false, result = !expected;
        std::string error;
        default_filer::set_default(enable, bundle, workspace, defaults, [&](bool ok, std::string message) {
            result = ok; error = std::move(message); finished = true;
        }, viewer_domain);
        pump_until([&] { return finished; });
        check(result == expected, "folder association result was incorrect");
        check(expected == error.empty(), "folder association error was not reported");
    };
    change(true, true);
    check([[defaults persistentDomainForName:viewer_domain][@"NSFileViewer"] isEqual:bundle.bundleIdentifier],
          "default registration did not update the file viewer preference");
    check(default_filer::is_default(bundle, workspace, defaults, viewer_domain), "default handler query did not reflect the selected app");
    change(false, true);
    check([workspace.handler isEqual:url(old_app)], "unsetting did not restore the previous folder application");
    check([[defaults persistentDomainForName:viewer_domain][@"NSFileViewer"] isEqual:@"com.example.previous"],
          "unsetting did not restore the previous file viewer");
    check([[defaults persistentDomainForName:viewer_domain][@"UnrelatedPreference"] isEqual:@42],
          "file viewer change overwrote unrelated global preferences");
    workspace.reject = true;
    change(true, false);
    check([workspace.handler isEqual:url(old_app)], "consent rejection changed the previous handler");
    workspace.reject = false;
    workspace.ignoreChange = true;
    change(true, false);
    check(!default_filer::is_default(bundle, workspace), "unapplied association was reported as successful");
    workspace.ignoreChange = false;
    change(true, true);
    workspace.handler = workspace.finder;
    [defaults setPersistentDomain:@{@"NSFileViewer": @"com.example.later", @"UnrelatedPreference": @42}
                         forName:viewer_domain];
    const int changes = workspace.changes;
    change(false, true);
    check(workspace.changes == changes, "unsetting overwrote a later user choice");
    check([[defaults persistentDomainForName:viewer_domain][@"NSFileViewer"] isEqual:@"com.example.later"],
          "unsetting overwrote the user's later file-viewer choice");
    workspace.handler = url(old_app);
    change(true, true);
    std::filesystem::remove(old_app);
    change(false, true);
    check([workspace.handler isEqual:workspace.finder], "missing previous application did not fall back to Finder");
    [defaults removePersistentDomainForName:suite];
    [defaults removePersistentDomainForName:viewer_domain];
}

void test_hidden_items(const std::filesystem::path &root)
{
    const auto directory = root / "hidden-items";
    std::filesystem::create_directory(directory);
    write(directory / "visible.txt", "needle");
    write(directory / ".dot.txt", "needle");
    write(directory / "flagged.txt", "needle");
    write(directory / "finder.txt", "needle");
    std::filesystem::create_directory(directory / ".dot-folder");
    std::filesystem::create_directory(directory / "flagged-folder");
    write(directory / "flagged-folder/inside.txt", "needle");
    check(::chflags((directory / "flagged.txt").c_str(), UF_HIDDEN) == 0, "hidden file fixture failed");
    check(::chflags((directory / "flagged-folder").c_str(), UF_HIDDEN) == 0, "hidden folder fixture failed");
    unsigned char info[32]{}; info[8] = 0x40;
    check(::setxattr((directory / "finder.txt").c_str(), "com.apple.FinderInfo", info, sizeof(info), 0, 0) == 0,
          "Finder invisible fixture failed");
    check(path::is_hidden(directory / ".dot-folder"), "dot folder was not hidden");
    check(path::is_hidden(directory / "flagged-folder"), "UF_HIDDEN folder was not hidden");
    std::error_code error;
    const auto entry = read_file_entry(directory / "finder.txt", error);
    check(entry && entry->hidden, "Finder invisibility was not reflected in file metadata");
    ScanWorker scanner;
    const auto scan = [&](bool include_hidden) {
        std::set<std::string> names;
        std::atomic_bool done = false;
        ScanOptions options; options.include_hidden = include_hidden;
        scanner.scan(directory, options, [&](auto, auto batch) { for (const auto &e : batch) names.insert(e.name); },
            [&](auto, auto message) { error = message.empty() ? std::error_code{} : std::make_error_code(std::errc::io_error); done = true; });
        pump_until([&] { return done.load(); });
        check(!error, "hidden-item scan failed");
        return names;
    };
    check(scan(false) == std::set<std::string>{"visible.txt"}, "scanner included hidden files/folders");
    check(scan(true).size() == 6, "show-hidden scan lost entries");
    const auto denied = directory / ".denied";
    std::filesystem::create_directory(denied);
    std::filesystem::permissions(denied, std::filesystem::perms::none);
    if (::geteuid() != 0) {
        std::atomic_bool finished = false;
        std::string scan_error;
        scanner.scan(denied, {}, {}, [&](auto, auto message) {
            scan_error = std::move(message);
            finished = true;
        });
        pump_until([&] { return finished.load(); });
        check(!scan_error.empty(), "unreadable folder was reported as empty");
    }
    std::filesystem::permissions(denied, std::filesystem::perms::owner_all);
    SearchEngine search;
    SearchRequest request; request.root = directory; request.name_filter = "*.txt";
    std::set<std::string> found;
    std::mutex found_mutex;
    std::atomic_bool searched = false;
    search.start(request, [&](auto, auto batch) { std::lock_guard lock(found_mutex); for (const auto &e : batch) found.insert(e.name); },
        [&](auto, auto) { searched = true; });
    pump_until([&] { return searched.load(); });
    check(found == std::set<std::string>{"visible.txt"}, "search recursed into or returned hidden native items");
    GrepEngine grep;
    GrepRequest grep_request; grep_request.root = directory; grep_request.pattern = "needle";
    std::set<std::string> grepped;
    std::mutex grep_mutex;
    std::atomic_bool grep_done = false;
    grep.start(grep_request, [&](auto, auto batch) { std::lock_guard lock(grep_mutex); for (const auto &match : batch) grepped.insert(path::to_utf8(match.path.filename())); },
        [&](auto, auto) { grep_done = true; });
    pump_until([&] { return grep_done.load(); });
    check(grepped == std::set<std::string>{"visible.txt"}, "grep included native hidden files/folders");
}

void test_transfers(const std::filesystem::path &root)
{
    const auto source = root / "source", destination = root / "destination";
    std::filesystem::create_directory(source); std::filesystem::create_directory(destination);
    const auto file = source / "日本語.txt", target = destination / file.filename();
    write(file, "new"); write(target, "old");
    OperationControl control;
    int prompts = 0;
    control.resolve_collision = [&](const auto &from, const auto &to) {
        check(from == file && to == target, "collision prompt lost its paths");
        ++prompts; return std::optional{CollisionPolicy::Skip};
    };
    auto result = shell_copy_or_move({file}, destination, ClipboardAction::Copy, CollisionPolicy::Ask, control);
    check(prompts == 1 && result.skipped == 1 && read(target) == "old", "Ask/Skip overwrote the destination");
    control.resolve_collision = [](const auto &, const auto &) { return std::optional{CollisionPolicy::Replace}; };
    result = shell_copy_or_move({file}, destination, ClipboardAction::Copy, CollisionPolicy::Ask, control);
    check(result.succeeded == 1 && read(target) == "new", "Ask/Replace did not copy the new file");
    control.resolve_collision = [](const auto &, const auto &) { return std::optional{CollisionPolicy::KeepBoth}; };
    result = shell_copy_or_move({file}, destination, ClipboardAction::Copy, CollisionPolicy::Ask, control);
    check(result.succeeded == 1 && std::distance(std::filesystem::directory_iterator(destination), {}) == 2,
          "Ask/KeepBoth lost an existing file");
    control.resolve_collision = [](const auto &, const auto &) { return std::optional<CollisionPolicy>{}; };
    result = shell_copy_or_move({file}, destination, ClipboardAction::Move, CollisionPolicy::Ask, control);
    check(result.cancelled && std::filesystem::exists(file), "Ask/Cancel moved the source");
    control.resolve_collision = [](const auto &, const auto &) { return std::optional{CollisionPolicy::Replace}; };
    std::filesystem::remove(file);
    write(target, "keep original");
    result = shell_copy_or_move({file}, destination, ClipboardAction::Copy, CollisionPolicy::Ask, control);
    check(result.failed == 1 && read(target) == "keep original", "failed replacement destroyed the original destination");
    for (const auto &e : std::filesystem::directory_iterator(destination))
        check(!e.path().filename().string().starts_with(".pbfiler-replace-"), "replacement backup was left behind");
    write(file, "same-folder");
    result = shell_copy_or_move({file}, source, ClipboardAction::Copy, CollisionPolicy::Ask);
    check(result.succeeded == 1 && read(file) == "same-folder", "same-folder paste did not create a duplicate");
}

void test_copy_cancellation(const std::filesystem::path &root)
{
    const auto source = root / "cancelled-copy.dat", destination = root / "cancelled-copy";
    std::filesystem::create_directory(destination);
    write(source, "source");
    std::stop_source stop;
    stop.request_stop();
    OperationControl control;
    control.stop = stop.get_token();
    const auto result = shell_copy_or_move({source}, destination, ClipboardAction::Copy, CollisionPolicy::Replace, control);
    check(result.cancelled && result.succeeded == 0
          && !std::filesystem::exists(destination / source.filename())
          && std::filesystem::exists(source),
          "a pre-cancelled OS file operation changed the filesystem");
}

void test_default_collision_policy(const std::filesystem::path &root)
{
    const auto source = root / "prompt-source", destination = root / "prompt-destination";
    std::filesystem::create_directory(source); std::filesystem::create_directory(destination);
    write(source / "same.txt", "new"); write(destination / "same.txt", "old");
    OperationControl control; control.native_progress = true;
    const auto result = shell_copy_or_move({source / "same.txt"}, destination,
        ClipboardAction::Copy, CollisionPolicy::Ask, control);
    check(result.succeeded == 1 && read(destination / "same.txt") == "old"
          && std::distance(std::filesystem::directory_iterator(destination), {}) == 2,
          "unattended OS copy did not preserve both colliding files");
}

void test_launch_arguments(const std::filesystem::path &root)
{
    const auto parsed = split_launch_arguments("'two words' \"\" plain\\ word '$(touch nope)' 日本語");
    check(parsed && *parsed == std::vector<std::string>{"two words", "", "plain word", "$(touch nope)", "日本語"},
          "launch arguments lost quoting or empty/unicode arguments");
    check(!split_launch_arguments("'unclosed") && !split_launch_arguments("trailing\\"), "malformed arguments accepted");
    const auto executable = root / "argument recorder.sh", output = root / "arguments.txt";
    write(executable, "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$1\"\n");
    ::chmod(executable.c_str(), 0700);
    std::string error;
    const auto args = "'" + output.string() + "' 'two words' '' '$(touch nope)' 日本語";
    check(launch_item(executable, args, false, error), "executable launch with arguments failed");
    pump_until([&] { return std::filesystem::exists(output) && read(output).find("日本語") != std::string::npos; });
    check(read(output) == output.string() + "\ntwo words\n\n$(touch nope)\n日本語\n", "launch evaluated shell syntax or changed arguments");
}

NSPasteboard *isolated_pasteboard = nil;
NSPasteboard *test_pasteboard(id, SEL) { return isolated_pasteboard; }
void test_clipboard_and_file_ops(const std::filesystem::path &root)
{
    isolated_pasteboard = [NSPasteboard pasteboardWithUniqueName];
    Method method = class_getClassMethod(NSPasteboard.class, @selector(generalPasteboard));
    const auto previous = method_setImplementation(method, reinterpret_cast<IMP>(test_pasteboard));
    try {
        std::filesystem::path folder, file, renamed;
        std::string error;
        check(FileOps::create_folder(root, "作成フォルダー", folder, error), "new folder creation failed");
        check(FileOps::create_text_file(folder, "新規.txt", file, error), "new text file creation failed");
        write(file, "contents");
        check(FileOps::rename(file, "名前変更.txt", renamed, error) && read(renamed) == "contents",
              "single-file Unicode rename failed");
        const auto destination = root / "clipboard-target";
        std::filesystem::create_directory(destination);
        check(set_file_clipboard({renamed}, ClipboardAction::Copy, error), "copy clipboard write failed");
        ClipboardAction action;
        const auto clipboard_copy = get_file_clipboard(action, error);
        check(clipboard_copy.size() == 1 && path::equivalent_lexical(clipboard_copy[0], renamed)
              && std::filesystem::equivalent(clipboard_copy[0], renamed) && action == ClipboardAction::Copy,
              "copy clipboard paths/action did not round-trip");
        auto result = FileOps::paste(destination, CollisionPolicy::KeepBoth);
        check(result.succeeded == 1 && std::filesystem::exists(renamed), "copy/paste removed its source or failed");
        check(set_file_clipboard({renamed}, ClipboardAction::Move, error), "cut clipboard write failed");
        const auto clipboard_cut = get_file_clipboard(action, error);
        check(clipboard_cut.size() == 1 && path::equivalent_lexical(clipboard_cut[0], renamed)
              && action == ClipboardAction::Move, "cut clipboard paths/action did not round-trip");
        result = FileOps::paste(destination, CollisionPolicy::KeepBoth);
        check(result.succeeded == 1 && !std::filesystem::exists(renamed), "cut/paste did not move the source");
        check(set_file_clipboard({folder, destination}, ClipboardAction::Copy, error), "multi-folder clipboard write failed");
        const auto folders = get_file_clipboard(action, error);
        check(folders.size() == 2 && path::equivalent_lexical(folders[0], folder)
              && path::equivalent_lexical(folders[1], destination), "multi-folder clipboard lost a path");
        [isolated_pasteboard clearContents];
        [isolated_pasteboard setString:@"unrelated clipboard text" forType:NSPasteboardTypeString];
        check(get_file_clipboard(action, error).empty() && action == ClipboardAction::Copy,
              "unrelated clipboard data retained cut paths or mode");
    } catch (...) { method_setImplementation(method, previous); [isolated_pasteboard releaseGlobally]; throw; }
    method_setImplementation(method, previous);
    [isolated_pasteboard releaseGlobally];
    isolated_pasteboard = nil;
}

void test_trash(const std::filesystem::path &root)
{
    const auto file = root / ("pbfiler-trash-fixture-" + std::string(NSUUID.UUID.UUIDString.UTF8String) + ".txt");
    write(file, "recover this fixture");
    std::filesystem::path trashed_fixture;
    OperationControl control;
    control.trashed = [&](const auto &original, const auto &stored) {
        if (original == file) trashed_fixture = stored;
    };
    const auto result = FileOps::trash({file}, control);
    const bool removed = !std::filesystem::exists(file);
    bool restored = false;
    if (!trashed_fixture.empty()) {
        NSError *error = nil;
        restored = [NSFileManager.defaultManager moveItemAtURL:url(trashed_fixture) toURL:url(file) error:&error];
    }
    check(result.succeeded == 1 && removed && restored && read(file) == "recover this fixture",
          "native Trash operation or fixture restoration failed");
}

int selected_index = -1;
BOOL popup(NSMenu *menu, SEL, NSMenuItem *, NSPoint, NSView *)
{
    check(menu.numberOfItems == 3 && [menu itemAtIndex:1].separatorItem, "native menu lost its structure");
    if (selected_index >= 0) {
        NSMenuItem *item = [menu itemAtIndex:selected_index];
        if (item.enabled) [NSApp sendAction:item.action to:item.target from:item];
    }
    return YES;
}
void test_context_menu()
{
    Method method = class_getInstanceMethod(NSMenu.class, @selector(popUpMenuPositioningItem:atLocation:inView:));
    const auto previous = method_setImplementation(method, reinterpret_cast<IMP>(popup));
    try {
        const std::vector<PopupMenuItem> items{{11, "Open"}, {0, {}, true, true}, {22, "Disabled", false}};
        selected_index = 0; check(show_popup_menu(nullptr, items) == 11, "native menu did not dispatch selection");
        selected_index = 2; check(show_popup_menu(nullptr, items) == -1, "native menu dispatched disabled action");
        selected_index = -1; check(show_popup_menu(nullptr, items) == -1, "menu cancellation dispatched an action");
    } catch (...) { method_setImplementation(method, previous); throw; }
    method_setImplementation(method, previous);
}
}

int main()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        const auto root = std::filesystem::temp_directory_path() / ("pbfiler-parity-" + std::to_string(getpid()));
        std::filesystem::create_directories(root);
        try {
            test_associations(root);
            test_hidden_items(root);
            test_transfers(root);
            test_copy_cancellation(root);
            test_default_collision_policy(root);
            test_launch_arguments(root);
            test_context_menu();
            test_clipboard_and_file_ops(root);
            test_trash(root);
            std::filesystem::remove_all(root);
            std::cout << "macOS folder associations, hidden items, transfers, launch arguments, and context menus passed\n";
            return 0;
        } catch (const std::exception &e) {
            std::filesystem::remove_all(root);
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
}
