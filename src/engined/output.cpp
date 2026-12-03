// SPDX-License-Identifier: MPL-2.0
#include "engined/output.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>

#include <algorithm>

#include "engined/engine.h"

namespace engine {

namespace {

IOSurfaceRef make_global_surface(uint32_t w, uint32_t h) {
    CFMutableDictionaryRef d =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    auto num = [&](CFStringRef key, int32_t v) {
        CFNumberRef n = CFNumberCreate(nullptr, kCFNumberSInt32Type, &v);
        CFDictionarySetValue(d, key, n);
        CFRelease(n);
    };
    num(kIOSurfaceWidth, static_cast<int32_t>(w));
    num(kIOSurfaceHeight, static_cast<int32_t>(h));
    num(kIOSurfaceBytesPerElement, 4);
    num(kIOSurfaceBytesPerRow, static_cast<int32_t>(w * 4));
    num(kIOSurfacePixelFormat, 'BGRA');
    // Prototype preview transport: global surfaces, looked up by id from the
    // UI process. The contract's XPC transport passes mach ports instead.
    CFDictionarySetValue(d, CFSTR("IOSurfaceIsGlobal"), kCFBooleanTrue);
    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    return s;
}

}  // namespace

Output::Output(Engine& engine, const v1::OutputConfig& config) : engine_(engine), config_(config) {
    const auto& m = config.mode();
    desc_.width = m.size().width() ? m.size().width() : 1920;
    desc_.height = m.size().height() ? m.size().height() : 1080;
    rate_ = m.frame_rate().num() > 0 && m.frame_rate().den() > 0 ? FrameRate{m.frame_rate().num(), m.frame_rate().den()}
                                                                 : kRate5994;
    compositor_ = std::make_unique<Compositor>(engine.device(), desc_);
    list_.passes.reserve(8);
    list_.draws.reserve(256);
}

Output::~Output() {
    for (auto& p : previews_) {
        for (int i = 0; i < PreviewPool::kSurfaces; ++i) {
            engine_.device().destroy_texture(p->textures[i]);
            if (p->surfaces[i]) CFRelease(p->surfaces[i]);
        }
    }
}

v1::OutputStatus Output::status() const {
    v1::OutputStatus s;
    s.set_output_id(id());
    s.set_state(state);
    s.set_message(message);
    s.set_genlock(genlock);
    return s;
}

v1::OutputHealth Output::health() const {
    v1::OutputHealth h;
    h.set_output_id(id());
    h.set_measured_fps(measured_fps_);
    h.set_frames_rendered(frames_rendered_);
    h.set_frames_dropped(frames_dropped);
    h.set_frames_repeated(frames_repeated);
    h.set_buffer_depth(buffer_depth);
    h.set_genlock(genlock);
    return h;
}

void Output::note_frame(Nanos now) {
    if (frames_rendered_ == 0) fps_window_start_ = now;  // measure from the first frame, not engine start
    ++frames_rendered_;
    ++fps_window_frames_;
    if (now - fps_window_start_ >= kNanosPerSecond) {
        measured_fps_ = fps_window_frames_ * 1e9 / static_cast<double>(now - fps_window_start_);
        fps_window_start_ = now;
        fps_window_frames_ = 0;
    }
}

PreviewPool* Output::subscribe_preview(uint32_t max_w, uint32_t max_h, uint32_t max_fps) {
    // One pool per size bucket: fit the output's aspect, even sizes.
    const double aspect = static_cast<double>(desc_.width) / desc_.height;
    if (!max_w) max_w = 640;
    if (!max_h) max_h = static_cast<uint32_t>(max_w / aspect);
    uint32_t w = std::min<uint32_t>(max_w, static_cast<uint32_t>(max_h * aspect));
    w = std::clamp<uint32_t>(w, 64, desc_.width) & ~1u;
    const uint32_t h = static_cast<uint32_t>(w / aspect) & ~1u;
    for (auto& p : previews_)
        if (p->width == w && p->height == h) {
            ++p->subscribers;
            p->max_fps = std::max(p->max_fps, max_fps ? max_fps : 30u);
            return p.get();
        }
    auto p = std::make_unique<PreviewPool>();
    p->width = w;
    p->height = h;
    p->max_fps = max_fps ? max_fps : 30;
    p->subscribers = 1;
    for (int i = 0; i < PreviewPool::kSurfaces; ++i) {
        p->surfaces[i] = make_global_surface(w, h);
        p->textures[i] = engine_.device().create_iosurface_texture(p->surfaces[i], w, h);
    }
    previews_.push_back(std::move(p));
    return previews_.back().get();
}

void Output::unsubscribe_preview(PreviewPool* pool) {
    auto it = std::find_if(previews_.begin(), previews_.end(), [&](auto& p) { return p.get() == pool; });
    if (it == previews_.end() || --(*it)->subscribers > 0) return;
    // Hiding every preview of an output stops its preview cost entirely.
    engine_.device().wait_idle();
    for (int i = 0; i < PreviewPool::kSurfaces; ++i) {
        engine_.device().destroy_texture((*it)->textures[i]);
        if ((*it)->surfaces[i]) CFRelease((*it)->surfaces[i]);
    }
    previews_.erase(it);
}

int Output::encode_previews(rhi::CommandList& cmd, Nanos now, std::array<PreviewWrite, 4>& out) {
    int n = 0;
    for (auto& p : previews_) {
        if (n == static_cast<int>(out.size())) break;
        if (now - p->last_ns < kNanosPerSecond / p->max_fps) continue;
        p->last_ns = now;
        cmd.convert_to_bgra8(compositor_->composite(), p->textures[p->next], keyed());
        out[n++] = {p.get(), p->next};
        p->next = (p->next + 1) % PreviewPool::kSurfaces;
        ++p->frames;
    }
    return n;
}

}  // namespace engine
