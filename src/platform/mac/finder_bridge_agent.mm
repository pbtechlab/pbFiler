#include "platform/mac/finder_bridge_internal.h"
#include "platform/mac/finder_bridge_policy.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace {
using namespace pbfiler::platform;
using namespace pbfiler::platform::finder_bridge;

template<typename T> class CF {
public:
    CF() = default;
    explicit CF(T value) : value_(value) {}
    CF(const CF &other) : value_(other.value_) { if (value_) CFRetain(value_); }
    CF(CF &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    CF &operator=(CF other) noexcept { std::swap(value_, other.value_); return *this; }
    ~CF() { if (value_) CFRelease(value_); }
    T get() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }
private:
    T value_ = nullptr;
};

CF<CFTypeRef> attribute(AXUIElementRef element, CFStringRef key)
{
    CFTypeRef value = nullptr;
    if (!element || AXUIElementCopyAttributeValue(element, key, &value) != kAXErrorSuccess) return {};
    return CF<CFTypeRef>(value);
}
NSString *text_attribute(AXUIElementRef element, CFStringRef key)
{
    const auto value = attribute(element, key);
    return value && CFGetTypeID(value.get()) == CFStringGetTypeID()
        ? [(__bridge NSString *)value.get() copy] : nil;
}
bool boolean_attribute(AXUIElementRef element, CFStringRef key)
{
    const auto value = attribute(element, key);
    return value && CFGetTypeID(value.get()) == CFBooleanGetTypeID()
        && CFBooleanGetValue(static_cast<CFBooleanRef>(value.get()));
}
CF<AXUIElementRef> element_attribute(AXUIElementRef element, CFStringRef key)
{
    auto value = attribute(element, key);
    if (!value || CFGetTypeID(value.get()) != AXUIElementGetTypeID()) return {};
    return CF<AXUIElementRef>(static_cast<AXUIElementRef>(CFRetain(value.get())));
}
std::vector<CF<AXUIElementRef>> children(AXUIElementRef element, CFStringRef key)
{
    const auto value = attribute(element, key);
    std::vector<CF<AXUIElementRef>> result;
    if (!value || CFGetTypeID(value.get()) != CFArrayGetTypeID()) return result;
    const auto array = static_cast<CFArrayRef>(value.get());
    for (CFIndex index = 0; index < std::min<CFIndex>(CFArrayGetCount(array), 128); ++index) {
        const auto item = CFArrayGetValueAtIndex(array, index);
        if (CFGetTypeID(item) == AXUIElementGetTypeID())
            result.emplace_back(static_cast<AXUIElementRef>(CFRetain(item)));
    }
    return result;
}
std::filesystem::path folder_for_window(AXUIElementRef window)
{
    auto folder = document_path(text_attribute(window, kAXDocumentAttribute));
    if (folder.empty()) {
        const auto url = attribute(window, kAXURLAttribute);
        if (url && CFGetTypeID(url.get()) == CFURLGetTypeID())
            folder = document_path([(__bridge NSURL *)url.get() absoluteString]);
        else folder = document_path(text_attribute(window, kAXURLAttribute));
    }
    return folder;
}
bool same(AXUIElementRef left, AXUIElementRef right)
{
    return left && right && CFEqual(left, right);
}

struct Tabs {
    unsigned count = 1;
    CF<AXUIElementRef> selected;
};
Tabs tabs_for_window(AXUIElementRef window)
{
    // Only visit window chrome. Never walk Finder's potentially enormous file
    // list or desktop icon tree just to discover a tab bar.
    std::vector<std::pair<CF<AXUIElementRef>, int>> queue;
    queue.emplace_back(CF<AXUIElementRef>(static_cast<AXUIElementRef>(CFRetain(window))), 0);
    for (std::size_t index = 0; index < queue.size() && index < 48; ++index) {
        const auto element = queue[index].first.get();
        const int depth = queue[index].second;
        NSString *role = text_attribute(element, kAXRoleAttribute);
        if ([role isEqualToString:(__bridge NSString *)kAXTabGroupRole]) {
            auto tabs = children(element, kAXTabsAttribute);
            if (tabs.empty()) tabs = children(element, kAXChildrenAttribute);
            Tabs result;
            result.count = static_cast<unsigned>(std::max<std::size_t>(1, tabs.size()));
            for (const auto &tab : tabs) {
                const auto selected = attribute(tab.get(), kAXValueAttribute);
                if (selected && CFGetTypeID(selected.get()) == CFBooleanGetTypeID()
                    && CFBooleanGetValue(static_cast<CFBooleanRef>(selected.get()))) result.selected = tab;
                else if (selected && CFGetTypeID(selected.get()) == CFNumberGetTypeID()) {
                    int value = 0;
                    if (CFNumberGetValue(static_cast<CFNumberRef>(selected.get()), kCFNumberIntType, &value)
                        && value != 0) result.selected = tab;
                }
            }
            return result;
        }
        if (depth >= 3 || [role isEqualToString:(__bridge NSString *)kAXScrollAreaRole]
            || [role isEqualToString:(__bridge NSString *)kAXTableRole]
            || [role isEqualToString:(__bridge NSString *)kAXOutlineRole]
            || [role isEqualToString:(__bridge NSString *)kAXListRole]
            || [role isEqualToString:(__bridge NSString *)kAXBrowserRole]) continue;
        for (const auto &child : children(element, kAXChildrenAttribute)) {
            if (queue.size() >= 48) break;
            queue.emplace_back(child, depth + 1);
        }
    }
    return {};
}
bool press_close(AXUIElementRef element)
{
    const auto close = element_attribute(element, kAXCloseButtonAttribute);
    if (close && AXUIElementPerformAction(close.get(), kAXPressAction) == kAXErrorSuccess) return true;
    return false;
}
struct Handle { std::uint64_t id; CF<AXUIElementRef> element; Window cached; };
struct AgentState {
    std::filesystem::path application, data;
    CF<AXUIElementRef> finder;
    CF<AXObserverRef> observer;
    std::vector<Handle> handles;
    Policy policy;
    pid_t pid = 0;
    std::uint64_t sequence = 0;
    std::uint64_t forced_focus = 0;
    std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
    dispatch_queue_t requests = dispatch_queue_create("com.pbtechlab.pbFiler.finder-open", DISPATCH_QUEUE_SERIAL);
    unsigned queued = 0;
    unsigned closing = 0;
    NSTimeInterval suppress_focus_until = 0;
    NSTimeInterval last_permission_prompt = 0;
    NSTimeInterval retry_attach_after = 0;
    unsigned ticks = 0;
    std::string error;
    bool enabled = false;
    bool was_active = false;
    void *context = nullptr;
    void detach()
    {
        if (observer) CFRunLoopRemoveSource(CFRunLoopGetMain(),
            AXObserverGetRunLoopSource(observer.get()), kCFRunLoopCommonModes);
        observer = {}; finder = {}; handles.clear(); policy.reset(); pid = 0; forced_focus = 0;
    }
    ~AgentState() { alive->store(false); detach(); }
};
}

@interface PBFilerFinderAgent : NSObject <NSApplicationDelegate> {
@public
    std::unique_ptr<AgentState> state;
    NSTimer *timer;
}
- (void)tick;
- (void)changed:(CFStringRef)notification;
- (void)completed:(pbfiler::platform::finder_bridge::Request)request opened:(BOOL)opened;
- (void)requestAccessibility:(NSNotification *)notification;
- (void)verifyClosed:(pbfiler::platform::finder_bridge::Request)request tabs:(unsigned)tabs attempt:(int)attempt;
@end

namespace {
void notification(AXObserverRef, AXUIElementRef, CFStringRef name, void *context)
{
    [(__bridge PBFilerFinderAgent *)context changed:name];
}
std::vector<Window> snapshots(AgentState &state, std::uint64_t force_read = 0)
{
    std::vector<Handle> handles;
    std::vector<Window> result;
    const auto focused = element_attribute(state.finder.get(), kAXFocusedWindowAttribute);
    for (const auto &element : children(state.finder.get(), kAXWindowsAttribute)) {
        auto found = std::find_if(state.handles.begin(), state.handles.end(),
            [&](const Handle &item) { return same(item.element.get(), element.get()); });
        const auto id = found == state.handles.end() ? ++state.sequence : found->id;
        if (found == state.handles.end() && state.observer) {
            for (const auto name : {kAXTitleChangedNotification, kAXValueChangedNotification,
                                   kAXLayoutChangedNotification, kAXUIElementDestroyedNotification})
                AXObserverAddNotification(state.observer.get(), element.get(), name, state.context);
        }
        // The callback context for window notifications is installed below by
        // the agent; application notifications plus bounded polling cover OS
        // versions that do not support document/title notifications.
        if (found != state.handles.end() && id != force_read
            && !same(focused.get(), element.get())) {
            handles.push_back(*found); result.push_back(found->cached); continue;
        }
        Window window;
        window.id = id;
        window.standard = [text_attribute(element.get(), kAXSubroleAttribute)
            isEqualToString:(__bridge NSString *)kAXStandardWindowSubrole];
        // Finder's Get Info/utility panels are not file-browser windows.
        // Require normal browser window chrome as well as a document URL.
        window.standard = window.standard
            && static_cast<bool>(element_attribute(element.get(), kAXMinimizeButtonAttribute))
            && static_cast<bool>(element_attribute(element.get(), kAXZoomButtonAttribute));
        window.minimized = boolean_attribute(element.get(), kAXMinimizedAttribute);
        window.has_sheet = boolean_attribute(element.get(), kAXModalAttribute);
        for (const auto &child : children(element.get(), kAXChildrenAttribute))
            if ([text_attribute(child.get(), kAXRoleAttribute)
                    isEqualToString:(__bridge NSString *)kAXSheetRole]) window.has_sheet = true;
        window.folder = window.standard ? folder_for_window(element.get()) : std::filesystem::path{};
        window.closeable = static_cast<bool>(element_attribute(element.get(), kAXCloseButtonAttribute));
        handles.push_back({id, element, window});
        result.push_back(std::move(window));
    }
    state.handles = std::move(handles);
    return result;
}

bool folder_open(const std::filesystem::path &application, const Request &request)
{
    @autoreleasepool {
        CFMessagePortRef port = CFMessagePortCreateRemote(kCFAllocatorDefault, (__bridge CFStringRef)port_name());
        if (port) CFRelease(port);
        if (!port) {
            const auto app = [NSURL fileURLWithPath:[NSString stringWithUTF8String:application.c_str()]];
            dispatch_async(dispatch_get_main_queue(), ^{
                NSWorkspaceOpenConfiguration *configuration = NSWorkspaceOpenConfiguration.configuration;
                configuration.activates = NO;
                configuration.arguments = @[@"--finder-bridge-request"];
                [NSWorkspace.sharedWorkspace openApplicationAtURL:app configuration:configuration completionHandler:nil];
            });
            for (int attempt = 0; attempt < 80; ++attempt) {
                [NSThread sleepForTimeInterval:0.1];
                port = CFMessagePortCreateRemote(kCFAllocatorDefault, (__bridge CFStringRef)port_name());
                if (port) { CFRelease(port); break; }
            }
            if (!port) return false;
        }
        NSString *folder = [NSString stringWithUTF8String:request.folder.c_str()];
        return folder && send_message(@{@"folder": folder}, 9.0);
    }
}
}

@implementation PBFilerFinderAgent
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)application { return NO; }
- (void)applicationWillTerminate:(NSNotification *)note
{
    [timer invalidate]; timer = nil;
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
    state.reset();
}
- (void)requestAccessibility:(NSNotification *)notification
{
    // Only an explicit settings-button action sends this notification. Never
    // prompt on launch, on every tick, or after a permission was denied.
    if (!state || AXIsProcessTrusted()
        || NSDate.date.timeIntervalSince1970 - state->last_permission_prompt < 30) return;
    state->last_permission_prompt = NSDate.date.timeIntervalSince1970;
    NSDictionary *options = @{(__bridge NSString *)kAXTrustedCheckOptionPrompt: @YES};
    AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)options);
}
- (void)changed:(CFStringRef)name
{
    if (!state || !state->finder) return;
    if (CFEqual(name, kAXFocusedWindowChangedNotification)) {
        if (state->queued || state->closing
            || NSDate.date.timeIntervalSince1970 < state->suppress_focus_until) return;
        const auto focused = element_attribute(state->finder.get(), kAXFocusedWindowAttribute);
        if (focused) for (const auto &handle : state->handles)
            if (same(focused.get(), handle.element.get())) state->forced_focus = handle.id;
    }
}
- (void)tick
{
    if (!state) return;
    auto &s = *state;
    const bool report = (++s.ticks % 8) == 1;
    @autoreleasepool {
        if (report) {
            NSURL *handler = [NSWorkspace.sharedWorkspace URLForApplicationToOpenContentType:UTTypeFolder];
            s.enabled = [handler.path.stringByStandardizingPath
                isEqualToString:[NSString stringWithUTF8String:s.application.lexically_normal().c_str()]];
        }
        if (!s.enabled || !AXIsProcessTrusted()) {
            if (s.finder) s.detach();
            if (report) write_status(s.data, s.enabled ? FinderBridgeState::AccessibilityRequired
                                                      : FinderBridgeState::Disabled);
            return;
        }
        NSRunningApplication *finder = [NSRunningApplication
            runningApplicationsWithBundleIdentifier:@"com.apple.finder"].firstObject;
        if (!finder) {
            if (s.finder) s.detach();
            if (report) write_status(s.data, FinderBridgeState::Starting);
            return;
        }
        if (s.pid != finder.processIdentifier) {
            if (NSDate.date.timeIntervalSince1970 < s.retry_attach_after) return;
            s.detach(); s.pid = finder.processIdentifier;
            s.finder = CF<AXUIElementRef>(AXUIElementCreateApplication(s.pid));
            AXUIElementSetMessagingTimeout(s.finder.get(), 0.15);
            AXObserverRef observer = nullptr;
            bool notifications_ready = false;
            if (AXObserverCreate(s.pid, notification, &observer) == kAXErrorSuccess) {
                s.observer = CF<AXObserverRef>(observer);
                AXObserverAddNotification(observer, s.finder.get(), kAXWindowCreatedNotification, (__bridge void *)self);
                notifications_ready = AXObserverAddNotification(observer, s.finder.get(),
                    kAXFocusedWindowChangedNotification, (__bridge void *)self) == kAXErrorSuccess;
                CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), kCFRunLoopCommonModes);
            }
            if (!notifications_ready) {
                write_status(s.data, FinderBridgeState::Error, "Finder accessibility window notifications are unavailable.");
                s.detach(); s.retry_attach_after = NSDate.date.timeIntervalSince1970 + 2.0;
                return;
            }
            s.policy.reset(snapshots(s));
            s.was_active = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == s.pid;
        }
        if (report) write_status(s.data, FinderBridgeState::Ready, s.error);
        // Idle with no remote AX enumeration while another application is in
        // use. Finder document changes are checked only while Finder is active.
        const bool active = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == s.pid;
        const bool activated = active && !s.was_active;
        s.was_active = active;
        if (!active) return;
        auto windows = snapshots(s);
        if (activated && !s.queued && !s.closing
            && NSDate.date.timeIntervalSince1970 >= s.suppress_focus_until) {
            const auto focused = element_attribute(s.finder.get(), kAXFocusedWindowAttribute);
            for (const auto &handle : s.handles)
                if (same(focused.get(), handle.element.get())) s.forced_focus = handle.id;
        }
        const auto requests = s.policy.observe(windows, true, std::exchange(s.forced_focus, 0));
        for (const auto &request : requests) {
            if (s.queued >= 32) { s.policy.complete(request, false); continue; }
            ++s.queued;
            const auto app = s.application;
            const auto alive = s.alive;
            __weak PBFilerFinderAgent *weak = self;
            dispatch_async(s.requests, ^{
                if (!alive->load()) return;
                const bool opened = folder_open(app, request);
                if (!alive->load()) return;
                dispatch_async(dispatch_get_main_queue(), ^{ [weak completed:request opened:opened]; });
            });
        }
    }
}
- (void)completed:(Request)request opened:(BOOL)opened
{
    if (!state) return;
    auto &s = *state;
    if (s.queued) --s.queued;
    // Refresh before authorizing a close: the user may have navigated, renamed
    // a file, opened a sheet, or closed the window while pbFiler was loading.
    s.policy.observe(snapshots(s, request.window), false);
    const auto close = s.policy.complete(request, opened);
    if (!close) {
        if (!opened) s.error = "pbFiler did not confirm opening the folder; Finder was left open.";
        dispatch_async(s.requests, ^{ send_message(@{@"activate": @NO}, 2.0); });
        return;
    }
    const auto handle = std::find_if(s.handles.begin(), s.handles.end(),
        [&](const auto &item) { return item.id == request.window; });
    const auto focused_window = element_attribute(s.finder.get(), kAXFocusedWindowAttribute);
    const auto focused_element = element_attribute(s.finder.get(), kAXFocusedUIElementAttribute);
    NSString *focused_role = focused_element ? text_attribute(focused_element.get(), kAXRoleAttribute) : nil;
    if (handle == s.handles.end() || folder_for_window(handle->element.get()) != request.folder
        || NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != s.pid
        || !focused_window || !same(focused_window.get(), handle->element.get())
        || [focused_role isEqualToString:(__bridge NSString *)kAXTextFieldRole]
        || [focused_role isEqualToString:(__bridge NSString *)kAXComboBoxRole]) {
        dispatch_async(s.requests, ^{ send_message(@{@"activate": @NO}, 2.0); });
        return;
    }
    const auto tabs = tabs_for_window(handle->element.get());
    bool closed = false;
    if (tabs.count > 1 && tabs.selected) closed = press_close(tabs.selected.get());
    if (!closed && NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == s.pid) {
            const auto focused = element_attribute(s.finder.get(), kAXFocusedWindowAttribute);
            const auto editing = element_attribute(s.finder.get(), kAXFocusedUIElementAttribute);
            NSString *role = editing ? text_attribute(editing.get(), kAXRoleAttribute) : nil;
            if (focused && same(focused.get(), handle->element.get())
                && ![role isEqualToString:(__bridge NSString *)kAXTextFieldRole]
                && ![role isEqualToString:(__bridge NSString *)kAXComboBoxRole]) {
                // Send Cmd+W to Finder's PID, never to the globally focused app.
                // This closes only the current tab, preserving sibling tabs.
                CF<CGEventRef> down(CGEventCreateKeyboardEvent(nullptr, 13, true));
                CF<CGEventRef> up(CGEventCreateKeyboardEvent(nullptr, 13, false));
                if (down && up) {
                    CGEventSetFlags(down.get(), kCGEventFlagMaskCommand);
                    CGEventSetFlags(up.get(), kCGEventFlagMaskCommand);
                    const UniChar key = 'w';
                    CGEventKeyboardSetUnicodeString(down.get(), 1, &key);
                    CGEventKeyboardSetUnicodeString(up.get(), 1, &key);
                    CGEventPostToPid(s.pid, down.get()); CGEventPostToPid(s.pid, up.get());
                    closed = true;
                }
            }
    }
    if (closed) {
        s.error.clear();
        s.policy.suppress_until_focus(request.window);
        s.suppress_focus_until = NSDate.date.timeIntervalSince1970 + 1.0;
        ++s.closing;
        [self verifyClosed:request tabs:tabs.count attempt:0];
    } else {
        s.error = "Folder opened in pbFiler; Finder could not safely close the corresponding tab.";
        dispatch_async(s.requests, ^{ send_message(@{@"activate": @NO}, 2.0); });
    }
}
- (void)verifyClosed:(Request)request tabs:(unsigned)originalTabs attempt:(int)attempt
{
    __weak PBFilerFinderAgent *weak = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        PBFilerFinderAgent *agent = weak;
        if (!agent || !agent->state) return;
        auto &s = *agent->state;
        s.policy.observe(snapshots(s, request.window), false);
        const auto found = std::find_if(s.handles.begin(), s.handles.end(),
            [&](const auto &item) { return item.id == request.window; });
        const bool closed = found == s.handles.end()
            || folder_for_window(found->element.get()).empty()
            || (originalTabs > 1 && tabs_for_window(found->element.get()).count < originalTabs);
        if (closed) {
            if (s.closing) --s.closing;
            s.suppress_focus_until = NSDate.date.timeIntervalSince1970 + 1.0;
            dispatch_async(s.requests, ^{ send_message(@{@"activate": @YES}, 2.0); });
        } else if (attempt < 9) {
            [agent verifyClosed:request tabs:originalTabs attempt:attempt + 1];
        } else {
            if (s.closing) --s.closing;
            s.policy.resume(request.window);
            s.error = "Finder did not acknowledge closing the corresponding folder tab.";
            dispatch_async(s.requests, ^{ send_message(@{@"activate": @NO}, 2.0); });
        }
    });
}
@end

namespace pbfiler::platform {
int run_finder_bridge_agent(const std::filesystem::path &application, const std::filesystem::path &data)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        __attribute__((objc_precise_lifetime)) PBFilerFinderAgent *agent = [PBFilerFinderAgent new];
        agent->state = std::make_unique<AgentState>();
        agent->state->application = application;
        agent->state->data = data;
        agent->state->context = (__bridge void *)agent;
        NSApp.delegate = agent;
        [NSDistributedNotificationCenter.defaultCenter addObserver:agent
            selector:@selector(requestAccessibility:)
            name:@"com.pbtechlab.pbFiler.finderbridge.request-accessibility" object:nil];
        __weak PBFilerFinderAgent *weak = agent;
        agent->timer = [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *) { [weak tick]; }];
        [agent tick];
        [NSApp run];
        return 0;
    }
}
}
