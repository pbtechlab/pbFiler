#include "platform/mac/finder_bridge_internal.h"
#import <AppKit/AppKit.h>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace {
using namespace pbfiler::platform;
using namespace pbfiler::platform::finder_bridge;
using namespace std::chrono_literals;
void check(bool value, const char *message) { if (!value) throw std::runtime_error(message); }

void test_urls()
{
    check(document_path(@"file:///tmp/a%20folder/") == std::filesystem::path("/tmp/a folder"), "file URL decoding failed");
    check(document_path(@"file://localhost/tmp/test") == std::filesystem::path("/tmp/test"), "localhost file URL failed");
    check(document_path(@"file://server/tmp/test").empty(), "remote-host file URL became a local path");
    for (NSString *value in @[@"", @"x-apple-finder:trash", @"smb://server/share", @"https://example.test", @"relative"])
        check(document_path(value).empty(), "virtual/non-file document became a filesystem folder");
}

void test_messages()
{
    NSString *endpoint = [@"com.pbtechlab.pbFiler.tests." stringByAppendingString:NSUUID.UUID.UUIDString];
    std::atomic<unsigned> calls{0};
    std::atomic<int> activated{-1};
    FinderOpenServer server([&](std::filesystem::path folder, FinderOpenCompletion done) {
        ++calls; done(folder == "/tmp/test-folder");
    }, [&](bool value) { activated = value ? 1 : 0; }, endpoint.UTF8String);
    check(server.running(), "isolated IPC server did not start");
    check(send_message(@{@"folder": @"/tmp/test-folder"}, 1, endpoint), "valid folder acknowledgement lost");
    check(!send_message(@{@"folder": @"/tmp/rejected"}, 1, endpoint), "rejected folder got a successful acknowledgement");
    check(calls == 2, "valid requests were not delivered exactly once");
    check(!send_message(@{@"folder": @"relative"}, 1, endpoint), "relative folder accepted");
    check(!send_message(@{@"folder": @42}, 1, endpoint), "malformed folder accepted");
    check(!send_message(@{@"folder": [@"/" stringByPaddingToLength:70000 withString:@"a" startingAtIndex:0]},
                        1, endpoint), "oversized request accepted");
    check(calls == 2, "invalid request reached folder-opening code");
    check(send_message(@{@"activate": @YES}, 1, endpoint) && activated == 1, "activation request lost");
    check(send_message(@{@"activate": @NO}, 1, endpoint) && activated == 0, "non-activating release request lost");
}

void test_shutdown()
{
    NSString *endpoint = [@"com.pbtechlab.pbFiler.tests." stringByAppendingString:NSUUID.UUID.UUIDString];
    std::atomic<bool> received{false};
    auto server = std::make_unique<FinderOpenServer>([&](auto, auto) { received = true; },
        [](bool) {}, endpoint.UTF8String);
    check(server->running(), "shutdown test server did not start");
    NSString *name = [endpoint copy];
    auto result = std::async(std::launch::async, [name] {
        @autoreleasepool { return send_message(@{@"folder": @"/tmp/test"}, 2, name); }
    });
    for (int attempt = 0; attempt < 100 && !received; ++attempt) std::this_thread::sleep_for(5ms);
    check(received, "shutdown test request did not arrive");
    server.reset();
    check(result.wait_for(1s) == std::future_status::ready && !result.get(),
          "server shutdown failed to reject/wake a pending request");
}

void test_server_promotion()
{
    NSString *endpoint = [@"com.pbtechlab.pbFiler.tests." stringByAppendingString:NSUUID.UUID.UUIDString];
    auto first = std::make_unique<FinderOpenServer>([](auto, auto done) { done(true); },
        [](bool) {}, endpoint.UTF8String);
    FinderOpenServer second([](auto, auto done) { done(false); }, [](bool) {}, endpoint.UTF8String);
    check(first->running() && !second.running(), "second application instance stole the active endpoint");
    check(send_message(@{@"folder": @"/tmp/test"}, 1, endpoint), "duplicate registration broke the active server");
    first.reset();
    check(second.retry(), "remaining application instance could not take over the closed endpoint");
    check(!send_message(@{@"folder": @"/tmp/test"}, 1, endpoint), "promoted server did not handle the next request");
}

void test_status()
{
    NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    std::filesystem::path path(root.UTF8String);
    write_status(path, FinderBridgeState::Ready);
    check(finder_bridge_status(path).state == FinderBridgeState::Ready, "live helper status was lost");
    NSString *file = [root stringByAppendingPathComponent:@"finder-bridge-status.json"];
    for (id status in @[@{@"state": @"bad"}, @{@"state": @3, @"pid": @0, @"updated": @0},
                       @{@"state": @3, @"pid": @(getpid()), @"updated": @0},
                       @{@"state": @3, @"pid": @(getpid()), @"updated": @(NSDate.date.timeIntervalSince1970), @"error": @42}]) {
        NSData *bytes = [NSJSONSerialization dataWithJSONObject:status options:0 error:nil];
        [bytes writeToFile:file atomically:YES];
        check(finder_bridge_status(path).state == FinderBridgeState::Disabled, "corrupt/stale helper status reported ready");
    }
    [NSFileManager.defaultManager removeItemAtPath:root error:nil];
}
}
int main(int argc, char **argv)
{
    @autoreleasepool {
        try {
            if (argc == 5 && std::string_view(argv[1]) == "--controller") {
                NSString *endpoint = [NSString stringWithUTF8String:argv[2]];
                bool ready = false;
                for (int attempt = 0; attempt < 100 && !ready; ++attempt) {
                    ready = send_message(@{@"activate": @NO}, 0.2, endpoint);
                    if (!ready) std::this_thread::sleep_for(50ms);
                }
                check(ready, "isolated real controller did not expose its test endpoint");
                NSString *first = [NSString stringWithUTF8String:argv[3]];
                NSString *second = [NSString stringWithUTF8String:argv[4]];
                check(send_message(@{@"folder": first}, 9, endpoint), "real controller did not confirm opening first folder");
                check(send_message(@{@"folder": first}, 9, endpoint), "real controller failed to reuse its current folder");
                check(send_message(@{@"folder": second}, 9, endpoint), "real controller did not confirm opening Unicode folder");
                check(!send_message(@{@"folder": [first stringByAppendingPathComponent:@"does-not-exist"]}, 9, endpoint),
                      "real controller confirmed a missing folder");
                check(!send_message(@{@"folder": [first stringByAppendingPathComponent:@"file.txt"]}, 9, endpoint),
                      "real controller confirmed a regular file as a folder");
                check(send_message(@{@"folder": first}, 9, endpoint), "real controller did not recover after failed opens");
                std::cout << "Real Finder handoff controller tests passed\n";
                return 0;
            }
            test_urls(); test_messages(); test_shutdown(); test_server_promotion(); test_status();
            std::cout << "Finder bridge IPC tests passed\n"; return 0;
        }
        catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
    }
}
