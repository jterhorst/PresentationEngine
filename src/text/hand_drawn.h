// Hand-drawn underline strokes (spec: docs/specs/2026-11-29-hand-drawn-underline-design.md).
// Portable geometry: the platform text seam draws what this returns. The same
// seed and style always give the same strokes.
//
// Stability guarantee: the style (brush or double pass) comes from the phrase's
// normalized text (case-folded, whitespace collapsed and trimmed) and its ordinal
// among equal phrases in the element, so the same normalized phrase with the same
// ordinal gets the same style in every output. The per-line jitter comes from a
// per-piece seed and may differ when wrapping differs between outputs. A phrase
// repeated across text boxes that a stage output joins into one element can get a
// different ordinal there, and so a different style. Likewise a phrase broken by an RTF `\line` is one span
// in the program output but two on stage outputs (they split it), so its ordinals and styles can differ there.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace engine::text {

// Stroke space: x along the words from their start, y up from the stroke's baseline.
struct Point {
    double x = 0, y = 0;
};

enum class HandDrawnStyle { Brush, DoublePass };

struct HandDrawnStroke {
    bool filled = false;  // true: `points` is a closed outline; false: a round-capped polyline `width` wide
    double width = 0;
    std::vector<Point> points;
};

// The phrase as it is hashed: every run of whitespace (space, tab, U+00A0, newline, U+2028) is one ASCII
// space, the ends are trimmed, and ASCII letters are lowercased. The platform seam case-folds the rest
// (Unicode-aware) before calling this, so this is the one place the whitespace rule lives. Any seam must
// case-fold exactly as CFStringFold(kCFCompareCaseInsensitive) does, or non-ASCII phrases seed differently.
std::string normalized_phrase(std::string_view phrase);

// Seed for one line piece of a phrase: its text, its ordinal among hand-drawn
// phrases with the same text in the element, and which line piece this is.
uint64_t hand_drawn_seed(std::string_view phrase, int ordinal, int piece);

HandDrawnStyle hand_drawn_style(uint64_t seed);

// What a platform seam needs for one hand-drawn span: one style for the whole phrase and a seed per line piece.
struct HandDrawnPlan {
    HandDrawnStyle style = HandDrawnStyle::Brush;
    std::string phrase;  // normalized
    int ordinal = 0;
    uint64_t seed_for_piece(int piece) const { return hand_drawn_seed(phrase, ordinal, piece); }
};

// `span_text` is the span's text, already case-folded by the seam; `ordinal` counts spans with the same
// normalized phrase in the element.
HandDrawnPlan hand_drawn_plan(std::string_view span_text, int ordinal);

// Strokes in `style` under `length` units of words set at `em` units per em; `seed` drives the per-line
// jitter. Empty when either length or em is not positive.
std::vector<HandDrawnStroke> hand_drawn_underline(double length, double em, uint64_t seed, HandDrawnStyle style);

}  // namespace engine::text
