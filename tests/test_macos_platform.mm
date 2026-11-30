#include "platform/mac/application_events.h"
#include "platform/platform_actions.h"
#include "platform/thumbnail_provider.h"
#include "platform/file_drag_drop.h"
#include "core/path.h"
#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#import <CoreServices/CoreServices.h>
#include <algorithm>
#include <fstream>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>

@interface PBFilerTestApplicationDelegate : NSObject <NSApplicationDelegate>
@end
@implementation PBFilerTestApplicationDelegate
@end

@interface PBFilerTestDraggingInfo : NSObject
@property(nonatomic, strong) NSPasteboard *draggingPasteboard;
@property(nonatomic, strong) NSWindow *draggingDestinationWindow;
@property(nonatomic) NSPoint draggingLocation;
@property(nonatomic) NSDragOperation draggingSourceOperationMask;
@end
@implementation PBFilerTestDraggingInfo
@end

namespace {
void check(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
}

int main()
{
    @autoreleasepool {
        try {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
            id<NSApplicationDelegate> previous = NSApp.delegate;
            PBFilerTestApplicationDelegate *delegate = [PBFilerTestApplicationDelegate new];
            NSApp.delegate = delegate;
            const auto original = object_getClass(delegate);
            std::vector<std::filesystem::path> received;
            pbfiler::platform::set_open_paths_handler([&](auto paths) { received = std::move(paths); });
            const auto path = pbfiler::path::from_utf8("/tmp/pbfiler-音声, sample.wav");
            NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
            [(id<NSApplicationDelegate>)delegate application:NSApp openURLs:@[url]];
            check(received == std::vector<std::filesystem::path>{path}, "AppKit URL open request lost its file path");
            received.clear();
            check([(id<NSApplicationDelegate>)delegate application:NSApp openFile:url.path],
                  "AppKit legacy open request was rejected");
            check(received == std::vector<std::filesystem::path>{path}, "AppKit legacy open request lost its file path");
            received.clear();
            [(id<NSApplicationDelegate>)delegate application:NSApp openURLs:@[[NSURL URLWithString:@"https://example.invalid/"]]];
            check(received.empty(), "Non-file URL was treated as a file path");
            NSAppleEventDescriptor *files = [NSAppleEventDescriptor listDescriptor];
            const auto address = std::string(url.absoluteString.UTF8String);
            [files insertDescriptor:[NSAppleEventDescriptor descriptorWithDescriptorType:typeFileURL
                bytes:address.data() length:address.size()] atIndex:1];
            for (const auto event_id : {static_cast<AEEventID>(kAERevealSelection), static_cast<AEEventID>('mvis'), static_cast<AEEventID>(kAESelect)}) {
                received.clear();
                NSAppleEventDescriptor *event = [NSAppleEventDescriptor appleEventWithEventClass:kAEMiscStandards
                    eventID:event_id targetDescriptor:[NSAppleEventDescriptor nullDescriptor]
                    returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
                [event setParamDescriptor:files forKeyword:keyDirectObject];
                AppleEvent reply = {typeNull, nullptr};
                const auto status = [NSAppleEventManager.sharedAppleEventManager dispatchRawAppleEvent:event.aeDesc
                    withRawReply:&reply handlerRefCon:&received];
                AEDisposeDesc(&reply);
                check(status == noErr && received == std::vector<std::filesystem::path>{path},
                      "Default file viewer reveal event lost the selected file");
            }
            pbfiler::platform::set_open_paths_handler({});
            check(object_getClass(delegate) == original, "Application delegate class was not restored");
            NSApp.delegate = previous;
            const auto interval = pbfiler::platform::double_click_interval();
            check(std::abs(interval.count() - NSEvent.doubleClickInterval * 1000) <= 1,
                  "Double-click interval differs from the macOS preference");
            const auto roots = pbfiler::platform::filesystem_roots();
            check(std::find(roots.begin(), roots.end(), std::filesystem::path("/")) != roots.end(),
                  "mounted-volume enumeration omitted the startup volume");
            for (const auto &root : roots) {
                check(!root.empty() && root.is_absolute(),
                      "mounted-volume enumeration returned a non-absolute path");
            }
            const auto locations = pbfiler::platform::known_locations();
            check(std::any_of(locations.begin(), locations.end(), [](const auto &location) {
                return location.path == std::filesystem::path("/Volumes");
            }), "Volumes is missing from the macOS sidebar locations");
            const auto volumes = pbfiler::platform::storage_volumes();
            check(!volumes.empty(), "macOS volume enumeration returned no volumes");
            check(std::any_of(volumes.begin(), volumes.end(), [](const auto &volume) {
                return volume.path == std::filesystem::path("/") && !volume.label.empty()
                    && volume.capacity && volume.available
                    && *volume.available <= *volume.capacity;
            }), "startup volume is missing valid capacity metadata");
            const auto temp = std::filesystem::temp_directory_path()
                / ("pbfiler-mac-icon-" + std::to_string(NSProcessInfo.processInfo.processIdentifier));
            std::filesystem::create_directory(temp);
            NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc]
                initWithBitmapDataPlanes:nullptr pixelsWide:2 pixelsHigh:1 bitsPerSample:8
                samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
                bitmapFormat:NSBitmapFormatAlphaNonpremultiplied bytesPerRow:8 bitsPerPixel:32];
            unsigned char pixels[]{240, 100, 20, 128, 40, 80, 120, 0};
            std::memcpy(bitmap.bitmapData, pixels, sizeof(pixels));
            NSData *png = [bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            const auto file = temp / "alpha.png";
            check([png writeToFile:[NSString stringWithUTF8String:file.c_str()] atomically:YES], "PNG fixture write failed");
            const auto icon = pbfiler::platform::load_bookmark_icon(file, {2,1}, {});
            check(icon.valid() && icon.width == 2 && icon.height == 1, "macOS bookmark PNG decoder failed");
            check(icon.rgba[3] >= 127 && icon.rgba[3] <= 129 && icon.rgba[7] == 0,
                  "macOS bookmark icon transparency was lost");
            const auto destination=temp/"destination";
            std::filesystem::create_directory(destination);
            NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,200,100)
                styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
            NSView *view=window.contentView;
            const auto view_class=object_getClass(view);
            const auto previous_types=[view.registeredDraggedTypes copy];
            std::vector<pbfiler::platform::FileDropPhase> phases;
            std::vector<std::filesystem::path> dropped;
            pbfiler::platform::FileDropTargetOptions options;
            options.allowed_effects=pbfiler::platform::FileDragEffect::Copy;
            options.destination=[&](auto){return destination;};
            options.handler=[&](const auto &event){
                phases.push_back(event.phase);
                dropped.assign(event.paths.begin(),event.paths.end());
                return pbfiler::platform::FileDragEffect::Copy;
            };
            auto registration=pbfiler::platform::register_file_drop_target((__bridge void *)view,std::move(options));
            check(registration.valid(),"AppKit file drop target registration failed");
            PBFilerTestDraggingInfo *drag=[PBFilerTestDraggingInfo new];
            drag.draggingPasteboard=[NSPasteboard pasteboardWithUniqueName];
            [drag.draggingPasteboard writeObjects:@[[NSURL fileURLWithPath:[NSString stringWithUTF8String:file.c_str()]]]];
            drag.draggingDestinationWindow=window;
            drag.draggingLocation=NSMakePoint(30,30);
            drag.draggingSourceOperationMask=NSDragOperationCopy;
            check([view draggingEntered:(id<NSDraggingInfo>)drag]==NSDragOperationCopy,"AppKit URL drag was rejected");
            check([view draggingUpdated:(id<NSDraggingInfo>)drag]==NSDragOperationCopy,"AppKit drag update lost its effect");
            check([view prepareForDragOperation:(id<NSDraggingInfo>)drag]
                && [view performDragOperation:(id<NSDraggingInfo>)drag],"AppKit drop was rejected");
            check(phases==std::vector{pbfiler::platform::FileDropPhase::Enter,pbfiler::platform::FileDropPhase::Over,pbfiler::platform::FileDropPhase::Drop}
                && dropped==std::vector<std::filesystem::path>{file},"AppKit drop lost paths or event phases");
            registration.reset();
            check(object_getClass(view)==view_class && [view.registeredDraggedTypes isEqualToArray:previous_types],
                  "AppKit file drop target did not restore the native view");
            [drag.draggingPasteboard releaseGlobally];
            std::filesystem::remove(destination);
            std::filesystem::remove(file);
            std::filesystem::remove(temp);
            std::cout << "AppKit open/drop requests, delegate/view restoration, system click timing, and icon alpha passed\n";
            return 0;
        } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
    }
}
