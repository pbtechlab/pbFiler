#include "platform/thumbnail_provider.h"

#import <CoreGraphics/CoreGraphics.h>
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <QuickLookThumbnailing/QuickLookThumbnailing.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace pbfiler::platform {
namespace {

struct GenerationState {
    std::mutex mutex;
    std::condition_variable ready;
    CGImageRef image = nullptr;
    bool finished = false;

    ~GenerationState()
    {
        if (image) CGImageRelease(image);
    }
};

NSURL *file_url(const std::filesystem::path &path)
{
    if (path.empty()) return nil;
    const auto &native = path.native();
    return [NSURL fileURLWithFileSystemRepresentation:native.c_str()
                                           isDirectory:false
                                          relativeToURL:nil];
}

bool checked_pixel_bytes(std::size_t width, std::size_t height,
                         std::size_t &bytes) noexcept
{
    if (width == 0 || height == 0
        || width > std::numeric_limits<std::uint32_t>::max()
        || height > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    if (height > maximum / 4 || width > maximum / (height * 4)) {
        return false;
    }
    bytes = width * height * 4;
    return true;
}

ThumbnailPixels image_to_rgba(CGImageRef image, std::stop_token stop,
                              ThumbnailSize requested = {})
{
    if (!image || stop.stop_requested()) return {};

    const auto width = requested.width ? requested.width : CGImageGetWidth(image);
    const auto height = requested.height ? requested.height : CGImageGetHeight(image);
    std::size_t bytes = 0;
    if (!checked_pixel_bytes(width, height, bytes)) return {};

    ThumbnailPixels result;
    result.width = static_cast<std::uint32_t>(width);
    result.height = static_cast<std::uint32_t>(height);
    result.rgba.resize(bytes);

    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!color_space) color_space = CGColorSpaceCreateDeviceRGB();
    if (!color_space) return {};

    const auto bitmap_info = static_cast<CGBitmapInfo>(
        static_cast<std::uint32_t>(kCGImageAlphaPremultipliedLast)
        | static_cast<std::uint32_t>(kCGBitmapByteOrder32Big));
    CGContextRef context = CGBitmapContextCreate(result.rgba.data(), width,
        height, 8, width * 4, color_space, bitmap_info);
    CGColorSpaceRelease(color_space);
    if (!context) return {};

    // CGImage drawing uses a bottom-left origin; the core cache contract is a
    // conventional top-down byte buffer.
    CGContextTranslateCTM(context, 0, static_cast<CGFloat>(height));
    CGContextScaleCTM(context, 1, -1);
    CGContextSetBlendMode(context, kCGBlendModeCopy);
    CGContextDrawImage(context,
        CGRectMake(0, 0, static_cast<CGFloat>(width),
                   static_cast<CGFloat>(height)), image);
    CGContextRelease(context);

    // CGBitmapContext produced premultiplied RGBA. Slint's shared image path
    // consumes straight RGBA, so undo premultiplication without losing fully
    // transparent pixels.
    for (std::size_t offset = 0; offset < result.rgba.size(); offset += 4) {
        if ((offset & 0xffffu) == 0 && stop.stop_requested()) return {};
        const auto alpha = static_cast<unsigned int>(result.rgba[offset + 3]);
        if (alpha == 0) {
            result.rgba[offset] = 0;
            result.rgba[offset + 1] = 0;
            result.rgba[offset + 2] = 0;
        } else if (alpha < 255) {
            const auto half_alpha = alpha / 2;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                const auto value = static_cast<unsigned int>(
                    result.rgba[offset + channel]);
                result.rgba[offset + channel] =
                    static_cast<std::uint8_t>(std::min(
                        255u, (value * 255u + half_alpha) / alpha));
            }
        }
    }
    return stop.stop_requested() ? ThumbnailPixels{} : std::move(result);
}

} // namespace

ThumbnailPixels load_thumbnail(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || source.empty()
            || size.width == 0 || size.height == 0) {
            return {};
        }

        @autoreleasepool {
            @try {
                if (@available(macOS 10.15, *)) {
                    NSURL *url = file_url(source);
                    if (!url) return {};

                    QLThumbnailGenerationRequest *request =
                        [[QLThumbnailGenerationRequest alloc]
                            initWithFileAtURL:url
                                       size:CGSizeMake(size.width, size.height)
                                      scale:1.0
                         representationTypes:
                             QLThumbnailGenerationRequestRepresentationTypeAll];
                    if (!request) return {};

                    auto state = std::make_shared<GenerationState>();
                    QLThumbnailGenerator *generator =
                        QLThumbnailGenerator.sharedGenerator;
                    [generator generateBestRepresentationForRequest:request
                        completionHandler:^(
                            QLThumbnailRepresentation *representation,
                            NSError *) {
                            CGImageRef generated = representation.CGImage;
                            if (generated) CGImageRetain(generated);
                            {
                                std::lock_guard lock(state->mutex);
                                state->image = generated;
                                state->finished = true;
                            }
                            state->ready.notify_one();
                        }];

                    std::unique_lock lock(state->mutex);
                    while (!state->finished && !stop.stop_requested()) {
                        state->ready.wait_for(lock,
                            std::chrono::milliseconds{25});
                    }
                    if (stop.stop_requested()) {
                        lock.unlock();
                        [generator cancelRequest:request];
                        return {};
                    }
                    return image_to_rgba(state->image, stop);
                }
            } @catch (NSException *) {
                return {};
            }
        }
    } catch (...) {
        // Native thumbnail failures are represented by an empty result.
    }
    return {};
}

ThumbnailPixels load_bookmark_icon(const std::filesystem::path &source,
                                  ThumbnailSize size, std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || source.empty() || !size.width || !size.height
            || size.width > 4096 || size.height > 4096) return {};
        @autoreleasepool {
            NSURL *url = file_url(source);
            if (!url) return {};
            CGImageSourceRef decoder = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
            if (!decoder) return {};
            NSDictionary *options = @{
                (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(std::max(size.width, size.height))
            };
            CGImageRef image = CGImageSourceCreateThumbnailAtIndex(decoder, 0, (__bridge CFDictionaryRef)options);
            CFRelease(decoder);
            auto result = image_to_rgba(image, stop);
            if (image) CGImageRelease(image);
            return result;
        }
    } catch (...) { return {}; }
}

ThumbnailPixels load_file_icon(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || source.empty() || !size.width || !size.height
            || size.width > 4096 || size.height > 4096) return {};
        @autoreleasepool {
            @try {
                NSImage *icon = [[NSWorkspace sharedWorkspace]
                    iconForFile:[NSString stringWithUTF8String:source.c_str()]];
                NSRect rect = NSMakeRect(0, 0, size.width, size.height);
                return image_to_rgba([icon CGImageForProposedRect:&rect context:nil hints:nil], stop, size);
            } @catch (NSException *) { return {}; }
        }
    } catch (...) { return {}; }
}

ThumbnailPixels load_file_type_icon(const std::filesystem::path &extension,
                                    ThumbnailSize size, std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || !size.width || !size.height
            || size.width > 256 || size.height > 256) return {};
        @autoreleasepool {
            @try {
                auto suffix = extension.string();
                if (!suffix.empty() && suffix.front() == '.') suffix.erase(0, 1);
                UTType *type = suffix.empty() ? UTTypeData : [UTType
                    typeWithFilenameExtension:[NSString stringWithUTF8String:suffix.c_str()]];
                NSImage *icon = [[NSWorkspace sharedWorkspace] iconForContentType:type ?: UTTypeData];
                NSRect rect = NSMakeRect(0, 0, size.width, size.height);
                return image_to_rgba([icon CGImageForProposedRect:&rect context:nil hints:nil], stop, size);
            } @catch (NSException *) { return {}; }
        }
    } catch (...) { return {}; }
}

} // namespace pbfiler::platform
