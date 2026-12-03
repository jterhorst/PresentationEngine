// The engine: documents, live state, outputs, previews and thumbnails.
//
// Prototype threading: one engine thread (the main thread) owns all of this.
// Outputs render on it when their clock ticks; the protocol server's IO
// thread posts decoded messages to it. Splitting control from rendering is
// the first Phase 1 hardening step; the per-frame counters already measure
// only the frame itself.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "core/clock.h"
#include "core/live_state.h"
#include "engine/v1/command.pb.h"
#include "engine/v1/common.pb.h"
#include "engine/v1/output.pb.h"
#include "engined/module_host.h"
#include "engined/output.h"
#include "engined/stage.h"
#include "render/resources.h"
#include "rhi_metal/metal_device.h"

namespace engine {

// Told about changes after frames, on the engine thread.
class EngineListener {
public:
    virtual ~EngineListener() = default;
    virtual void live_state_changed() = 0;
    virtual void preview_ready(Output& output, const PreviewPool& pool, uint32_t surface_id) = 0;
    virtual void outputs_changed() = 0;
};

class Engine {
public:
    Engine(rhi_metal::MetalDevice& device, TextRasterizer& text, ImageDecoder& images, const Clock& clock);
    ~Engine();

    rhi_metal::MetalDevice& device() { return device_; }
    const Clock& clock() const { return clock_; }
    ModuleHost& modules() { return modules_; }
    void set_listener(EngineListener* l) { listener_ = l; }

    // ---- Documents ----
    // Validates, prepares GPU resources and queues the revision; it goes live
    // at the next frame edge. Fails with MEDIA_MISSING / INVALID_ARGUMENT.
    bool load_document(v1::Document document, v1::Error& error);
    const DocumentIndex* current_document() const { return docs_.empty() ? nullptr : docs_.back().get(); }
    uint64_t document_revision() const { return revision_; }

    // ---- Live control ----
    bool command(const v1::Command& command, v1::Error& error);
    const LiveState& state() const { return state_; }

    // ---- Outputs ----
    // Replaces the I/O configuration; outputs that can't start report ERROR.
    void configure(const v1::IoConfigure& io);
    const v1::IoConfigure& io() const { return io_; }
    const std::vector<std::unique_ptr<Output>>& outputs() const { return outputs_; }
    Output* find_output(const std::string& id);

    // Called by an output at its tick: apply commands at the edge, resolve,
    // composite into the output's target. Counts the frame's work.
    void render(Output& output, Nanos t, rhi::CommandList& cmd);
    // Called after a frame was submitted: release old revisions, tell the listener.
    void after_frame();
    void notify_preview(Output& output, PreviewPool* pool, int index);
    // Any thread (GPU completion): previews written by a finished frame.
    void post_previews(const std::string& output_id, const std::array<Output::PreviewWrite, 4>& writes, int count);
    void notify_outputs_changed();

    // ---- Thumbnails ----
    // Renders one slide of the current revision offscreen, as PNG.
    bool thumbnail_png(const std::string& presentation_id, const std::string& slide_id, uint32_t max_w,
                       uint32_t max_h, std::vector<uint8_t>& png, uint32_t& w, uint32_t& h);

    FrameCounters& counters() { return counters_; }

private:
    void retire_documents();

    rhi_metal::MetalDevice& device_;
    TextRasterizer& text_;
    ImageDecoder& images_;
    const Clock& clock_;
    ModuleHost modules_;
    EngineListener* listener_ = nullptr;

    std::vector<std::unique_ptr<DocumentIndex>> docs_;  // oldest first; back() is current
    uint64_t revision_ = 0;
    std::deque<std::unique_ptr<v1::Background>> operator_backgrounds_;
    CommandQueue queue_;
    LiveState state_;
    uint64_t published_revision_ = 0;
    bool outputs_dirty_ = false;

    v1::IoConfigure io_;
    std::vector<std::unique_ptr<Output>> outputs_;
    std::unique_ptr<DeviceResourceSizes> sizes_;
    FrameCounters counters_;

    struct Thumbnailer;
    std::unique_ptr<Thumbnailer> thumbs_;
    StageRenderer stage_;
};

}  // namespace engine
