// Monitor windows for outputs besides Program (see monitor_window.h).
//
// SPDX-License-Identifier: MPL-2.0
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <memory>

#include "engined/engine.h"
#include "engined/monitor_window.h"

typedef id<MTLDevice> MetalDeviceRef;
typedef id<CAMetalDrawable> DrawableRef;
typedef id<MTLCommandBuffer> CommandBufferRef;

@interface EngineMonitorView : NSView
@end

@implementation EngineMonitorView
- (CALayer*)makeBackingLayer {
    return [CAMetalLayer layer];
}
- (BOOL)wantsUpdateLayer {
    return YES;
}
@end

namespace engine {

namespace {

constexpr CGFloat kSlotWidth = 480, kSlotHeight = 270, kGap = 12, kMargin = 20;

// One entry per slot; a closed window frees its slot (weak references).
NSPointerArray* slots() {
    static NSPointerArray* s = [NSPointerArray weakObjectsPointerArray];
    return s;
}

}  // namespace

void place_monitor_window(NSWindow* window, uint32_t width, uint32_t height) {
    const CGFloat scale = std::min(kSlotWidth / width, kSlotHeight / height);
    window.contentAspectRatio = NSMakeSize(width, height);
    [window setContentSize:NSMakeSize(std::round(width * scale), std::round(height * scale))];

    NSPointerArray* s = slots();
    [s compact];
    NSUInteger slot = 0;
    while (slot < s.count && [s pointerAtIndex:slot] != nullptr && [s pointerAtIndex:slot] != (__bridge void*)window)
        ++slot;
    if (slot == s.count) [s addPointer:(__bridge void*)window];
    else [s replacePointerAtIndex:slot withPointer:(__bridge void*)window];

    // Right to left along the bottom, so Program (top right) stays clear.
    const NSRect vis = NSScreen.mainScreen.visibleFrame;
    const CGFloat right = NSMaxX(vis) - kMargin - slot * (kSlotWidth + kGap);
    [window setFrameOrigin:NSMakePoint(right - window.frame.size.width, NSMinY(vis) + kMargin)];
}

namespace {

class MetalMonitorWindow final : public MonitorWindow {
public:
    MetalMonitorWindow(Engine& engine, const std::string& title, uint32_t width, uint32_t height) : engine_(engine) {
        const NSRect frame = NSMakeRect(0, 0, kSlotWidth, kSlotHeight);
        window_ = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable |
                                                        NSWindowStyleMaskMiniaturizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
        window_.releasedWhenClosed = NO;
        window_.backgroundColor = NSColor.blackColor;
        window_.title = @(title.c_str());
        view_ = [[EngineMonitorView alloc] initWithFrame:frame];
        view_.wantsLayer = YES;
        CAMetalLayer* layer = (CAMetalLayer*)view_.layer;
        layer.device = (__bridge MetalDeviceRef)engine_.device().native_device();
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;  // written by the convert compute pass
        layer.contentsGravity = kCAGravityResizeAspect;
        layer.drawableSize = CGSizeMake(width, height);
        layer.displaySyncEnabled = NO;  // the output's clock paces it, not this screen
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        layer.colorspace = srgb;
        CGColorSpaceRelease(srgb);
        window_.contentView = view_;
        place_monitor_window(window_, width, height);
        [window_ orderFront:nil];
    }

    ~MetalMonitorWindow() override {
        engine_.device().wait_idle();
        if (drawable_id_ != rhi::kNoTexture) engine_.device().destroy_texture(drawable_id_);
        [window_ close];
    }

    void encode(rhi::CommandList& cmd, rhi::TextureId composite) override {
        // nextDrawable blocks once every drawable is queued for the screen,
        // which would stall the output's clock: skip a frame instead.
        if (!window_.visible || pending_->load() >= kMaxPending) return;
        DrawableRef drawable = [(CAMetalLayer*)view_.layer nextDrawable];
        if (!drawable) return;
        pending_->fetch_add(1);
        std::shared_ptr<std::atomic<int>> pending = pending_;
        [drawable addPresentedHandler:^(id<MTLDrawable>) { pending->fetch_sub(1); }];
        MTL::Texture* target = (__bridge MTL::Texture*)drawable.texture;
        if (drawable_id_ == rhi::kNoTexture) drawable_id_ = engine_.device().wrap_external(target);
        else engine_.device().set_external(drawable_id_, target);
        cmd.convert_to_bgra8(composite, drawable_id_);
        [(__bridge CommandBufferRef)engine_.device().current_command_buffer() presentDrawable:drawable];
    }

private:
    static constexpr int kMaxPending = 2;
    Engine& engine_;
    std::shared_ptr<std::atomic<int>> pending_ = std::make_shared<std::atomic<int>>(0);
    NSWindow* window_ = nil;
    EngineMonitorView* view_ = nil;
    rhi::TextureId drawable_id_ = rhi::kNoTexture;
};

bool g_enabled = true;

}  // namespace

void MonitorWindow::set_enabled(bool enabled) {
    g_enabled = enabled;
}

std::unique_ptr<MonitorWindow> MonitorWindow::open(Engine& engine, const std::string& title, uint32_t width,
                                                   uint32_t height) {
    if (!g_enabled) return nullptr;
    return std::make_unique<MetalMonitorWindow>(engine, title, width, height);
}

}  // namespace engine
