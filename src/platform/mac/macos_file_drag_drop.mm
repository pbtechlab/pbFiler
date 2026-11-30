#include "platform/file_drag_drop.h"

#include "platform/file_drag_drop_internal.h"

#import <AppKit/AppKit.h>
#import <objc/runtime.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <mutex>
#include <sys/stat.h>
#include <unordered_map>
#include <utility>

namespace pbfiler::platform::mac_file_drop_detail {
NSDragOperation dragging_entered(NSView *, id<NSDraggingInfo>) noexcept;
NSDragOperation dragging_updated(NSView *, id<NSDraggingInfo>) noexcept;
void dragging_exited(NSView *, id<NSDraggingInfo>) noexcept;
BOOL prepare_for_drag(NSView *, id<NSDraggingInfo>) noexcept;
BOOL perform_drag(NSView *, id<NSDraggingInfo>) noexcept;
void dragging_ended(NSView *, id<NSDraggingInfo>) noexcept;
} // namespace pbfiler::platform::mac_file_drop_detail

@interface PBFilerFileDropTargetHolder : NSObject {
@public
    std::shared_ptr<void> target;
}
@end

@implementation PBFilerFileDropTargetHolder
@end

// This class is never instantiated. Its correctly encoded method IMPs are
// installed on a per-NSView runtime subclass so the Slint view keeps all of
// its normal mouse, keyboard, and drawing behavior.
@interface PBFilerFileDropDispatchView : NSView
@end

@implementation PBFilerFileDropDispatchView
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender
{
    return pbfiler::platform::mac_file_drop_detail::dragging_entered(self, sender);
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender
{
    return pbfiler::platform::mac_file_drop_detail::dragging_updated(self, sender);
}
- (void)draggingExited:(id<NSDraggingInfo>)sender
{
    pbfiler::platform::mac_file_drop_detail::dragging_exited(self, sender);
}
- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender
{
    return pbfiler::platform::mac_file_drop_detail::prepare_for_drag(self, sender);
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender
{
    return pbfiler::platform::mac_file_drop_detail::perform_drag(self, sender);
}
- (void)draggingEnded:(id<NSDraggingInfo>)sender
{
    pbfiler::platform::mac_file_drop_detail::dragging_ended(self, sender);
}
- (BOOL)wantsPeriodicDraggingUpdates
{
    return NO;
}
@end

@interface PBFilerFileDraggingSource : NSObject <NSDraggingSource>
@property(nonatomic, assign) NSDragOperation allowedOperations;
@property(nonatomic, assign) NSDragOperation completedOperation;
@property(nonatomic, assign, getter=isFinished) BOOL finished;
@end

@implementation PBFilerFileDraggingSource

- (NSDragOperation)draggingSession:(NSDraggingSession *)
                                  session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context
{
    (void)session;
    (void)context;
    return self.allowedOperations;
}

- (void)draggingSession:(NSDraggingSession *)session
           endedAtPoint:(NSPoint)screenPoint
              operation:(NSDragOperation)operation
{
    (void)session;
    (void)screenPoint;
    self.completedOperation = operation;
    self.finished = YES;
}

@end

namespace pbfiler::platform {
namespace {

char drop_target_association_key;

NSDragOperation native_effects(FileDragEffect effects) noexcept
{
    NSDragOperation result = NSDragOperationNone;
    if (has_file_drag_effect(effects, FileDragEffect::Copy)) {
        result |= NSDragOperationCopy;
    }
    if (has_file_drag_effect(effects, FileDragEffect::Move)) {
        result |= NSDragOperationMove;
    }
    if (has_file_drag_effect(effects, FileDragEffect::Link)) {
        result |= NSDragOperationLink;
    }
    return result;
}

FileDragEffect portable_effect(NSDragOperation effect,
                               FileDragEffect fallback) noexcept
{
    if ((effect & NSDragOperationMove) != 0) return FileDragEffect::Move;
    if ((effect & NSDragOperationCopy) != 0) return FileDragEffect::Copy;
    if ((effect & NSDragOperationLink) != 0) return FileDragEffect::Link;
    return file_drag_drop_detail::clamp_effect(fallback, fallback);
}

FileDragEffect portable_effects(NSDragOperation effects) noexcept
{
    FileDragEffect result = FileDragEffect::None;
    if ((effects & NSDragOperationCopy) != 0) result |= FileDragEffect::Copy;
    if ((effects & NSDragOperationMove) != 0) result |= FileDragEffect::Move;
    if ((effects & NSDragOperationLink) != 0) result |= FileDragEffect::Link;
    return result;
}

NSURL *file_url(const std::filesystem::path &path)
{
    const auto &native = path.native();
    // フォルダは末尾 / 付きのディレクトリURLにする（Finder等の受け側が種別を正しく扱えるように）
    std::error_code error;
    const bool directory = std::filesystem::is_directory(path, error) && !error;
    return [NSURL fileURLWithFileSystemRepresentation:native.c_str()
                                           isDirectory:directory
                                          relativeToURL:nil];
}

bool usable_drag_event(NSEvent *event) noexcept
{
    if (!event) return false;
    // 右ドラッグ（ドロップ時にコピー/移動/リンクを選ぶメニュー）も許可する
    return event.type == NSEventTypeLeftMouseDown
        || event.type == NSEventTypeLeftMouseDragged
        || event.type == NSEventTypeRightMouseDown
        || event.type == NSEventTypeRightMouseDragged;
}

// Slint側のドラッグ開始コールバックは invoke_from_event_loop で遅延実行されるため、
// 実行時点の NSApp.currentEvent はもうマウスイベントではない。
// ローカルイベントモニタで直近の左/右ボタン Down/Dragged イベントを保持しておき、
// ボタンがまだ押されている間はそれをドラッグセッションの起点として使う。
NSEvent *last_mouse_drag_event = nil;

void ensure_left_mouse_monitor() noexcept
{
    static bool installed = false;
    if (installed || ![NSThread isMainThread]) return;
    installed = true;
    [NSEvent addLocalMonitorForEventsMatchingMask:
            NSEventMaskLeftMouseDown | NSEventMaskLeftMouseDragged
            | NSEventMaskRightMouseDown | NSEventMaskRightMouseDragged
                                          handler:^NSEvent *(NSEvent *event) {
        last_mouse_drag_event = event;
        return event;
    }];
}

NSEvent *drag_origin_event(NSWindow *window) noexcept
{
    NSEvent *event = NSApp.currentEvent;
    if (usable_drag_event(event) && event.window == window) return event;
    // ボタンが既に離されていればドラッグは開始しない
    if (([NSEvent pressedMouseButtons] & 3U) == 0) return nil;
    event = last_mouse_drag_event;
    if (usable_drag_event(event) && event.window == window) return event;
    return nil;
}

Class drop_target_class(Class base, std::string &error)
{
    static std::mutex mutex;
    static std::unordered_map<Class, Class> classes;
    static std::atomic_uint64_t sequence{0};
    std::scoped_lock lock(mutex);
    if (const auto found = classes.find(base); found != classes.end()) {
        return found->second;
    }
    const auto name = std::string("PBFilerFileDropTargetView_")
        + std::to_string(++sequence);
    Class subclass = objc_allocateClassPair(base, name.c_str(), 0);
    if (!subclass) {
        error = "could not allocate the AppKit drop-target subclass";
        return Nil;
    }
    const SEL selectors[] = {
        @selector(draggingEntered:), @selector(draggingUpdated:),
        @selector(draggingExited:), @selector(prepareForDragOperation:),
        @selector(performDragOperation:), @selector(draggingEnded:),
        @selector(wantsPeriodicDraggingUpdates),
    };
    for (SEL selector : selectors) {
        Method method = class_getInstanceMethod(
            PBFilerFileDropDispatchView.class, selector);
        if (!method || !class_addMethod(subclass, selector,
                method_getImplementation(method), method_getTypeEncoding(method))) {
            objc_disposeClassPair(subclass);
            error = "could not install the AppKit drop-target methods";
            return Nil;
        }
    }
    objc_registerClassPair(subclass);
    classes.emplace(base, subclass);
    return subclass;
}

FileDropModifiers current_modifiers() noexcept
{
    const auto flags = NSEvent.modifierFlags;
    const auto buttons = NSEvent.pressedMouseButtons;
    return {
        (flags & NSEventModifierFlagShift) != 0,
        (flags & NSEventModifierFlagControl) != 0,
        (flags & NSEventModifierFlagOption) != 0,
        (buttons & 1U) != 0,
        (buttons & 2U) != 0,
    };
}

FileDropPoint screen_point(id<NSDraggingInfo> sender) noexcept
{
    NSPoint point = sender.draggingLocation;
    if (NSWindow *window = sender.draggingDestinationWindow) {
        point = [window convertRectToScreen:NSMakeRect(point.x, point.y, 0, 0)].origin;
    }
    const auto convert = [](CGFloat value) {
        const double rounded = std::round(static_cast<double>(value));
        return static_cast<std::int32_t>(std::clamp(rounded,
            static_cast<double>(std::numeric_limits<std::int32_t>::min()),
            static_cast<double>(std::numeric_limits<std::int32_t>::max())));
    };
    return {convert(point.x), convert(point.y)};
}

FileDragEffect proposed_effect(FileDragEffect available,
                               FileDragEffect fallback,
                               std::span<const std::filesystem::path> paths,
                               const std::filesystem::path &destination) noexcept
{
    const auto flags = NSEvent.modifierFlags;
    FileDragEffect requested = FileDragEffect::None;
    if ((flags & NSEventModifierFlagOption)
        && (flags & NSEventModifierFlagCommand)) {
        requested = FileDragEffect::Link;
    } else if ((flags & NSEventModifierFlagOption) != 0) {
        requested = FileDragEffect::Copy;
    } else if ((flags & NSEventModifierFlagCommand) != 0) {
        requested = FileDragEffect::Move;
    } else if (!destination.empty() && !paths.empty()) {
        struct stat destination_info {};
        if (::stat(destination.c_str(), &destination_info) == 0) {
            bool same_volume = true;
            for (const auto &source : paths) {
                struct stat source_info {};
                if (::stat(source.c_str(), &source_info) != 0
                    || source_info.st_dev != destination_info.st_dev) {
                    same_volume = false;
                    break;
                }
            }
            requested = same_volume
                ? FileDragEffect::Move : FileDragEffect::Copy;
        }
    }
    return file_drag_drop_detail::choose_effect(
        requested, available, fallback);
}

class NativeFileDropTarget {
public:
    explicit NativeFileDropTarget(FileDropTargetOptions options)
        : options_(std::move(options)) {}

    NSDragOperation enter(id<NSDraggingInfo> sender)
    {
        active_ = true;
        source_effects_ = portable_effects(sender.draggingSourceOperationMask);
        std::string error;
        if (!read_paths(sender.draggingPasteboard, paths_, error)) {
            paths_.clear();
            accepted_ = FileDragEffect::None;
            return NSDragOperationNone;
        }
        accepted_ = negotiate(FileDropPhase::Enter, sender);
        return native_effects(accepted_);
    }

    NSDragOperation update(id<NSDraggingInfo> sender)
    {
        if (!active_) return enter(sender);
        source_effects_ = portable_effects(sender.draggingSourceOperationMask);
        accepted_ = negotiate(FileDropPhase::Over, sender);
        return native_effects(accepted_);
    }

    BOOL prepare() const noexcept
    {
        return active_ && accepted_ != FileDragEffect::None;
    }

    BOOL perform(id<NSDraggingInfo> sender)
    {
        if (!active_) return NO;
        source_effects_ = portable_effects(sender.draggingSourceOperationMask);
        std::string error;
        std::vector<std::filesystem::path> refreshed;
        if (!read_paths(sender.draggingPasteboard, refreshed, error)) {
            clear();
            return NO;
        }
        paths_ = std::move(refreshed);
        const auto accepted = negotiate(FileDropPhase::Drop, sender);
        clear();
        return accepted != FileDragEffect::None;
    }

    void leave(id<NSDraggingInfo> sender)
    {
        if (!active_) return;
        static_cast<void>(negotiate(FileDropPhase::Leave, sender));
        clear();
    }

private:
    static bool read_paths(NSPasteboard *pasteboard,
                           std::vector<std::filesystem::path> &paths,
                           std::string &error)
    {
        NSArray *urls = [pasteboard readObjectsForClasses:@[NSURL.class]
            options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
        std::vector<std::filesystem::path> candidates;
        candidates.reserve(urls.count);
        for (id value in urls) {
            if (![value isKindOfClass:NSURL.class]
                || ![(NSURL *)value isFileURL]) continue;
            const char *native = [(NSURL *)value fileSystemRepresentation];
            if (!native) {
                error = "file drop contains an invalid file URL";
                return false;
            }
            candidates.emplace_back(native);
        }
        return file_drag_drop_detail::sanitize_paths(candidates, paths, error);
    }

    FileDragEffect negotiate(FileDropPhase phase, id<NSDraggingInfo> sender)
    {
        const auto available = source_effects_ & options_.allowed_effects;
        if (phase != FileDropPhase::Leave
            && (available == FileDragEffect::None || paths_.empty())) {
            return FileDragEffect::None;
        }
        std::filesystem::path destination;
        const auto point = screen_point(sender);
        if (options_.destination) destination = options_.destination(point);
        if (!options_.handler) return FileDragEffect::None;
        const auto proposed = phase == FileDropPhase::Leave
            ? FileDragEffect::None
            : proposed_effect(available, options_.fallback_effect,
                              paths_, destination);
        if (phase != FileDropPhase::Leave && options_.reject_recursive_drop
            && proposed != FileDragEffect::Link) {
            std::string error;
            if (destination.empty()
                || !file_drag_drop_detail::validate_destination(
                    paths_, destination, error)) {
                return FileDragEffect::None;
            }
        }
        const FileDropEvent event{
            phase,
            std::span<const std::filesystem::path>(paths_),
            std::move(destination),
            source_effects_,
            proposed,
            current_modifiers(),
            point,
        };
        return file_drag_drop_detail::clamp_effect(
            options_.handler(event), available);
    }

    void clear() noexcept
    {
        active_ = false;
        paths_.clear();
        source_effects_ = FileDragEffect::None;
        accepted_ = FileDragEffect::None;
    }

    FileDropTargetOptions options_;
    std::vector<std::filesystem::path> paths_;
    FileDragEffect source_effects_ = FileDragEffect::None;
    FileDragEffect accepted_ = FileDragEffect::None;
    bool active_ = false;
};

} // namespace

namespace mac_file_drop_detail {

std::shared_ptr<NativeFileDropTarget> target_for(NSView *view)
{
    auto *holder = (PBFilerFileDropTargetHolder *)objc_getAssociatedObject(
        view, &drop_target_association_key);
    return holder
        ? std::static_pointer_cast<NativeFileDropTarget>(holder->target)
        : nullptr;
}

NSDragOperation dragging_entered(NSView *view,
                                  id<NSDraggingInfo> sender) noexcept
{
    @try {
        try {
            if (auto target = target_for(view)) return target->enter(sender);
        } catch (...) {}
    } @catch (NSException *) {}
    return NSDragOperationNone;
}

NSDragOperation dragging_updated(NSView *view,
                                  id<NSDraggingInfo> sender) noexcept
{
    @try {
        try {
            if (auto target = target_for(view)) return target->update(sender);
        } catch (...) {}
    } @catch (NSException *) {}
    return NSDragOperationNone;
}

void dragging_exited(NSView *view, id<NSDraggingInfo> sender) noexcept
{
    @try { try { if (auto target = target_for(view)) target->leave(sender); }
           catch (...) {} } @catch (NSException *) {}
}

BOOL prepare_for_drag(NSView *view, id<NSDraggingInfo>) noexcept
{
    @try { try { if (auto target = target_for(view)) return target->prepare(); }
           catch (...) {} } @catch (NSException *) {}
    return NO;
}

BOOL perform_drag(NSView *view, id<NSDraggingInfo> sender) noexcept
{
    @try { try { if (auto target = target_for(view)) return target->perform(sender); }
           catch (...) {} } @catch (NSException *) {}
    return NO;
}

void dragging_ended(NSView *view, id<NSDraggingInfo> sender) noexcept
{
    dragging_exited(view, sender);
}

} // namespace mac_file_drop_detail

struct FileDropTargetRegistration::Impl {
    __weak NSView *view = nil;
    NSArray<NSPasteboardType> *previous_types = nil;
    Class original_class = Nil;
    Class installed_class = Nil;
    bool registered = false;
    std::string error;

    ~Impl() { reset(); }

    void reset() noexcept
    {
        if (!registered) return;
        registered = false;
        NSView *current = view;
        if (!current) return;
        if (![NSThread isMainThread]) {
            error = "drop target must be destroyed on the AppKit UI thread";
            return;
        }
        @try {
            [current unregisterDraggedTypes];
            if (previous_types.count != 0) {
                [current registerForDraggedTypes:previous_types];
            }
            objc_setAssociatedObject(current, &drop_target_association_key,
                                     nil, OBJC_ASSOCIATION_ASSIGN);
            if (object_getClass(current) == installed_class) {
                object_setClass(current, original_class);
            } else {
                error = "AppKit view class changed while drop target was active";
            }
        } @catch (NSException *exception) {
            const char *reason = exception.reason.UTF8String;
            error = reason ? reason : "could not remove the AppKit drop target";
        }
        view = nil;
    }
};

FileDragResult begin_file_drag(const FileDragRequest &request) noexcept
{
    FileDragResult result;
    try {
        std::vector<std::filesystem::path> paths;
        if (!file_drag_drop_detail::sanitize_paths(
                request.paths, paths, result.error)) {
            return result;
        }
        const auto allowed = native_effects(request.allowed_effects);
        if (allowed == NSDragOperationNone) {
            result.error = "file drag has no allowed copy/move/link effect";
            return result;
        }
        if (![NSThread isMainThread]) {
            result.error = "file drag must start on the AppKit UI thread";
            return result;
        }
        if (!request.owner_native_window) {
            result.error = "file drag requires the Slint AppKit NSView";
            return result;
        }

        @autoreleasepool {
            @try {
                NSView *view = (__bridge NSView *)
                    request.owner_native_window;
                if (![view isKindOfClass:NSView.class] || !view.window) {
                    result.error = "file drag owner is not an attached NSView";
                    return result;
                }
                NSEvent *event = drag_origin_event(view.window);
                if (!event) {
                    result.error =
                        "file drag must start during the owner's mouse event";
                    return result;
                }

                const NSPoint location = [view
                    convertPoint:event.locationInWindow fromView:nil];
                NSMutableArray<NSDraggingItem *> *items =
                    [NSMutableArray arrayWithCapacity:paths.size()];
                for (const auto &path : paths) {
                    NSURL *url = file_url(path);
                    if (!url) {
                        result.error = "file drag contains an invalid path";
                        return result;
                    }
                    NSDraggingItem *item = [[NSDraggingItem alloc]
                        initWithPasteboardWriter:url];
                    NSImage *icon = [[NSWorkspace.sharedWorkspace
                        iconForFile:url.path] copy];
                    icon.size = NSMakeSize(32, 32);
                    [item setDraggingFrame:NSMakeRect(
                        location.x - 16, location.y - 16, 32, 32)
                                  contents:icon];
                    [items addObject:item];
                }

                PBFilerFileDraggingSource *source =
                    [[PBFilerFileDraggingSource alloc] init];
                source.allowedOperations = allowed;
                NSDraggingSession *session = [view
                    beginDraggingSessionWithItems:items
                                             event:event
                                            source:source];
                if (!session) {
                    result.error = "AppKit could not start the file drag";
                    return result;
                }
                session.draggingFormation = NSDraggingFormationDefault;

                // Windows DoDragDrop is synchronous and the portable API has
                // the same result contract. AppKit completes asynchronously,
                // so keep servicing its tracking/default modes until the
                // NSDraggingSource completion callback supplies the result.
                NSRunLoop *run_loop = NSRunLoop.currentRunLoop;
                while (!source.isFinished) {
                    @autoreleasepool {
                        NSDate *until = [NSDate
                            dateWithTimeIntervalSinceNow:0.025];
                        const BOOL tracked = [run_loop
                            runMode:NSEventTrackingRunLoopMode
                            beforeDate:until];
                        if (!tracked) {
                            [run_loop runMode:NSDefaultRunLoopMode
                                  beforeDate:until];
                        }
                    }
                }

                if (source.completedOperation == NSDragOperationNone) {
                    result.status = FileDragStatus::Cancelled;
                    return result;
                }
                const auto preferred =
                    file_drag_drop_detail::choose_effect(
                        request.preferred_effect, request.allowed_effects,
                        FileDragEffect::Copy);
                result.effect = portable_effect(
                    source.completedOperation, preferred);
                if (result.effect == FileDragEffect::None) {
                    result.error = "AppKit returned an unsupported drag effect";
                    return result;
                }
                result.status = FileDragStatus::Dropped;
                return result;
            } @catch (NSException *exception) {
                const char *reason = exception.reason.UTF8String;
                result.error = reason ? reason :
                    "AppKit raised an exception while starting file drag";
            }
        }
    } catch (const std::exception &exception) {
        result.error = exception.what();
    } catch (...) {
        result.error = "unexpected exception while starting file drag";
    }
    return result;
}

FileDropDecodeResult decode_slint_file_drop(
    const SlintFileDropInput &input) noexcept
{
    return file_drag_drop_detail::decode_slint_input(input);
}

bool validate_file_drop_destination(
    const std::vector<std::filesystem::path> &sources,
    const std::filesystem::path &destination,
    std::string &error) noexcept
{
    return file_drag_drop_detail::validate_destination(
        sources, destination, error);
}

std::optional<FileDropLogicalPoint> file_drop_point_to_window(
    void *native_window, FileDropPoint point) noexcept
{
    @autoreleasepool {
        @try {
            NSView *view = (__bridge NSView *)native_window;
            if (!view || !view.window) return std::nullopt;
            NSPoint screen = NSMakePoint(point.screen_x, point.screen_y);
            NSPoint window_point = [view.window convertPointFromScreen:screen];
            NSPoint local = [view convertPoint:window_point fromView:nil];
            const CGFloat y = view.isFlipped
                ? local.y : view.bounds.size.height - local.y;
            return FileDropLogicalPoint{
                static_cast<float>(local.x), static_cast<float>(y)};
        } @catch (NSException *) {
            return std::nullopt;
        }
    }
}

FileDropTargetRegistration::FileDropTargetRegistration() noexcept = default;
FileDropTargetRegistration::~FileDropTargetRegistration() = default;
FileDropTargetRegistration::FileDropTargetRegistration(
    FileDropTargetRegistration &&) noexcept = default;
FileDropTargetRegistration &FileDropTargetRegistration::operator=(
    FileDropTargetRegistration &&) noexcept = default;

FileDropTargetRegistration::FileDropTargetRegistration(
    std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

bool FileDropTargetRegistration::valid() const noexcept
{
    return impl_ && impl_->registered;
}

const std::string &FileDropTargetRegistration::error() const noexcept
{
    static const std::string empty;
    return impl_ ? impl_->error : empty;
}

void FileDropTargetRegistration::reset() noexcept
{
    if (impl_) impl_->reset();
}

FileDropTargetRegistration register_file_drop_target(
    void *native_window, FileDropTargetOptions options) noexcept
{
    std::unique_ptr<FileDropTargetRegistration::Impl> impl;
    try {
        impl = std::make_unique<FileDropTargetRegistration::Impl>();
        if (![NSThread isMainThread]) {
            impl->error = "drop target must be registered on the AppKit UI thread";
            return FileDropTargetRegistration(std::move(impl));
        }
        if (!native_window) {
            impl->error = "drop target requires the Slint AppKit NSView";
            return FileDropTargetRegistration(std::move(impl));
        }
        if (!options.handler) {
            impl->error = "drop target requires an event handler";
            return FileDropTargetRegistration(std::move(impl));
        }
        @autoreleasepool {
            @try {
                NSView *view = (__bridge NSView *)native_window;
                if (![view isKindOfClass:NSView.class] || !view.window) {
                    impl->error = "drop target requires an attached NSView";
                    return FileDropTargetRegistration(std::move(impl));
                }
                if (objc_getAssociatedObject(view,
                        &drop_target_association_key)) {
                    impl->error = "NSView already has a pbFiler drop target";
                    return FileDropTargetRegistration(std::move(impl));
                }
                ensure_left_mouse_monitor();
                impl->view = view;
                impl->previous_types = [view.registeredDraggedTypes copy];
                impl->original_class = object_getClass(view);
                impl->installed_class = drop_target_class(
                    impl->original_class, impl->error);
                if (!impl->installed_class) {
                    return FileDropTargetRegistration(std::move(impl));
                }
                auto target = std::make_shared<NativeFileDropTarget>(
                    std::move(options));
                auto *holder = [[PBFilerFileDropTargetHolder alloc] init];
                holder->target = target;
                objc_setAssociatedObject(view, &drop_target_association_key,
                    holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                object_setClass(view, impl->installed_class);
                NSMutableArray<NSPasteboardType> *types =
                    [NSMutableArray arrayWithArray:impl->previous_types ?: @[]];
                if (![types containsObject:NSPasteboardTypeFileURL]) {
                    [types addObject:NSPasteboardTypeFileURL];
                }
                [view registerForDraggedTypes:types];
                impl->registered = true;
            } @catch (NSException *exception) {
                const char *reason = exception.reason.UTF8String;
                impl->error = reason ? reason
                    : "AppKit raised an exception while registering file drops";
                if (impl->view) {
                    objc_setAssociatedObject(impl->view,
                        &drop_target_association_key, nil,
                        OBJC_ASSOCIATION_ASSIGN);
                    if (object_getClass(impl->view) == impl->installed_class) {
                        object_setClass(impl->view, impl->original_class);
                    }
                }
            }
        }
        return FileDropTargetRegistration(std::move(impl));
    } catch (const std::exception &exception) {
        if (impl) {
            impl->error = exception.what();
            return FileDropTargetRegistration(std::move(impl));
        }
    } catch (...) {
        if (impl) {
            impl->error = "unexpected exception while registering file drops";
            return FileDropTargetRegistration(std::move(impl));
        }
    }
    return {};
}

} // namespace pbfiler::platform
