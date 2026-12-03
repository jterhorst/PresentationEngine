// What is on air: background, live slide, fixtures and any running transition.
// Mutated only by apply(), which runs at a frame edge on the render thread.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <array>
#include <cstdint>

#include "core/clock.h"
#include "core/command_queue.h"
#include "core/document_index.h"

namespace engine {

enum class TransitionKind : uint8_t { Cut, Dissolve };

struct TransitionChoice {
    TransitionKind kind = TransitionKind::Cut;
    Nanos duration = 0;
    v1::Easing easing = v1::EASING_UNSPECIFIED;
};

// "core" provides cut and dissolve; anything else falls back to dissolve for now.
TransitionChoice to_transition(const v1::TransitionSpec& spec);

// A command resolved against a loaded document, small and trivially copyable
// so it crosses the SPSC queue without allocating.
struct LiveCommand {
    enum class Kind : uint8_t { LoadDocument, TakeSlide, Retake, ClearLayer, ShowFixture, DismissFixture, SetBackground };
    Kind kind = Kind::TakeSlide;
    const DocumentIndex* document = nullptr;  // LoadDocument; must outlive its use (owned by the control side)
    uint32_t index = 0;                       // slide index (TakeSlide) or fixture index
    const v1::Background* background = nullptr; // SetBackground; owned by the control side, outlives its use
    v1::LayerTarget layer = v1::LAYER_TARGET_UNSPECIFIED;
    bool has_transition_override = false;
    TransitionChoice transition;
};

using CommandQueue = SpscQueue<LiveCommand, 256>;

constexpr uint32_t kMaxFixtures = 32;
constexpr uint32_t kNone = UINT32_MAX;

// Each layer remembers the document revision it came from. Loading a new
// revision never re-displays: the live slide keeps rendering the version it
// was taken with and is flagged stale if the new revision changed it, until
// Retake (CONTRACTS.md, "Documents and revisions").
struct LiveState {
    const DocumentIndex* document = nullptr;     // current revision: new takes come from here
    uint64_t state_revision = 0;

    const v1::Background* background = nullptr;  // nullptr = none
    const DocumentIndex* background_doc = nullptr; // owner of `background`, if a document
    Nanos background_set_at = 0;

    uint32_t slide = kNone;                      // index into slide_doc->slides
    const DocumentIndex* slide_doc = nullptr;
    bool slide_stale = false;
    Nanos slide_taken_at = 0;

    uint32_t previous_slide = kNone;             // outgoing side of a running transition
    const DocumentIndex* previous_doc = nullptr;
    // When the take also changed the background, it dissolves with the slide.
    bool background_in_transition = false;
    const v1::Background* previous_background = nullptr;
    const DocumentIndex* previous_background_doc = nullptr;
    Nanos transition_start = 0;
    TransitionChoice transition;

    std::array<uint32_t, kMaxFixtures> fixtures{};  // indices into `document`
    std::array<Nanos, kMaxFixtures> fixture_shown_at{};
    uint32_t fixture_count = 0;

    // True if any layer still renders from `doc` (so it can't be released yet).
    bool references(const DocumentIndex* doc) const {
        return doc == document || doc == slide_doc || doc == previous_doc || doc == background_doc ||
               doc == previous_background_doc;
    }

    // Applies one command at frame edge `edge`. Returns false if it was rejected.
    bool apply(const LiveCommand& c, Nanos edge);

    // Drains the queue at a frame edge. No allocation, no locks.
    uint32_t apply_pending(CommandQueue& queue, Nanos edge);

    bool transition_running(Nanos t) const;
    float transition_progress(Nanos t) const;  // eased, 0..1

private:
    void take(uint32_t slide_index, const TransitionChoice* override_choice, Nanos edge);
    void load(const DocumentIndex* doc);
    void clear(v1::LayerTarget layer, Nanos edge, const TransitionChoice* override_choice);
    void show_fixture(uint32_t fixture, Nanos edge);
    void dismiss_fixture(uint32_t fixture);
};

}  // namespace engine
