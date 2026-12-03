// Text bindings (CONTRACTS.md section 3): "{source|format}" inside text runs,
// filled from live state. Prototype scope: the slide and presentation
// sources stage displays need; clock, timers and plugin values come later
// and render as empty text until then.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <string>
#include <string_view>

#include "engine/v1/document.pb.h"

namespace engine {

struct BindingContext {
    const v1::Slide* current = nullptr;  // nullptr: nothing live
    const v1::Slide* next = nullptr;
    std::string_view presentation_name;
};

// Every text box of the slide, joined with line breaks (bindings left as typed).
std::string slide_text(const v1::Slide& slide);

std::string expand_bindings(std::string_view text, const BindingContext& ctx);

// True if any run holds a binding. RTF bindings are not supported yet.
bool has_bindings(const v1::TextElement& text);

// A copy with every run's bindings expanded; each run keeps its style. Slide
// text bindings split the run so the slide's emphasis (bold, italic, underline and its kind,
// caps, color, a different font) carries over on top of the run's style.
// Empty runs are dropped.
v1::TextElement with_bindings_expanded(const v1::TextElement& text, const BindingContext& ctx);

}  // namespace engine
