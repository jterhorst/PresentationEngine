# Hand-drawn Underline Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Words a design preset marks `"underline": "hand_drawn"` render with a hand-drawn underline (brush swoosh or double pass, stable per phrase, continuous across words) on program and stage outputs.

**Architecture:** The importer writes `\ulth` and flags the `TextElement` (`hand_drawn_underlines`); the engine's RTF reader turns flagged thick underlines into a `HandDrawn` underline kind; a portable geometry module (`src/text/hand_drawn.*`) produces deterministic strokes; the Core Text rasterizer gathers hand-drawn spans after layout and draws the strokes behind the glyphs. Stage bindings carry the kind onto lower-third / confidence runs.

**Tech Stack:** C++20, protobuf, Core Text / Core Graphics, GoogleTest (engine); Python 3 + unittest (importer); SwiftPM app.

**Spec:** `docs/specs/2026-11-29-hand-drawn-underline-design.md`

## Global Constraints

- Repos: `~/Documents/PresentationEngine` and `~/Documents/PresentationMacUI`, branch `v1-prototype` in both. **Do not commit** — Jason reviews the prototype first.
- Proto field numbers: `TextElement.hand_drawn_underlines = 11`, `TextStyle.underline_style = 12`, new enum `UnderlineStyle`.
- Geometry: overshoot 5% each side; stroke centerline at font underline position − 0.08 em; brush peak thickness 0.07 em; double-pass widths 0.045 em and 0.035 em; jitter ±0.02 em; second stroke 80–92% length.
- Seed: FNV-1a 64 of `phrase + "#" + ordinal + "#" + piece`; splitmix64 PRNG; top bit of first draw picks the style (1 = double pass).
- `\ulth` without the element flag stays a straight thick underline; `\ul` is untouched by the feature.
- Engine build/test: `cmake --build build/mac` then `build/mac/engine_tests --gtest_filter=...`; full suite `(cd build/mac && ctest)`. Never pipe the build into a `grep` that can exit early (it kills the build); use `2>&1 | grep -E " error" ` only after a complete build, or `| tail`.
- Importer tests: `cd ~/Documents/PresentationMacUI && scripts/test_importers.sh` (regenerates Python protos from the engine checkout).

---

### Task 1: Underline kinds in the model and RTF reader

**Files:**
- Modify: `proto/engine/v1/document.proto` (messages `TextElement`, `TextStyle`; new enum after `TextCase`)
- Modify: `src/text/rtf.h` (`CharStyle`)
- Modify: `src/text/rtf.cpp` (control words ~line 158; `styled_text_of` ~line 273)
- Modify: `CONTRACTS.md:165` (supported RTF subset)
- Test: `tests/engine/rtf_test.cpp`

**Interfaces:**
- Produces: `enum class engine::text::UnderlineKind { Single, Thick, HandDrawn }`; `CharStyle::underline_kind` (meaningful when `underline`); proto `v1::UNDERLINE_STYLE_{UNSPECIFIED,SINGLE,THICK,HAND_DRAWN}`, `TextStyle::underline_style()`, `TextElement::hand_drawn_underlines()`.

- [ ] **Step 1: Write the failing tests** — append to `tests/engine/rtf_test.cpp` and add `#include "engine/v1/document.pb.h"` below `#include "text/rtf.h"`:

```cpp
TEST(Rtf, ThickUnderlineIsItsOwnKind) {
    StyledText t = parse_rtf("{\\rtf1 a\\ul b\\ulnone c\\ulth d\\ulnone e}");
    const auto& r = t.paragraphs[0].runs;
    ASSERT_EQ(r.size(), 5u);
    EXPECT_FALSE(r[0].style.underline);
    EXPECT_TRUE(r[1].style.underline);
    EXPECT_EQ(r[1].style.underline_kind, UnderlineKind::Single);
    EXPECT_FALSE(r[2].style.underline);
    EXPECT_TRUE(r[3].style.underline);
    EXPECT_EQ(r[3].style.underline_kind, UnderlineKind::Thick);
    EXPECT_TRUE(r[2].style == r[4].style);  // \ulnone resets the kind too
}

TEST(Rtf, FlaggedElementsDrawThickUnderlinesHandDrawn) {
    engine::v1::TextElement el;
    el.set_rtf("{\\rtf1 a \\ulth never fails\\ulnone  b \\ul c\\ulnone}");
    EXPECT_EQ(styled_text_of(el).paragraphs[0].runs[1].style.underline_kind, UnderlineKind::Thick);
    el.set_hand_drawn_underlines(true);
    const auto runs = styled_text_of(el).paragraphs[0].runs;
    EXPECT_EQ(runs[1].text, "never fails");
    EXPECT_EQ(runs[1].style.underline_kind, UnderlineKind::HandDrawn);
    EXPECT_EQ(runs[3].style.underline_kind, UnderlineKind::Single);  // only thick changes
}

TEST(Rtf, RunUnderlineStyles) {
    engine::v1::TextElement el;
    auto* a = el.add_runs();
    a->set_text("a");
    a->mutable_style()->set_underline(true);
    auto* b = el.add_runs();
    b->set_text("b");
    b->mutable_style()->set_underline_style(engine::v1::UNDERLINE_STYLE_HAND_DRAWN);
    auto* c = el.add_runs();
    c->set_text("c");
    c->mutable_style()->set_underline(true);
    c->mutable_style()->set_underline_style(engine::v1::UNDERLINE_STYLE_THICK);
    const auto& r = styled_text_of(el).paragraphs[0].runs;
    EXPECT_EQ(r[0].style.underline_kind, UnderlineKind::Single);
    EXPECT_TRUE(r[1].style.underline);  // HAND_DRAWN implies underline
    EXPECT_EQ(r[1].style.underline_kind, UnderlineKind::HandDrawn);
    EXPECT_EQ(r[2].style.underline_kind, UnderlineKind::Thick);
}
```

- [ ] **Step 2: Run to verify it fails**

Run: `cd ~/Documents/PresentationEngine && cmake --build build/mac --target engine_tests 2>&1 | tail -3`
Expected: compile errors — `UnderlineKind` undeclared, `set_hand_drawn_underlines` / `set_underline_style` not members.

- [ ] **Step 3: Proto fields** — in `proto/engine/v1/document.proto`:

```proto
// in message TextElement, after `TextDirection direction = 10;`
  bool hand_drawn_underlines = 11;    // thick underlines (\ulth) in `rtf` draw as hand-drawn strokes
```
```proto
// in message TextStyle, after `TextCase text_case = 11;`
  UnderlineStyle underline_style = 12; // with `underline`; HAND_DRAWN implies it
```
```proto
// new enum, after enum TextCase
enum UnderlineStyle {
  UNDERLINE_STYLE_UNSPECIFIED = 0;    // single
  UNDERLINE_STYLE_SINGLE = 1;
  UNDERLINE_STYLE_THICK = 2;
  UNDERLINE_STYLE_HAND_DRAWN = 3;     // brush or double-pass stroke, chosen per phrase
}
```

- [ ] **Step 4: CharStyle and parser** — `src/text/rtf.h`, above `struct CharStyle`:

```cpp
// How an underline draws (CharStyle::underline). HandDrawn comes from a
// thick underline in an element with hand_drawn_underlines, or a run's
// UNDERLINE_STYLE_HAND_DRAWN.
enum class UnderlineKind { Single, Thick, HandDrawn };
```
and in `CharStyle` after `bool underline = false;`:
```cpp
    UnderlineKind underline_kind = UnderlineKind::Single;
```
`src/text/rtf.cpp`, replace the `ul` / `ulnone` lines:
```cpp
        else if (w == "ul") { st_.ch.underline = on; st_.ch.underline_kind = UnderlineKind::Single; }
        else if (w == "ulth") { st_.ch.underline = on; st_.ch.underline_kind = on ? UnderlineKind::Thick : UnderlineKind::Single; }
        else if (w == "ulnone") { st_.ch.underline = false; st_.ch.underline_kind = UnderlineKind::Single; }
```
In `styled_text_of`, replace `if (!element.rtf().empty()) return parse_rtf(element.rtf());` with:
```cpp
    if (!element.rtf().empty()) {
        StyledText t = parse_rtf(element.rtf());
        if (element.hand_drawn_underlines())
            for (auto& p : t.paragraphs)
                for (auto& r : p.runs)
                    if (r.style.underline && r.style.underline_kind == UnderlineKind::Thick)
                        r.style.underline_kind = UnderlineKind::HandDrawn;
        return t;
    }
```
and after `cs.underline = st.underline();` in the runs branch:
```cpp
        switch (st.underline_style()) {
        case engine::v1::UNDERLINE_STYLE_THICK: cs.underline_kind = UnderlineKind::Thick; break;
        case engine::v1::UNDERLINE_STYLE_HAND_DRAWN:
            cs.underline = true;
            cs.underline_kind = UnderlineKind::HandDrawn;
            break;
        default: break;
        }
```

- [ ] **Step 5: CONTRACTS.md** — in the supported-subset bullet (line 165) replace `` `\ul`, `` with `` `\ul`, `\ulth` (thick; hand-drawn in a `TextElement` with `hand_drawn_underlines`), `\ulnone`, ``.

- [ ] **Step 6: Run to verify it passes**

Run: `cmake --build build/mac 2>&1 | tail -2 && build/mac/engine_tests --gtest_filter='Rtf.*' 2>&1 | tail -3`
Expected: `[  PASSED  ]` all Rtf tests.

- [ ] **Step 7: No commit** (prototype stays uncommitted).

---

### Task 2: Stage bindings carry hand-drawn underlines

**Files:**
- Modify: `src/core/bindings.cpp` (`emphasized()`)
- Test: `tests/engine/bindings_test.cpp` (reuses helpers `rtf_slide`, `bound`, `run_with` already in the file)

**Interfaces:**
- Consumes: `text::UnderlineKind`, `v1::UNDERLINE_STYLE_*` (Task 1).

- [ ] **Step 1: Write the failing test** — append:

```cpp
TEST(Bindings, SlideTextKeepsHandDrawnUnderlines) {
    v1::Slide cur = rtf_slide("His love \\ulth never fails\\ulnone  and");
    cur.mutable_elements(0)->mutable_text()->set_hand_drawn_underlines(true);
    const v1::TextElement out = with_bindings_expanded(bound("{slide.current.text}"), {&cur, nullptr, ""});
    const v1::TextRun* hd = run_with(out, "never fails");
    ASSERT_NE(hd, nullptr);
    EXPECT_TRUE(hd->style().underline());
    EXPECT_EQ(hd->style().underline_style(), v1::UNDERLINE_STYLE_HAND_DRAWN);
    const v1::TextRun* plain = run_with(out, "His love ");
    ASSERT_NE(plain, nullptr);
    EXPECT_FALSE(plain->style().underline());
}
```

- [ ] **Step 2: Run to verify it fails**

Run: `cmake --build build/mac --target engine_tests 2>&1 | tail -2 && build/mac/engine_tests --gtest_filter='Bindings.SlideTextKeepsHandDrawn*' 2>&1 | grep -E "Failure|Which is|OK \]|FAILED \]"`
Expected: FAIL at `underline_style()`: `UNDERLINE_STYLE_UNSPECIFIED` vs `UNDERLINE_STYLE_HAND_DRAWN`.

- [ ] **Step 3: Implement** — in `emphasized()` replace `if (run.underline && !base.underline) style.set_underline(true);` with:

```cpp
    if (run.underline && !(base.underline && base.underline_kind == run.underline_kind)) {
        style.set_underline(true);
        if (run.underline_kind == text::UnderlineKind::HandDrawn) style.set_underline_style(v1::UNDERLINE_STYLE_HAND_DRAWN);
        else if (run.underline_kind == text::UnderlineKind::Thick) style.set_underline_style(v1::UNDERLINE_STYLE_THICK);
    }
```
Update the comment in `bindings.h` on `with_bindings_expanded`: `(bold, italic, underline, caps, color, a different font)` → `(bold, italic, underline and its kind, caps, color, a different font)`.

- [ ] **Step 4: Run to verify it passes**

Run: `cmake --build build/mac 2>&1 | tail -2 && build/mac/engine_tests --gtest_filter='Bindings.*' 2>&1 | tail -3`
Expected: all Bindings tests pass (including the earlier `SlideTextKeepsTheSlidesEmphasis`).

- [ ] **Step 5: No commit.**

---

### Task 3: Hand-drawn stroke geometry (portable)

**Files:**
- Create: `src/text/hand_drawn.h`, `src/text/hand_drawn.cpp`
- Create: `tests/engine/hand_drawn_test.cpp`
- Modify: `CMakeLists.txt` — add `src/text/hand_drawn.cpp` to `engine_core` (after `src/text/rtf.cpp`, line 51) and `tests/engine/hand_drawn_test.cpp` to `engine_tests` (after `tests/engine/bindings_test.cpp`).

**Interfaces:**
- Produces:
  - `struct engine::text::Point { double x, y; }` — stroke space: x from the start of the words, y up from the stroke baseline.
  - `enum class engine::text::HandDrawnStyle { Brush, DoublePass }`
  - `struct engine::text::HandDrawnStroke { bool filled; double width; std::vector<Point> points; }` — filled: closed outline; else a round-capped polyline of `width`.
  - `uint64_t hand_drawn_seed(std::string_view phrase, int ordinal, int piece)`
  - `HandDrawnStyle hand_drawn_style(uint64_t seed)`
  - `std::vector<HandDrawnStroke> hand_drawn_underline(double length, double em, uint64_t seed)`

- [ ] **Step 1: Write the failing tests** — `tests/engine/hand_drawn_test.cpp`:

```cpp
// Hand-drawn underline geometry: deterministic, two styles.
// SPDX-License-Identifier: MPL-2.0
#include <gtest/gtest.h>

#include <algorithm>

#include "text/hand_drawn.h"

using namespace engine::text;

namespace {

uint64_t seed_for(HandDrawnStyle want) {
    for (int i = 0; i < 1000; ++i) {
        const uint64_t s = hand_drawn_seed("never fails", i, 0);
        if (hand_drawn_style(s) == want) return s;
    }
    ADD_FAILURE() << "no seed gives that style";
    return 0;
}

std::pair<double, double> x_extent(const HandDrawnStroke& s) {
    auto [lo, hi] = std::minmax_element(s.points.begin(), s.points.end(),
                                        [](const Point& a, const Point& b) { return a.x < b.x; });
    return {lo->x, hi->x};
}

double mean_y(const HandDrawnStroke& s) {
    double sum = 0;
    for (const auto& p : s.points) sum += p.y;
    return sum / s.points.size();
}

}  // namespace

TEST(HandDrawn, SameSeedSameStrokes) {
    const uint64_t s = hand_drawn_seed("never fails", 0, 0);
    const auto a = hand_drawn_underline(300, 60, s), b = hand_drawn_underline(300, 60, s);
    ASSERT_EQ(a.size(), b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        ASSERT_EQ(a[i].points.size(), b[i].points.size());
        for (size_t k = 0; k < a[i].points.size(); ++k) {
            EXPECT_EQ(a[i].points[k].x, b[i].points[k].x);
            EXPECT_EQ(a[i].points[k].y, b[i].points[k].y);
        }
    }
}

TEST(HandDrawn, SeedDependsOnPhraseOrdinalAndPiece) {
    const uint64_t s = hand_drawn_seed("never fails", 0, 0);
    EXPECT_NE(s, hand_drawn_seed("grace", 0, 0));
    EXPECT_NE(s, hand_drawn_seed("never fails", 1, 0));
    EXPECT_NE(s, hand_drawn_seed("never fails", 0, 1));
}

TEST(HandDrawn, SeedsCoverBothStyles) {
    int brush = 0, dbl = 0;
    for (int i = 0; i < 64; ++i)
        (hand_drawn_style(hand_drawn_seed("word", i, 0)) == HandDrawnStyle::Brush ? brush : dbl)++;
    EXPECT_GT(brush, 10);
    EXPECT_GT(dbl, 10);
}

TEST(HandDrawn, BrushIsOneTaperedShapeWithOvershoot) {
    const auto strokes = hand_drawn_underline(300, 60, seed_for(HandDrawnStyle::Brush));
    ASSERT_EQ(strokes.size(), 1u);
    const auto& s = strokes[0];
    EXPECT_TRUE(s.filled);
    const auto [lo, hi] = x_extent(s);
    EXPECT_NEAR(lo, -15, 1e-9);   // 5% of 300
    EXPECT_NEAR(hi, 315, 1e-9);
    // Tapered: the outline's two ends meet (zero thickness at the tips).
    EXPECT_NEAR(s.points.front().y, s.points.back().y, 1e-9);
    // Upper half then lower half, same x samples: thickness = upper - lower.
    const size_t n = s.points.size() / 2;
    double thickest = 0;
    for (size_t i = 0; i < n; ++i) thickest = std::max(thickest, s.points[i].y - s.points[s.points.size() - 1 - i].y);
    EXPECT_NEAR(thickest, 0.07 * 60, 0.05);
}

TEST(HandDrawn, DoublePassIsTwoStrokesTheSecondShorterAndBelow) {
    const auto strokes = hand_drawn_underline(300, 60, seed_for(HandDrawnStyle::DoublePass));
    ASSERT_EQ(strokes.size(), 2u);
    EXPECT_FALSE(strokes[0].filled);
    EXPECT_FALSE(strokes[1].filled);
    EXPECT_DOUBLE_EQ(strokes[0].width, 0.045 * 60);
    EXPECT_DOUBLE_EQ(strokes[1].width, 0.035 * 60);
    const auto [a0, a1] = x_extent(strokes[0]);
    const auto [b0, b1] = x_extent(strokes[1]);
    EXPECT_NEAR(a0, -15, 1e-9);
    EXPECT_NEAR(a1, 315, 1e-9);
    const double ratio = (b1 - b0) / (a1 - a0);
    EXPECT_GE(ratio, 0.80);
    EXPECT_LE(ratio, 0.92);
    EXPECT_LT(mean_y(strokes[1]), mean_y(strokes[0]));
}

TEST(HandDrawn, NothingForAnEmptyPhrase) {
    EXPECT_TRUE(hand_drawn_underline(0, 60, 1).empty());
    EXPECT_TRUE(hand_drawn_underline(100, 0, 1).empty());
}
```

- [ ] **Step 2: Add files to CMake and run to verify it fails**

Add the two CMake entries (create empty `src/text/hand_drawn.cpp` with only the SPDX line so CMake configures).
Run: `cmake --build build/mac --target engine_tests 2>&1 | tail -3`
Expected: compile error — `text/hand_drawn.h` not found.

- [ ] **Step 3: Write `src/text/hand_drawn.h`**

```cpp
// Hand-drawn underline strokes (spec: docs/specs/2026-11-29-hand-drawn-underline-design.md).
// Portable geometry: the platform text seam draws what this returns. The same
// seed always gives the same strokes, so every output and every take draws a
// phrase the same way.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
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

// Seed for one line piece of a phrase: its text, its ordinal among hand-drawn
// phrases with the same text in the element, and which line piece this is.
uint64_t hand_drawn_seed(std::string_view phrase, int ordinal, int piece);

HandDrawnStyle hand_drawn_style(uint64_t seed);

// Strokes under `length` units of words set at `em` units per em. Empty when either is not positive.
std::vector<HandDrawnStroke> hand_drawn_underline(double length, double em, uint64_t seed);

}  // namespace engine::text
```

- [ ] **Step 4: Write `src/text/hand_drawn.cpp`**

```cpp
// SPDX-License-Identifier: MPL-2.0
#include "text/hand_drawn.h"

#include <cmath>
#include <string>

namespace engine::text {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kSamples = 32;

// splitmix64: small, and the same on every platform.
struct Rng {
    uint64_t s;
    uint64_t next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double unit() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }  // [0, 1)
    double range(double lo, double hi) { return lo + (hi - lo) * unit(); }
};

using Curve = Point[4];

Point bezier(const Curve& c, double t) {
    const double u = 1 - t;
    const double a = u * u * u, b = 3 * u * u * t, d = 3 * u * t * t, e = t * t * t;
    return {a * c[0].x + b * c[1].x + d * c[2].x + e * c[3].x, a * c[0].y + b * c[1].y + d * c[2].y + e * c[3].y};
}

// A gently curved centerline from (x0, y0) to (x1, y0 + rise); the inner control points jitter.
void centerline(Rng& rng, double x0, double x1, double y0, double rise, double jitter, Curve& c) {
    const double w = x1 - x0;
    c[0] = {x0, y0};
    c[1] = {x0 + w / 3, y0 + rise / 3 + rng.range(-jitter, jitter)};
    c[2] = {x0 + 2 * w / 3, y0 + 2 * rise / 3 + rng.range(-jitter, jitter)};
    c[3] = {x1, y0 + rise};
}

HandDrawnStroke polyline(const Curve& c, double width) {
    HandDrawnStroke s;
    s.width = width;
    for (int i = 0; i <= kSamples; ++i) s.points.push_back(bezier(c, static_cast<double>(i) / kSamples));
    return s;
}

}  // namespace

uint64_t hand_drawn_seed(std::string_view phrase, int ordinal, int piece) {
    uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a 64
    auto mix = [&](std::string_view s) {
        for (unsigned char ch : s) {
            h ^= ch;
            h *= 0x100000001b3ull;
        }
    };
    mix(phrase);
    mix("#");
    mix(std::to_string(ordinal));
    mix("#");
    mix(std::to_string(piece));
    return h;
}

HandDrawnStyle hand_drawn_style(uint64_t seed) {
    Rng rng{seed};
    return (rng.next() >> 63) ? HandDrawnStyle::DoublePass : HandDrawnStyle::Brush;
}

std::vector<HandDrawnStroke> hand_drawn_underline(double length, double em, uint64_t seed) {
    std::vector<HandDrawnStroke> out;
    if (length <= 0 || em <= 0) return out;
    Rng rng{seed};
    rng.next();  // the style draw (hand_drawn_style)
    const double over = 0.05 * length, jitter = 0.02 * em;
    Curve c;
    if (hand_drawn_style(seed) == HandDrawnStyle::Brush) {
        // One filled shape around a rising centerline, thickest in the middle, pointed at both ends.
        centerline(rng, -over, length + over, 0, 0.04 * em, jitter, c);
        const double peak = 0.07 * em;
        HandDrawnStroke s;
        s.filled = true;
        std::vector<Point> lower;
        for (int i = 0; i <= kSamples; ++i) {
            const double t = static_cast<double>(i) / kSamples;
            const Point p = bezier(c, t);
            const double half = peak / 2 * std::pow(std::sin(kPi * t), 0.6);
            s.points.push_back({p.x, p.y + half});
            lower.push_back({p.x, p.y - half});
        }
        s.points.insert(s.points.end(), lower.rbegin(), lower.rend());
        out.push_back(std::move(s));
    } else {
        // Two quick pen strokes: the full one, then a shorter one a little below.
        centerline(rng, -over, length + over, 0, 0.02 * em, jitter, c);
        out.push_back(polyline(c, 0.045 * em));
        const double len2 = (length + 2 * over) * rng.range(0.80, 0.92);
        const double x0 = -over + rng.range(0.02, 0.08) * length;
        centerline(rng, x0, x0 + len2, -0.09 * em, 0.01 * em, jitter, c);
        out.push_back(polyline(c, 0.035 * em));
    }
    return out;
}

}  // namespace engine::text
```

- [ ] **Step 5: Run to verify it passes**

Run: `cmake --build build/mac 2>&1 | tail -2 && build/mac/engine_tests --gtest_filter='HandDrawn.*' 2>&1 | tail -3`
Expected: 6 HandDrawn tests pass.

- [ ] **Step 6: No commit.**

---

### Task 4: Rasterizer draws hand-drawn and thick underlines

**Files:**
- Modify: `src/text/coretext_layout.cpp` (`build_string`, `Laid`, `lay_out`, `rasterize`; new helpers in the anonymous namespace)
- Test: `tests/engine/text_layout_test.cpp`

**Interfaces:**
- Consumes: `text::UnderlineKind` (Task 1); `text::hand_drawn_seed`, `text::hand_drawn_underline`, `text::HandDrawnStroke` (Task 3).

- [ ] **Step 1: Write the failing tests** — append to `tests/engine/text_layout_test.cpp`:

```cpp
namespace {

// Helvetica 40pt, left/top aligned, white; `body` is RTF after the preamble.
v1::TextElement rtf_text(const std::string& body, bool hand_drawn) {
    v1::TextElement t;
    t.set_rtf("{\\rtf1\\ansi{\\fonttbl\\f0 Helvetica;}{\\colortbl;\\red255\\green255\\blue255;}"
              "\\pard\\ql\\f0\\fs80\\cf1 " + body + "}");
    t.set_hand_drawn_underlines(hand_drawn);
    t.set_vertical_align(v1::VERTICAL_ALIGN_TOP);
    t.mutable_padding()->set_left(40);
    t.mutable_padding()->set_top(20);
    return t;
}

HalfBitmap render(const v1::TextElement& t, double w, double h) {
    CoreTextRasterizer ct;
    HalfBitmap b;
    std::string error;
    EXPECT_TRUE(ct.rasterize(t, w, h, 1, b, error)) << error;
    return b;
}

// Pixels where `a` has more ink than `b` (raw half bits order like values for alpha >= 0).
std::vector<bool> extra_ink(const HalfBitmap& a, const HalfBitmap& b) {
    std::vector<bool> out(static_cast<size_t>(a.width) * a.height, false);
    for (size_t i = 0; i < out.size(); ++i) out[i] = a.pixels[i * 4 + 3] > b.pixels[i * 4 + 3];
    return out;
}

// Contiguous runs of columns (or rows) that hold any extra ink.
int bands(const std::vector<bool>& ink, uint32_t w, uint32_t h, bool columns, int* widest = nullptr) {
    const uint32_t n = columns ? w : h, m = columns ? h : w;
    int count = 0, run = 0, best = 0;
    for (uint32_t i = 0; i < n; ++i) {
        bool any = false;
        for (uint32_t j = 0; j < m && !any; ++j) any = columns ? ink[j * w + i] : ink[i * w + j];
        if (any) {
            if (run++ == 0) ++count;
            best = std::max(best, run);
        } else {
            run = 0;
        }
    }
    if (widest) *widest = best;
    return count;
}

}  // namespace

TEST(TextLayout, HandDrawnUnderlineIsOneStrokeAcrossTheWords) {
    // The space between the words is not underlined in the source: the stroke still spans it.
    const auto hd = render(rtf_text("GO \\ulth NEVER\\ulnone  \\ulth FAILS\\ulnone  NOW", true), 900, 120);
    const auto plain = render(rtf_text("GO NEVER FAILS NOW", false), 900, 120);
    const auto ink = extra_ink(hd, plain);
    int widest = 0;
    EXPECT_EQ(bands(ink, hd.width, hd.height, true, &widest), 1);
    // "NEVER FAILS" is most of the line but not all of it.
    EXPECT_GT(widest, 200);
    EXPECT_LT(widest, 500);
}

TEST(TextLayout, HandDrawnUnderlineIsStable) {
    const auto t = rtf_text("GO \\ulth NEVER FAILS\\ulnone  NOW", true);
    const auto a = render(t, 900, 120), b = render(t, 900, 120);
    EXPECT_EQ(a.pixels, b.pixels);
}

TEST(TextLayout, SingleUnderlineIgnoresTheHandDrawnFlag) {
    const auto t = "GO \\ul NEVER\\ulnone  NOW";
    EXPECT_EQ(render(rtf_text(t, true), 900, 120).pixels, render(rtf_text(t, false), 900, 120).pixels);
}

TEST(TextLayout, ThickUnderlineStaysStraightWithoutTheFlag) {
    const auto t = "GO \\ulth NEVER\\ulnone  NOW";
    const auto thick = render(rtf_text(t, false), 900, 120);
    const auto plain = render(rtf_text("GO NEVER NOW", false), 900, 120);
    const auto hd = render(rtf_text(t, true), 900, 120);
    EXPECT_NE(thick.pixels, plain.pixels);  // it is underlined
    EXPECT_NE(thick.pixels, hd.pixels);     // but not hand-drawn
}

TEST(TextLayout, WrappedHandDrawnPhraseGetsAStrokePerLine) {
    // Box fits one word per line.
    const auto hd = render(rtf_text("\\ulth NEVER FAILS\\ulnone", true), 260, 260);
    const auto plain = render(rtf_text("NEVER FAILS", false), 260, 260);
    EXPECT_EQ(bands(extra_ink(hd, plain), hd.width, hd.height, false), 2);
}
```

- [ ] **Step 2: Run to verify it fails**

Run: `cmake --build build/mac --target engine_tests 2>&1 | tail -2 && build/mac/engine_tests --gtest_filter='TextLayout.*Hand*:TextLayout.*Thick*:TextLayout.SingleUnderline*:TextLayout.Wrapped*' 2>&1 | grep -E "OK \]|FAILED \]"`
Expected: `HandDrawnUnderlineIsOneStrokeAcrossTheWords`, `ThickUnderlineStaysStraightWithoutTheFlag` (thick == hd) and `WrappedHandDrawnPhraseGetsAStrokePerLine` FAIL; `Stable` and `SingleUnderline...` may pass already (they guard regressions).

- [ ] **Step 3: Mark runs in `build_string`** — at the top of the anonymous namespace in `coretext_layout.cpp` add:

```cpp
// Marks hand-drawn underline text in the attributed string; Core Text ignores it.
const CFStringRef kHandDrawnAttribute = CFSTR("engine.handDrawnUnderline");
```
Add `#include <map>`, `#include <vector>` and `#include "text/hand_drawn.h"` to the includes. In `build_string`, extend the inherited-attribute clearing:
```cpp
            CFAttributedStringRemoveAttribute(s, r, kCTUnderlineStyleAttributeName);
            CFAttributedStringRemoveAttribute(s, r, kCTKernAttributeName);
            CFAttributedStringRemoveAttribute(s, r, kHandDrawnAttribute);
```
and replace the `if (run.style.underline) { ... }` block with:
```cpp
            if (run.style.underline && run.style.underline_kind == text::UnderlineKind::HandDrawn) {
                CFAttributedStringSetAttribute(s, r, kHandDrawnAttribute, kCFBooleanTrue);
            } else if (run.style.underline) {
                const int32_t style =
                    run.style.underline_kind == text::UnderlineKind::Thick ? kCTUnderlineStyleThick : kCTUnderlineStyleSingle;
                CF<CFNumberRef> n(CFNumberCreate(nullptr, kCFNumberSInt32Type, &style));
                CFAttributedStringSetAttribute(s, r, kCTUnderlineStyleAttributeName, n);
            }
```

- [ ] **Step 4: Keep the string with the frame** — in `struct Laid` add `CFAttributedStringRef string = nullptr;` and release it in the destructor (`~Laid() { if (frame) CFRelease(frame); if (string) CFRelease(string); }`). In `lay_out`, after creating the frame: `out.string = static_cast<CFAttributedStringRef>(CFRetain(s.ref));`.

- [ ] **Step 5: Spans and drawing** — add after `lay_out`, still in the anonymous namespace:

```cpp
bool is_space(UniChar c) { return c == ' ' || c == '\t' || c == 0x00A0 || c == '\n' || c == 0x2028; }

std::string utf8(CFStringRef s) {
    const CFIndex len = CFStringGetLength(s);
    const CFIndex max = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(max), '\0');
    CFIndex used = 0;
    CFStringGetBytes(s, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(out.data()), max,
                     &used);
    out.resize(static_cast<size_t>(used));
    return out;
}

// Hand-drawn character ranges [start, end), merged across gaps of only spaces so a phrase is one span.
std::vector<std::pair<CFIndex, CFIndex>> hand_drawn_spans(CFAttributedStringRef s) {
    std::vector<std::pair<CFIndex, CFIndex>> spans;
    CFStringRef str = CFAttributedStringGetString(s);
    const CFIndex n = CFAttributedStringGetLength(s);
    for (CFIndex i = 0; i < n;) {
        CFRange r = CFRangeMake(i, 1);
        const bool on = CFAttributedStringGetAttribute(s, i, kHandDrawnAttribute, &r) != nullptr;
        const CFIndex end = std::max(i + 1, r.location + r.length);
        if (on) {
            bool merge = !spans.empty();
            for (CFIndex k = merge ? spans.back().second : i; merge && k < i; ++k)
                if (!is_space(CFStringGetCharacterAtIndex(str, k)) || CFStringGetCharacterAtIndex(str, k) == '\n')
                    merge = false;
            if (merge) spans.back().second = end;
            else spans.emplace_back(i, end);
        }
        i = end;
    }
    return spans;
}

// Draws every hand-drawn underline in `laid`, behind the glyphs. `origin` is the
// container's bounding-box origin, which Core Text's line origins are relative to.
void draw_hand_drawn(CGContextRef ctx, const Laid& laid, CGPoint origin) {
    const auto spans = hand_drawn_spans(laid.string);
    if (spans.empty()) return;
    CFStringRef str = CFAttributedStringGetString(laid.string);
    CFArrayRef lines = CTFrameGetLines(laid.frame);
    const CFIndex n = CFArrayGetCount(lines);
    std::vector<CGPoint> origins(static_cast<size_t>(n));
    CTFrameGetLineOrigins(laid.frame, CFRangeMake(0, 0), origins.data());
    std::map<std::string, int> seen;  // phrase -> spans with that text drawn so far
    for (const auto& [start, end] : spans) {
        CF<CFStringRef> sub(CFStringCreateWithSubstring(nullptr, str, CFRangeMake(start, end - start)));
        const std::string phrase = utf8(sub);
        const int ordinal = seen[phrase]++;
        int piece = 0;
        for (CFIndex li = 0; li < n; ++li) {
            CTLineRef line = static_cast<CTLineRef>(CFArrayGetValueAtIndex(lines, li));
            const CFRange lr = CTLineGetStringRange(line);
            CFIndex a = std::max(start, lr.location), b = std::min(end, lr.location + lr.length);
            while (b > a && is_space(CFStringGetCharacterAtIndex(str, b - 1))) --b;
            while (a < b && is_space(CFStringGetCharacterAtIndex(str, a))) ++a;
            if (b <= a) continue;
            CTFontRef font = static_cast<CTFontRef>(
                CFAttributedStringGetAttribute(laid.string, a, kCTFontAttributeName, nullptr));
            CGColorRef color = static_cast<CGColorRef>(
                CFAttributedStringGetAttribute(laid.string, a, kCTForegroundColorAttributeName, nullptr));
            if (!font || !color) continue;
            const double em = CTFontGetSize(font);
            const double x0 = CTLineGetOffsetForStringIndex(line, a, nullptr);
            const double x1 = CTLineGetOffsetForStringIndex(line, b, nullptr);
            CGContextSaveGState(ctx);
            CGContextTranslateCTM(ctx, origin.x + origins[li].x + x0,
                                  origin.y + origins[li].y + CTFontGetUnderlinePosition(font) - 0.08 * em);
            CGContextSetFillColorWithColor(ctx, color);
            CGContextSetStrokeColorWithColor(ctx, color);
            CGContextSetLineCap(ctx, kCGLineCapRound);
            CGContextSetLineJoin(ctx, kCGLineJoinRound);
            for (const auto& s : text::hand_drawn_underline(x1 - x0, em, text::hand_drawn_seed(phrase, ordinal, piece))) {
                std::vector<CGPoint> pts;
                pts.reserve(s.points.size());
                for (const auto& p : s.points) pts.push_back(CGPointMake(p.x, p.y));
                CGContextBeginPath(ctx);
                CGContextAddLines(ctx, pts.data(), pts.size());
                if (s.filled) {
                    CGContextClosePath(ctx);
                    CGContextFillPath(ctx);
                } else {
                    CGContextSetLineWidth(ctx, s.width);
                    CGContextStrokePath(ctx);
                }
            }
            CGContextRestoreGState(ctx);
            ++piece;
        }
    }
}
```

- [ ] **Step 6: Call it** — in `rasterize`, immediately before `CTFrameDraw(laid->frame, ctx.ref());`:

```cpp
    draw_hand_drawn(ctx.ref(), *laid, CGPathGetBoundingBox(container).origin);  // behind the glyphs
```

- [ ] **Step 7: Run to verify it passes**

Run: `cmake --build build/mac 2>&1 | tail -2 && build/mac/engine_tests --gtest_filter='TextLayout.*' 2>&1 | tail -3`
Expected: all TextLayout tests pass.

- [ ] **Step 8: Full engine suite**

Run: `(cd build/mac && ctest 2>&1 | tail -3)`
Expected: `100% tests passed`. If `Golden.*` fails, view the diff PNG it names; no golden scene uses `\ulth`, so a diff means a regression — fix, don't regenerate.

- [ ] **Step 9: No commit.**

---

### Task 5: Importer writes hand-drawn underlines

**Files (all in `~/Documents/PresentationMacUI/importers/core.design-import`):**
- Modify: `adapters/design_rules/style_pass.py` (per-segment style application, ~line 108)
- Modify: `adapters/design_import.py` (`run_attrs` ~line 111, `runs_to_rtf` ~line 185, `text_element` ~line 209)
- Test: `tests/test_style_pass.py`, `tests/test_design_import.py`

**Interfaces:**
- Consumes: proto field `TextElement.hand_drawn_underlines` (Task 1; `scripts/test_importers.sh` regenerates the Python protos).
- Produces: segment `style["underline_style"] == "hand_drawn"`; `run_attrs(...)["hand_drawn"]` (bool).

- [ ] **Step 1: Write the failing tests** — append to class `StylePassTest` in `tests/test_style_pass.py`:

```python
    def test_hand_drawn_underline_is_recorded_in_the_style(self):
        slides = [slide([seg("never fails", {"bold": True})])]
        rules = [rule("r1", {"style": {"on": True, "color": "#C9A24C", "underline": "hand_drawn"}},
                      {"t": "c", "kind": "bold"})]
        styled, _ = SP(rules).call(slides)
        segment = styled[0]["segments"][0]
        self.assertEqual("hand_drawn", segment["style"]["underline_style"])
        self.assertIs(True, segment["underline"])
```
and to class `LayoutTest` in `tests/test_design_import.py`:
```python
    def test_hand_drawn_underline_becomes_a_thick_underline(self):
        rtf, plain = self.rtf(seg("His love "), seg("never fails", underline_style="hand_drawn"))
        self.assertIn(b"\\ulth never fails}", rtf)
        self.assertNotIn(b"\\ul ", rtf)
        self.assertEqual(plain, "His love never fails")

    def test_hand_drawn_runs_flag_the_text_element(self):
        hd = [("x", di.run_attrs(seg("x", underline_style="hand_drawn"), self.BASE))]
        plain = [("x", di.run_attrs(seg("x"), self.BASE))]
        self.assertTrue(di.text_element("Body", "body", [0, 0, 100, 100], hd, "center", "middle")
                        .text.hand_drawn_underlines)
        self.assertFalse(di.text_element("Body", "body", [0, 0, 100, 100], plain, "center", "middle")
                         .text.hand_drawn_underlines)
```

- [ ] **Step 2: Run to verify it fails**

Run: `cd ~/Documents/PresentationMacUI && scripts/test_importers.sh 2>&1 | tail -15`
Expected: 3 failures — `KeyError: 'underline_style'`, missing `\ulth`, `hand_drawn_underlines` False.

- [ ] **Step 3: Style pass** — in `adapters/design_rules/style_pass.py`, right after the `for modifier in ("bold", "italic", "underline"):` loop in the per-segment branch (~line 117):

```python
                    # Prototype extension, not in pp7gen: "hand_drawn" also asks
                    # the engine to draw the underline by hand.
                    if spec.get("underline") == "hand_drawn":
                        style = modified.get("style") if isinstance(modified.get("style"), dict) else {}
                        modified["style"] = {**style, "underline_style": "hand_drawn"}
```

- [ ] **Step 4: Adapter** — in `adapters/design_import.py`:

`run_attrs` return dict, after the `"underline"` entry:
```python
        "hand_drawn": style.get("underline_style") == "hand_drawn",
```
`runs_to_rtf`, replace
```python
        if a["underline"]:
            codes += "\\ul"
```
with
```python
        if a["hand_drawn"]:
            codes += "\\ulth"  # thick + the element flag = hand-drawn in the engine
        elif a["underline"]:
            codes += "\\ul"
```
`text_element`, after `el.text.plain_text = plain`:
```python
    el.text.hand_drawn_underlines = any(a["hand_drawn"] for _, a in runs)
```

- [ ] **Step 5: Run to verify it passes**

Run: `scripts/test_importers.sh 2>&1 | tail -5`
Expected: `OK` for the design-import suite and the office-import checks.

- [ ] **Step 6: No commit.**

---

### Task 6: Preset, app rebuild, visual check

**Files:**
- Modify: `~/Library/Application Support/Presenter/presets/richwoods.json` (outside both repos)
- Regenerate: `PresentationMacUI/Sources/EngineProtocol/Generated/*` (via script), `PresentationMacUI/build/py` (via script)

- [ ] **Step 1: Back up and edit the preset** — `cp` it to the scratchpad as `richwoods.json.bak`, then add `"underline": "hand_drawn"` to the `then` object of rules `rw-style-bold-scripture-emphasis` and `rw-style-scripture-comment-emphasis`. Verify:

```bash
python3 -c "import json,os; p=json.load(open(os.path.expanduser('~/Library/Application Support/Presenter/presets/richwoods.json'))); \
r=[x for x in p['design']['style_rules'] if x['id'] in ('rw-style-bold-scripture-emphasis','rw-style-scripture-comment-emphasis')]; \
print([(x['id'], x['then'].get('underline')) for x in r])"
```
Expected: both ids with `'hand_drawn'`.

- [ ] **Step 2: Regenerate Swift + Python protos, rebuild app**

```bash
cd ~/Documents/PresentationMacUI && scripts/generate_swift.sh && scripts/setup_python.sh && swift test 2>&1 | tail -3 && scripts/build_app.sh 2>&1 | tail -2
```
Expected: `swift test` passes; `built build/Presenter.app`.

- [ ] **Step 3: Visual check** — render a Richwoods-style scripture slide and a lower third through `CoreTextRasterizer` to PNG (temporary gtest appended to `text_layout_test.cpp`, removed afterwards — same technique as the emphasis fix: rasterize, convert half-float linear to sRGB BGRA, `write_png_bgra` into the scratchpad). Use body Lora-Italic cream `#F5EFE3` with `\ulth` gold `#C9A24C` "Black Diamond Emphasis" words, element flagged; and `with_bindings_expanded` onto an Avenir Next 60pt white lower-third run. Look at both PNGs: gold stroke under the emphasis phrase, one stroke across the words, behind descenders.

- [ ] **Step 4: Replace the running app** — quit `PresentationMacUI/build/Presenter.app` via `osascript -e 'tell application "<path>" to quit'`, wait for both `Presenter` and its `engined` to exit, then `open` it.

- [ ] **Step 5: Re-import to see it live** — existing documents were imported before the flag existed; tell Jason to re-import a Richwoods sermon. No commit.
