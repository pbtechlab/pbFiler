#include "platform/mac/finder_bridge_internal.h"

#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <signal.h>
#include <unistd.h>
#include <vector>

namespace pbfiler::platform {
namespace {
NSString *const agent_label = @"com.pbtechlab.pbFiler.finder-bridge";
NSString *string(const std::filesystem::path &path)
{
    return [[NSString alloc] initWithBytes:path.native().data() length:path.native().size()
                                encoding:NSUTF8StringEncoding];
}
NSData *reply_data(bool accepted)
{
    const unsigned char value = accepted ? 1 : 0;
    return [NSData dataWithBytes:&value length:1];
}
struct Reply {
    std::mutex mutex;
    std::condition_variable ready;
    bool finished = false;
    bool accepted = false;
    void complete(bool result)
    {
        { std::lock_guard lock(mutex); if (finished) return; finished = true; accepted = result; }
        ready.notify_all();
    }
};
struct ServerState {
    std::mutex mutex;
    bool alive = true;
    FinderOpenHandler handler;
    std::function<void(bool)> activate;
    std::vector<std::weak_ptr<Reply>> pending;
};
const void *retain_server(const void *info)
{
    return new std::shared_ptr<ServerState>(*static_cast<const std::shared_ptr<ServerState> *>(info));
}
void release_server(const void *info)
{
    delete static_cast<const std::shared_ptr<ServerState> *>(info);
}
CFDataRef receive(CFMessagePortRef, SInt32, CFDataRef bytes, void *info)
{
    @autoreleasepool {
        const auto state = *static_cast<std::shared_ptr<ServerState> *>(info);
        const auto fail = [] { return CFBridgingRetain(reply_data(false)); };
        if (!bytes || CFDataGetLength(bytes) > 65536) return static_cast<CFDataRef>(fail());
        id message = [NSJSONSerialization JSONObjectWithData:(__bridge NSData *)bytes options:0 error:nil];
        if (![message isKindOfClass:NSDictionary.class]) return static_cast<CFDataRef>(fail());
        FinderOpenHandler handler;
        std::function<void(bool)> activate;
        const auto reply = std::make_shared<Reply>();
        {
            std::lock_guard lock(state->mutex);
            if (!state->alive) return static_cast<CFDataRef>(fail());
            handler = state->handler;
            activate = state->activate;
            std::erase_if(state->pending, [](const auto &item) { return item.expired(); });
            if (state->pending.size() >= 64) return static_cast<CFDataRef>(fail());
            state->pending.push_back(reply);
        }
        try {
            if (message[@"activate"] != nil) {
                if (![message[@"activate"] isKindOfClass:NSNumber.class]) return static_cast<CFDataRef>(fail());
                if (activate) activate([message[@"activate"] boolValue]);
                return static_cast<CFDataRef>(CFBridgingRetain(reply_data(true)));
            }
            NSString *folder = message[@"folder"];
            if (![folder isKindOfClass:NSString.class] || !folder.length || !handler)
                return static_cast<CFDataRef>(fail());
            const char *text = folder.UTF8String;
            if (!text || static_cast<std::size_t>([folder lengthOfBytesUsingEncoding:NSUTF8StringEncoding])
                    != std::char_traits<char>::length(text)) return static_cast<CFDataRef>(fail());
            std::filesystem::path path(text);
            if (!path.is_absolute()) return static_cast<CFDataRef>(fail());
            handler(path.lexically_normal(), [reply](bool ok) { reply->complete(ok); });
        } catch (...) { reply->complete(false); }
        std::unique_lock lock(reply->mutex);
        reply->ready.wait_for(lock, std::chrono::seconds(8), [&] { return reply->finished; });
        return static_cast<CFDataRef>(CFBridgingRetain(reply_data(reply->finished && reply->accepted)));
    }
}

bool run_launchctl(NSArray<NSString *> *arguments, std::string *error = nullptr)
{
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/launchctl"];
    task.arguments = arguments;
    NSPipe *pipe = [NSPipe pipe]; task.standardOutput = pipe; task.standardError = pipe;
    NSError *failure = nil;
    if (![task launchAndReturnError:&failure]) {
        if (error) *error = failure.localizedDescription.UTF8String ?: "Cannot start launchctl";
        return false;
    }
    NSData *output = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if (task.terminationStatus == 0) return true;
    if (error) {
        NSString *text = [[NSString alloc] initWithData:output encoding:NSUTF8StringEncoding];
        *error = text.UTF8String ?: "Cannot update Finder integration service";
        if (error->size() > 1024) error->resize(1024);
    }
    return false;
}
}

namespace finder_bridge {
NSString *port_name()
{
    return [NSString stringWithFormat:@"com.pbtechlab.pbFiler.open-folder.%u", getuid()];
}

bool send_message(NSDictionary *message, double timeout, NSString *endpoint)
{
    CFMessagePortRef port = CFMessagePortCreateRemote(kCFAllocatorDefault,
        (__bridge CFStringRef)(endpoint ?: port_name()));
    if (!port) return false;
    NSData *data = [NSJSONSerialization dataWithJSONObject:message options:0 error:nil];
    CFDataRef response = nullptr;
    const auto status = CFMessagePortSendRequest(port, 1, (__bridge CFDataRef)data,
        1.0, timeout, kCFRunLoopDefaultMode, &response);
    CFRelease(port);
    const bool accepted = status == kCFMessagePortSuccess && response
        && CFDataGetLength(response) == 1 && CFDataGetBytePtr(response)[0] == 1;
    if (response) CFRelease(response);
    return accepted;
}

std::filesystem::path document_path(NSString *document)
{
    if (![document isKindOfClass:NSString.class] || !document.length) return {};
    NSURL *url = [NSURL URLWithString:document];
    // Trash, Recents, searches, and other Finder-only virtual locations stay
    // in Finder. Do not convert arbitrary URLs into filesystem paths.
    if (!url.fileURL || (url.host.length && ![url.host isEqualToString:@"localhost"])) return {};
    NSString *path = url.path;
    if (!path.isAbsolutePath || !path.UTF8String) return {};
    return std::filesystem::path(path.UTF8String).lexically_normal();
}

void write_status(const std::filesystem::path &data, FinderBridgeState state, std::string error)
{
    NSString *directory = string(data);
    if (!directory) return;
    [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
        attributes:@{NSFilePosixPermissions: @0700} error:nil];
    NSDictionary *status = @{@"state": @(static_cast<int>(state)), @"pid": @(getpid()),
        @"updated": @(NSDate.date.timeIntervalSince1970),
        @"error": [[NSString alloc] initWithBytes:error.data() length:error.size()
                                         encoding:NSUTF8StringEncoding] ?: @""};
    NSData *bytes = [NSJSONSerialization dataWithJSONObject:status options:0 error:nil];
    [bytes writeToFile:[directory stringByAppendingPathComponent:@"finder-bridge-status.json"]
              options:NSDataWritingAtomic error:nil];
}
}

struct FinderOpenServer::Impl {
    std::shared_ptr<ServerState> state = std::make_shared<ServerState>();
    CFMessagePortRef port = nullptr;
    dispatch_queue_t queue;
    std::string endpoint;
    Impl(FinderOpenHandler handler, std::function<void(bool)> activate, const std::string &endpoint)
        : endpoint(endpoint)
    {
        state->handler = std::move(handler); state->activate = std::move(activate);
        start();
    }
    void start()
    {
        if (port) return;
        CFMessagePortContext context{0, &state, retain_server, release_server, nullptr};
        Boolean free_info = false;
        port = CFMessagePortCreateLocal(kCFAllocatorDefault,
            (__bridge CFStringRef)(endpoint.empty() ? finder_bridge::port_name()
                : [NSString stringWithUTF8String:endpoint.c_str()]), receive, &context, &free_info);
        if (!port || free_info) { if (port) CFRelease(port); port = nullptr; return; }
        queue = dispatch_queue_create("com.pbtechlab.pbFiler.folder-requests", DISPATCH_QUEUE_SERIAL);
        CFMessagePortSetDispatchQueue(port, queue);
    }
    ~Impl()
    {
        {
            std::lock_guard lock(state->mutex);
            state->alive = false; state->handler = {}; state->activate = {};
            for (const auto &pending : state->pending)
                if (auto reply = pending.lock()) reply->complete(false);
        }
        if (port) { CFMessagePortInvalidate(port); CFRelease(port); }
    }
};
FinderOpenServer::FinderOpenServer(FinderOpenHandler handler, std::function<void(bool)> activate,
                                   std::string endpoint)
    : impl_(std::make_unique<Impl>(std::move(handler), std::move(activate), endpoint)) {}
FinderOpenServer::~FinderOpenServer() = default;
bool FinderOpenServer::running() const { return impl_->port != nullptr; }
bool FinderOpenServer::retry() { impl_->start(); return running(); }

bool configure_finder_bridge(bool enabled, const std::filesystem::path &application,
                             const std::filesystem::path &data, std::string &error)
{
    @autoreleasepool {
        error.clear();
        NSString *domain = [NSString stringWithFormat:@"gui/%u", getuid()];
        NSString *service = [domain stringByAppendingFormat:@"/%@", agent_label];
        NSString *agents = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/LaunchAgents"];
        NSString *plist = [agents stringByAppendingFormat:@"/%@.plist", agent_label];
        if (!enabled) {
            run_launchctl(@[@"bootout", service]);
            [NSFileManager.defaultManager removeItemAtPath:plist error:nil];
            finder_bridge::write_status(data, FinderBridgeState::Disabled);
            return true;
        }
        const auto helper = application / "Contents/Helpers/pbFilerFinderBridge.app/Contents/MacOS/pbFilerFinderBridge";
        NSString *program = string(helper);
        NSDictionary *attributes = [NSFileManager.defaultManager attributesOfItemAtPath:program error:nil];
        if (!attributes) { error = "Finder integration helper is missing"; return false; }
        NSString *build = [NSString stringWithFormat:@"%@:%@", attributes[NSFileSize], attributes[NSFileModificationDate]];
        NSDictionary *definition = @{@"Label": agent_label,
            @"ProgramArguments": @[program, string(application), string(data)],
            @"RunAtLoad": @YES, @"KeepAlive": @{@"SuccessfulExit": @NO},
            @"ProcessType": @"Background", @"ThrottleInterval": @5,
            @"EnvironmentVariables": @{@"PBFILER_FINDER_BRIDGE_BUILD": build},
            @"AssociatedBundleIdentifiers": @[@"com.pbtechlab.pbFiler"]};
        NSDictionary *old = [NSDictionary dictionaryWithContentsOfFile:plist];
        if ([old isEqualToDictionary:definition] && run_launchctl(@[@"print", service])) return true;
        NSError *failure = nil;
        if (![NSFileManager.defaultManager createDirectoryAtPath:agents withIntermediateDirectories:YES
                attributes:nil error:&failure]
            || ![definition writeToURL:[NSURL fileURLWithPath:plist] error:&failure]) {
            error = failure.localizedDescription.UTF8String ?: "Cannot save Finder integration service";
            return false;
        }
        run_launchctl(@[@"bootout", service]);
        finder_bridge::write_status(data, FinderBridgeState::Starting);
        if (!run_launchctl(@[@"bootstrap", domain, plist], &error)) {
            finder_bridge::write_status(data, FinderBridgeState::Error, error);
            return false;
        }
        return true;
    }
}

FinderBridgeStatus finder_bridge_status(const std::filesystem::path &data)
{
    @autoreleasepool {
        NSData *bytes = [NSData dataWithContentsOfFile:string(data / "finder-bridge-status.json")];
        if (!bytes) return {};
        id status = [NSJSONSerialization JSONObjectWithData:bytes options:0 error:nil];
        if (![status isKindOfClass:NSDictionary.class]) return {};
        for (NSString *key in @[@"state", @"pid", @"updated"])
            if (![status[key] isKindOfClass:NSNumber.class]) return {};
        if (status[@"error"] && ![status[@"error"] isKindOfClass:NSString.class]) return {};
        const auto state = [status[@"state"] intValue];
        if (state < 0 || state > static_cast<int>(FinderBridgeState::Error)) return {};
        if (state != static_cast<int>(FinderBridgeState::Disabled)
            && ([status[@"pid"] intValue] <= 0
                || NSDate.date.timeIntervalSince1970 - [status[@"updated"] doubleValue] > 10
                || [status[@"updated"] doubleValue] - NSDate.date.timeIntervalSince1970 > 5
                || kill([status[@"pid"] intValue], 0) != 0)) return {};
        return {static_cast<FinderBridgeState>(state), [status[@"error"] UTF8String] ?: ""};
    }
}

void show_finder_bridge_accessibility_settings(const std::filesystem::path &data)
{
    // Bootstrap is asynchronous. Wait for the helper to actually be running
    // so the user's first click does not lose the permission request.
    const auto directory = data;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        for (int attempt = 0; attempt < 25; ++attempt) {
            const auto status = finder_bridge_status(directory);
            if (status.state == FinderBridgeState::AccessibilityRequired
                || status.state == FinderBridgeState::Ready) {
                [NSDistributedNotificationCenter.defaultCenter
                    postNotificationName:@"com.pbtechlab.pbFiler.finderbridge.request-accessibility"
                    object:nil userInfo:nil deliverImmediately:YES];
                break;
            }
            [NSThread sleepForTimeInterval:0.2];
        }
    });
    [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:
        @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
}

void activate_finder_bridge_application(bool activate)
{
    Class handoff = NSClassFromString(@"PBFilerFinderHandoffApplication");
    if (handoff && object_getClass(NSApp) == handoff) object_setClass(NSApp, class_getSuperclass(handoff));
    if (!activate) return;
    [NSRunningApplication.currentApplication activateWithOptions:NSApplicationActivateIgnoringOtherApps];
    [NSApp.mainWindow makeKeyAndOrderFront:nil];
}
}
