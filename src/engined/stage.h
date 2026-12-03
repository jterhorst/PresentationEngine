// Stage outputs: a StageLayout from the document instead of the live layer
// stack (output.proto StageContent). Text with bindings is expanded when
// what's live changes, never per frame, and rasterized on a background queue:
// the frame never waits on text layout, so a take can't cost the program
// output a frame. Until new text is ready the element keeps showing its
// previous text. Textures are cached by their exact content, so stepping
// back and forth reuses them.
//
// Engine thread only, except the rasterization jobs.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "core/live_state.h"
#include "core/resolve.h"
#include "render/seams.h"
#include "rhi/rhi.h"

namespace engine {

class StageRenderer {
public:
    StageRenderer(rhi::Device& device, TextRasterizer& text);
    ~StageRenderer();
    StageRenderer(const StageRenderer&) = delete;
    StageRenderer& operator=(const StageRenderer&) = delete;

    // The view for output `output_id` showing layout `layout_id`, brought up to
    // date with what's live. `scale` is output pixels per canvas unit.
    const StageView& update(const std::string& output_id, const std::string& layout_id, const LiveState& state,
                            double scale);

    // Starts rasterizing ahead of a take, so the text is usually ready by the frame that shows it.
    void prewarm(const std::string& layout_id, const DocumentIndex& doc, uint32_t slide, double scale);

    void forget(const std::string& output_id) { views_.erase(output_id); }

    // Blocks until queued rasterization finishes and uploads it (tests and shutdown).
    void wait_idle();

private:
    struct Entry {
        StageView view;
        // What the view was built from. Revisions, not pointers: a freed index's
        // address can come back for a newer revision.
        std::string layout_id;
        uint64_t document_revision = UINT64_MAX;  // layout source (current revision)
        uint64_t slide_revision = UINT64_MAX;
        uint32_t slide = kNone;
        double scale = 0;
        bool dirty = false;  // new text arrived: rebuild
    };
    struct Texture {
        rhi::TextureId id = rhi::kNoTexture;
        uint64_t last_used = 0;
    };
    // Finished jobs, handed from the background queue to the engine thread.
    struct Inbox {
        std::mutex mu;
        std::vector<std::pair<std::string, HalfBitmap>> done;  // key -> bitmap (empty on failure)
        std::atomic<bool> any{false};
        std::atomic<int> in_flight{0};
    };

    void build(Entry& e, const v1::StageLayout& layout, const DocumentIndex* slide_doc, uint32_t slide,
               const StageView& previous);
    // The texture for this text, or kNoResource while it rasterizes (a job is queued).
    uint32_t texture_for(const v1::Element& element, const v1::TextElement& text, double scale, bool& pending);
    void drain();
    void evict();

    rhi::Device& device_;
    TextRasterizer& text_;
    std::shared_ptr<Inbox> inbox_ = std::make_shared<Inbox>();
    std::map<std::string, Entry> views_;       // by output id
    std::map<std::string, Texture> textures_;  // by layout element + size + expanded text
    std::set<std::string> queued_;
    uint64_t generation_ = 0;
};

// The layout `id` in `doc`, or nullptr.
const v1::StageLayout* find_stage_layout(const DocumentIndex& doc, const std::string& id);

}  // namespace engine
