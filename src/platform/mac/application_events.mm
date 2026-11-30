#include "platform/mac/application_events.h"

#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#import <CoreServices/CoreServices.h>
#include <string>
#include <cstdlib>
#include <atomic>
#include <memory>

namespace {
pbfiler::platform::OpenPathsHandler handler;
__weak id installed_delegate;
Class original_class = Nil;
Class forwarding_class = Nil;

bool deliver(NSArray<NSURL *> *urls) noexcept
{
    try {
        if (!handler) return false;
        std::vector<std::filesystem::path> paths;
        for (NSURL *url in urls) {
            if (!url.fileURL) continue;
            const auto text = url.path.UTF8String;
            if (text) paths.emplace_back(text);
        }
        if (paths.empty()) return false;
        handler(std::move(paths));
        return true;
    } catch (...) { return false; }
}

void open_urls(id self, SEL selector, NSApplication *application, NSArray<NSURL *> *urls)
{
    if (deliver(urls)) return;
    if (const auto method = class_getInstanceMethod(original_class, selector))
        reinterpret_cast<void (*)(id, SEL, NSApplication *, NSArray<NSURL *> *)>(
            method_getImplementation(method))(self, selector, application, urls);
}

void open_files(id self, SEL selector, NSApplication *application, NSArray<NSString *> *files)
{
    NSMutableArray<NSURL *> *urls = [NSMutableArray array];
    for (NSString *file in files) [urls addObject:[NSURL fileURLWithPath:file]];
    if (deliver(urls)) {
        [application replyToOpenOrPrint:NSApplicationDelegateReplySuccess];
        return;
    }
    if (const auto method = class_getInstanceMethod(original_class, selector))
        reinterpret_cast<void (*)(id, SEL, NSApplication *, NSArray<NSString *> *)>(
            method_getImplementation(method))(self, selector, application, files);
}

BOOL open_file(id self, SEL selector, NSApplication *application, NSString *file)
{
    if (deliver(@[[NSURL fileURLWithPath:file]])) return YES;
    if (const auto method = class_getInstanceMethod(original_class, selector))
        return reinterpret_cast<BOOL (*)(id, SEL, NSApplication *, NSString *)>(
            method_getImplementation(method))(self, selector, application, file);
    return NO;
}
}

// File-viewer requests are Apple events, distinct from normal open-document events.
@interface PBFilerRevealEventHandler : NSObject
- (void)reveal:(NSAppleEventDescriptor *)event reply:(NSAppleEventDescriptor *)reply;
@end
@implementation PBFilerRevealEventHandler
- (void)reveal:(NSAppleEventDescriptor *)event reply:(NSAppleEventDescriptor *)reply
{
    NSMutableArray<NSURL *> *urls = [NSMutableArray array];
    const auto append = [&](auto &&self, NSAppleEventDescriptor *value) -> void {
        if (value.descriptorType == typeAEList) {
            for (NSInteger index = 1; index <= value.numberOfItems; ++index)
                self(self, [value descriptorAtIndex:index]);
            return;
        }
        NSAppleEventDescriptor *file = [value coerceToDescriptorType:typeFileURL];
        NSString *text = file ? [[NSString alloc] initWithData:file.data encoding:NSUTF8StringEncoding] : nil;
        NSURL *url = text ? [NSURL URLWithString:text] : nil;
        if (url.fileURL) [urls addObject:url];
    };
    append(append, [event paramDescriptorForKeyword:keyDirectObject]);
    if (!deliver(urls)) [reply setParamDescriptor:[NSAppleEventDescriptor descriptorWithInt32:errAEEventNotHandled]
                                      forKeyword:keyErrorNumber];
}
@end

namespace {
PBFilerRevealEventHandler *reveal_handler = nil;
constexpr AEEventID reveal_events[]{kAERevealSelection, 'mvis', kAESelect};
}

namespace pbfiler::platform {
bool forward_to_running_application(const std::vector<std::filesystem::path> &paths)
{
    // Explicit profiles are independent application instances.
    if (const char *profile = std::getenv("PBFILER_DATA_DIR"); profile && *profile) return false;
    @autoreleasepool {
        NSString *identifier = NSBundle.mainBundle.bundleIdentifier;
        if (!identifier.length) return false;
        NSRunningApplication *existing = nil;
        for (NSRunningApplication *application in
                [NSRunningApplication runningApplicationsWithBundleIdentifier:identifier]) {
            if (application.processIdentifier != NSProcessInfo.processInfo.processIdentifier
                && !application.terminated) { existing = application; break; }
        }
        if (!existing) return false;
        if (paths.empty()) {
            [existing activateWithOptions:NSApplicationActivateIgnoringOtherApps];
            return true;
        }
        NSMutableArray<NSURL *> *urls = [NSMutableArray array];
        for (const auto &path : paths) {
            NSString *text = [NSString stringWithUTF8String:path.c_str()];
            if (text) [urls addObject:[NSURL fileURLWithPath:text]];
        }
        if (!urls.count) return false;
        NSWorkspaceOpenConfiguration *configuration = NSWorkspaceOpenConfiguration.configuration;
        configuration.createsNewApplicationInstance = NO;
        configuration.activates = YES;
        struct Completion { std::atomic<bool> finished{false}, succeeded{false}; };
        const auto completion = std::make_shared<Completion>();
        [NSWorkspace.sharedWorkspace openURLs:urls
            withApplicationAtURL:NSBundle.mainBundle.bundleURL configuration:configuration
            completionHandler:^(NSRunningApplication *application, NSError *error) {
                completion->succeeded.store(application != nil && error == nil);
                completion->finished.store(true);
            }];
        const auto deadline = [NSDate dateWithTimeIntervalSinceNow:5];
        while (!completion->finished.load() && deadline.timeIntervalSinceNow > 0)
            [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode
                beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        return completion->finished.load() && completion->succeeded.load();
    }
}

void set_open_paths_handler(OpenPathsHandler callback)
{
    if (installed_delegate && original_class) {
        object_setClass(installed_delegate, original_class);
        installed_delegate = nil;
    }
    if (reveal_handler) {
        for (const auto event : reveal_events)
            [NSAppleEventManager.sharedAppleEventManager removeEventHandlerForEventClass:kAEMiscStandards andEventID:event];
        reveal_handler = nil;
    }
    handler = std::move(callback);
    if (!handler) return;
    reveal_handler = [PBFilerRevealEventHandler new];
    for (const auto event : reveal_events)
        [NSAppleEventManager.sharedAppleEventManager setEventHandler:reveal_handler andSelector:@selector(reveal:reply:)
            forEventClass:kAEMiscStandards andEventID:event];
    if (!NSApp.delegate) return;
    id delegate = NSApp.delegate;
    original_class = object_getClass(delegate);
    if (!forwarding_class) {
        forwarding_class = objc_allocateClassPair(original_class, "PBFilerOpenPathsDelegate", 0);
        class_addMethod(forwarding_class, @selector(application:openURLs:),
                        reinterpret_cast<IMP>(open_urls), "v@:@@");
        class_addMethod(forwarding_class, @selector(application:openFiles:),
                        reinterpret_cast<IMP>(open_files), "v@:@@");
        class_addMethod(forwarding_class, @selector(application:openFile:),
                        reinterpret_cast<IMP>(open_file), (std::string(@encode(BOOL)) + "@:@@").c_str());
        objc_registerClassPair(forwarding_class);
    }
    object_setClass(delegate, forwarding_class);
    installed_delegate = delegate;
}
}
