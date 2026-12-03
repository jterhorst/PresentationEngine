// Screen output: a borderless fullscreen window on a chosen display, or a
// normal window ("Program") when no display is chosen or it's the main one.
// Paced by the display's link; the composite is converted straight into the
// CAMetalLayer drawable.
//
// SPDX-License-Identifier: MPL-2.0
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "core/frames_in_flight.h"
#include "engined/engine.h"
#include "engined/monitor_window.h"
#include "engined/output.h"

// Inside engine::Output, `id` names the member function; spell the ObjC types here.
typedef id<MTLDevice> MetalDeviceRef;
typedef id<CAMetalDrawable> DrawableRef;
typedef id<MTLCommandBuffer> CommandBufferRef;

namespace engine {
class ScreenOutput;
}

@interface EngineScreenView : NSView
@end

@implementation EngineScreenView
- (CALayer*)makeBackingLayer {
    return [CAMetalLayer layer];
}
- (BOOL)wantsUpdateLayer {
    return YES;
}
@end

@interface EngineScreenTicker : NSObject
@property(nonatomic, assign) engine::ScreenOutput* output;
- (void)tick:(CADisplayLink*)link;
@end

namespace engine {

namespace {

NSScreen* screen_for_uuid(const std::string& uuid) {
    if (uuid.empty()) return nil;
    for (NSScreen* s in NSScreen.screens) {
        NSNumber* n = s.deviceDescription[@"NSScreenNumber"];
        CFUUIDRef u = CGDisplayCreateUUIDFromDisplayID(n.unsignedIntValue);
        if (!u) continue;
        CFStringRef str = CFUUIDCreateString(nullptr, u);
        const bool match = [(__bridge NSString*)str caseInsensitiveCompare:@(uuid.c_str())] == NSOrderedSame;
        CFRelease(str);
        CFRelease(u);
        if (match) return s;
    }
    return nil;
}

struct FrameDone {
    FramesInFlight* in_flight = nullptr;
    Engine* engine = nullptr;
    const std::string* output_id = nullptr;
    std::array<Output::PreviewWrite, 4> previews{};
    int preview_count = 0;
};

}  // namespace

class ScreenOutput final : public Output {
public:
    ScreenOutput(Engine& e, const v1::OutputConfig& c) : Output(e, c) {
        for (auto& d : done_) d = FrameDone{&in_flight_, &engine_, &config_.id(), {}, 0};
    }
    ~ScreenOutput() override { stop(); }

    bool start(std::string& error) override {
        NSScreen* screen = screen_for_uuid(config_.screen().display_uuid());
        const bool fullscreen = screen && screen != NSScreen.mainScreen;
        NSRect frame = fullscreen ? screen.frame : NSMakeRect(0, 0, 960, 540);
        const NSWindowStyleMask style = fullscreen ? NSWindowStyleMaskBorderless
                                                   : NSWindowStyleMaskTitled | NSWindowStyleMaskResizable |
                                                         NSWindowStyleMaskMiniaturizable;
        window_ = [[NSWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
        window_.releasedWhenClosed = NO;
        window_.backgroundColor = NSColor.blackColor;
        window_.title = @((config_.name().empty() ? id() : config_.name()).c_str());
        // Program keeps the big window top right; any other windowed screen
        // (a video wall without its display) joins the monitor row.
        const bool monitor = !fullscreen && id() != "program";
        if (fullscreen) {
            window_.level = NSMainMenuWindowLevel + 1;
            window_.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary;
            [window_ setFrame:screen.frame display:YES];
        } else if (!monitor) {
            window_.contentAspectRatio = NSMakeSize(desc_.width, desc_.height);
        }
        view_ = [[EngineScreenView alloc] initWithFrame:frame];
        view_.wantsLayer = YES;
        CAMetalLayer* layer = (CAMetalLayer*)view_.layer;
        layer.device = (__bridge MetalDeviceRef)engine_.device().native_device();
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;  // written by the convert compute pass
        layer.contentsGravity = kCAGravityResizeAspect;
        layer.drawableSize = CGSizeMake(desc_.width, desc_.height);
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        layer.colorspace = srgb;
        CGColorSpaceRelease(srgb);
        window_.contentView = view_;
        if (monitor) {
            place_monitor_window(window_, desc_.width, desc_.height);
        } else if (!fullscreen) {
            NSRect vis = NSScreen.mainScreen.visibleFrame;  // top-right, out of the way of the UI
            [window_ setFrameTopLeftPoint:NSMakePoint(NSMaxX(vis) - frame.size.width - 20, NSMaxY(vis) - 20)];
        }
        [window_ orderFront:nil];

        ticker_ = [[EngineScreenTicker alloc] init];
        ticker_.output = this;
        link_ = [view_ displayLinkWithTarget:ticker_ selector:@selector(tick:)];
        [link_ addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        state = v1::DEVICE_STATE_RUNNING;
        message = fullscreen ? "fullscreen" : "window";
        (void)error;
        return true;
    }

    void stop() override {
        if (link_) [link_ invalidate];
        link_ = nil;
        ticker_.output = nullptr;
        ticker_ = nil;
        engine_.device().wait_idle();
        if (window_) [window_ close];
        window_ = nil;
        view_ = nil;
        if (drawable_id_ != rhi::kNoTexture) engine_.device().destroy_texture(drawable_id_);
        drawable_id_ = rhi::kNoTexture;
        state = v1::DEVICE_STATE_DISABLED;
    }

    void tick() {
        uint64_t frame_id;
        if (!in_flight_.try_begin(frame_id)) {  // GPU behind: skip, never wait
            ++frames_dropped;
            return;
        }
        CAMetalLayer* layer = (CAMetalLayer*)view_.layer;
        DrawableRef drawable = [layer nextDrawable];
        if (!drawable) {
            in_flight_.complete(frame_id);
            ++frames_dropped;
            return;
        }
        MTL::Texture* target = (__bridge MTL::Texture*)drawable.texture;
        if (drawable_id_ == rhi::kNoTexture) drawable_id_ = engine_.device().wrap_external(target);
        else engine_.device().set_external(drawable_id_, target);

        const Nanos now = engine_.clock().now();
        rhi::CommandList& cmd = engine_.device().begin_frame();
        engine_.render(*this, now, cmd);
        // A slot per frame in flight: no allocation per frame. The slot is
        // reused only after complete(), which runs last in the handler.
        FrameDone* done = &done_[in_flight_.slot(frame_id)];
        done->preview_count = encode_previews(cmd, now, done->previews);
        cmd.convert_to_bgra8(compositor_->composite(), drawable_id_);
        CommandBufferRef cb = (__bridge CommandBufferRef)engine_.device().current_command_buffer();
        [cb presentDrawable:drawable];
        engine_.device().end_frame(
            [](void* ctx) {
                auto* d = static_cast<FrameDone*>(ctx);
                d->engine->post_previews(*d->output_id, d->previews, d->preview_count);
                d->in_flight->complete(0);
            },
            done);
        engine_.after_frame();
    }

private:
    NSWindow* window_ = nil;
    EngineScreenView* view_ = nil;
    EngineScreenTicker* ticker_ = nil;
    CADisplayLink* link_ = nil;
    FramesInFlight in_flight_{3};
    std::array<FrameDone, 3> done_;
    rhi::TextureId drawable_id_ = rhi::kNoTexture;
};

std::unique_ptr<Output> make_screen_output(Engine& engine, const v1::OutputConfig& config) {
    return std::make_unique<ScreenOutput>(engine, config);
}

}  // namespace engine

@implementation EngineScreenTicker
- (void)tick:(CADisplayLink*)link {
    if (self.output) self.output->tick();
}
@end
