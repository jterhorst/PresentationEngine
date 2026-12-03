// An output: a destination with its own size, rate and clock. Screens and SDI
// differ only in how a finished frame leaves (architecture.md, "Video I/O").
// Each output owns a compositor and render list; all outputs share the
// engine's live state, so they agree on what is live.
//
// Everything here runs on the engine thread (the main thread in this
// prototype) except where noted.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "core/clock.h"
#include "core/resolve.h"
#include "engine/v1/output.pb.h"
#include "render/compositor.h"

typedef struct __IOSurface* IOSurfaceRef;

namespace engine {

class Engine;

// Downscaled previews for UI clients, shared by every subscriber asking for
// the same size. Surfaces are global IOSurfaces: a local client looks them up
// by id (prototype transport for "preview.iosurface" over the Unix socket).
struct PreviewPool {
    static constexpr int kSurfaces = 3;
    uint32_t width = 0, height = 0;
    uint32_t max_fps = 30;
    uint32_t subscribers = 0;
    std::array<IOSurfaceRef, kSurfaces> surfaces{};
    std::array<uint32_t, kSurfaces> textures{};
    int next = 0;
    Nanos last_ns = -1'000'000'000'000;
    uint64_t frames = 0;
};

class Output {
public:
    Output(Engine& engine, const v1::OutputConfig& config);
    virtual ~Output();
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    const v1::OutputConfig& config() const { return config_; }
    const std::string& id() const { return config_.id(); }
    const OutputDesc& desc() const { return desc_; }
    FrameRate rate() const { return rate_; }
    Compositor& compositor() { return *compositor_; }
    RenderList& list() { return list_; }

    virtual bool start(std::string& error) = 0;
    virtual void stop() = 0;

    // Fill + key: the output carries alpha, so its previews keep it too.
    bool keyed() const { return config_.has_sdi() && config_.sdi().key_mode() == v1::KEY_MODE_EXTERNAL; }

    v1::OutputStatus status() const;
    v1::OutputHealth health() const;

    // Preview subscriptions (size buckets). Returns the pool's actual size.
    PreviewPool* subscribe_preview(uint32_t max_w, uint32_t max_h, uint32_t max_fps);
    void unsubscribe_preview(PreviewPool* pool);
    bool has_previews() const { return !previews_.empty(); }
    bool owns(const PreviewPool* pool) const {
        for (const auto& p : previews_)
            if (p.get() == pool) return true;
        return false;
    }

    // Called inside a frame after compositing: renders due previews. Returns
    // the pool + surface index written, or nullptr.
    struct PreviewWrite {
        PreviewPool* pool = nullptr;
        int index = 0;
    };
    int encode_previews(rhi::CommandList& cmd, Nanos now, std::array<PreviewWrite, 4>& out);

    // Health bookkeeping (engine thread).
    void note_frame(Nanos now);
    uint64_t frames_dropped = 0;
    uint64_t frames_repeated = 0;
    uint32_t buffer_depth = 0;
    v1::GenlockState genlock = v1::GENLOCK_STATE_NOT_USED;
    v1::DeviceState state = v1::DEVICE_STATE_STARTING;
    std::string message;

protected:
    Engine& engine_;
    v1::OutputConfig config_;
    OutputDesc desc_;
    FrameRate rate_;
    std::unique_ptr<Compositor> compositor_;
    RenderList list_;
    std::vector<std::unique_ptr<PreviewPool>> previews_;

    uint64_t frames_rendered_ = 0;
    Nanos fps_window_start_ = 0;
    uint32_t fps_window_frames_ = 0;
    double measured_fps_ = 0;
};

// Factories (screen_output.mm, module_output.cpp).
std::unique_ptr<Output> make_screen_output(Engine& engine, const v1::OutputConfig& config);
std::unique_ptr<Output> make_module_output(Engine& engine, const v1::OutputConfig& config);
// Pulls status from a module output's device (genlock, drops, depth); no-op for others.
void refresh_module_status(Output& output);

}  // namespace engine
