#include "ui/app_controller.h"

#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <string_view>

// Automated captures render a real AppKit window without activating the app.
@interface PBFilerCaptureApplication : NSApplication
@end
@implementation PBFilerCaptureApplication
- (void)activateIgnoringOtherApps:(BOOL)flag {}
- (void)activate {}
@end

// A Finder handoff first opens the target without stealing focus. The helper
// closes the exact Finder tab, then sends an explicit activation request.
@interface PBFilerFinderHandoffApplication : NSApplication
@end
@implementation PBFilerFinderHandoffApplication
- (void)activateIgnoringOtherApps:(BOOL)flag {}
- (void)activate {}
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--finder-bridge-request") {
                [NSApplication sharedApplication];
                object_setClass(NSApp, PBFilerFinderHandoffApplication.class);
                // Recover ordinary activation if the helper exits during a handoff.
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC),
                    dispatch_get_main_queue(), ^{
                        if (object_getClass(NSApp) == PBFilerFinderHandoffApplication.class)
                            object_setClass(NSApp, NSApplication.class);
                    });
                break;
            }
            if (std::string_view(argv[i]) == "--shot" || std::string_view(argv[i]) == "--screenshot"
                || std::string_view(argv[i]) == "--qa-file-manager" || std::string_view(argv[i]) == "--qa-finder-bridge") {
                [NSApplication sharedApplication];
                object_setClass(NSApp, PBFilerCaptureApplication.class);
                [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
                break;
            }
        }
        return pbfiler::run_application(argc, argv);
    }
}
