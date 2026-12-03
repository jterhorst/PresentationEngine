// Text layout through the macOS text seam (Core Text).
// SPDX-License-Identifier: MPL-2.0
#include <gtest/gtest.h>

#include <cctype>
#include <string>

#include "text/hand_drawn.h"

#include "text/coretext_layout.h"

using namespace engine;

namespace {

v1::TextElement block(const char* text, v1::VerticalAlign valign) {
    v1::TextElement t;
    auto* r = t.add_runs();
    r->set_text(text);
    r->mutable_style()->set_font_postscript_name("Menlo-Regular");
    r->mutable_style()->set_size_pt(40);
    r->mutable_style()->mutable_fill()->set_r(1);
    r->mutable_style()->mutable_fill()->set_a(1);
    t.set_vertical_align(valign);
    return t;
}

// First and last rows with any ink (alpha > 0), or -1.
std::pair<int, int> ink_rows(const HalfBitmap& b) {
    int first = -1, last = -1;
    for (uint32_t y = 0; y < b.height; ++y)
        for (uint32_t x = 0; x < b.width; ++x)
            if (b.pixels[(static_cast<size_t>(y) * b.width + x) * 4 + 3] != 0) {
                if (first < 0) first = static_cast<int>(y);
                last = static_cast<int>(y);
                break;
            }
    return {first, last};
}

}  // namespace

TEST(TextLayout, TopAlignedTextStartsBelowThePadding) {
    v1::TextElement t = block("X", v1::VERTICAL_ALIGN_TOP);
    t.mutable_padding()->set_top(60);
    t.mutable_padding()->set_left(10);
    HalfBitmap b;
    std::string error;
    ASSERT_TRUE(CoreTextRasterizer().rasterize(t, 400, 300, 1.0, b, error)) << error;
    const auto [first, last] = ink_rows(b);
    ASSERT_GE(first, 0);
    EXPECT_GE(first, 60) << "ink above the top padding";
    EXPECT_LT(first, 60 + 20) << "top-aligned text should sit just under the padding";
}

TEST(TextLayout, BottomAlignedTextEndsAboveThePadding) {
    v1::TextElement t = block("X", v1::VERTICAL_ALIGN_BOTTOM);
    t.mutable_padding()->set_bottom(50);
    HalfBitmap b;
    std::string error;
    ASSERT_TRUE(CoreTextRasterizer().rasterize(t, 400, 300, 1.0, b, error)) << error;
    const auto [first, last] = ink_rows(b);
    EXPECT_LE(last, 300 - 50) << "ink below the bottom padding";
    EXPECT_GT(last, 300 - 50 - 25);
}

TEST(TextLayout, MiddleIsCentredInsideThePaddedBox) {
    v1::TextElement t = block("X", v1::VERTICAL_ALIGN_MIDDLE);
    t.mutable_padding()->set_top(100);  // centre of the padded box is y = 200
    HalfBitmap b;
    std::string error;
    ASSERT_TRUE(CoreTextRasterizer().rasterize(t, 400, 300, 1.0, b, error)) << error;
    const auto [first, last] = ink_rows(b);
    EXPECT_NEAR((first + last) / 2.0, 200, 12);
}

TEST(TextLayout, ShrinkToFitKeepsAllTheText) {
    v1::TextElement t = block("one two three four five six seven eight nine ten", v1::VERTICAL_ALIGN_TOP);
    t.set_fit(v1::TEXT_FIT_SHRINK_TO_FIT);
    HalfBitmap b;
    std::string error;
    ASSERT_TRUE(CoreTextRasterizer().rasterize(t, 300, 60, 1.0, b, error)) << error;
    const auto [first, last] = ink_rows(b);
    EXPECT_GE(first, 0);
    EXPECT_LT(last, 60);
}

TEST(TextLayout, RunShadowDrawsBelowTheGlyphs) {
    v1::TextElement plain = block("X", v1::VERTICAL_ALIGN_TOP);
    v1::TextElement shadowed = plain;
    auto* sh = shadowed.mutable_runs(0)->mutable_style()->mutable_shadow();
    sh->mutable_color()->set_a(1);
    sh->mutable_offset()->set_y(12);  // canvas units, +y down
    sh->set_blur_radius(2);
    HalfBitmap a, b;
    std::string error;
    ASSERT_TRUE(CoreTextRasterizer().rasterize(plain, 400, 300, 2.0, a, error)) << error;
    ASSERT_TRUE(CoreTextRasterizer().rasterize(shadowed, 400, 300, 2.0, b, error)) << error;
    const auto [pf, pl] = ink_rows(a);
    const auto [sf, sl] = ink_rows(b);
    EXPECT_EQ(sf, pf) << "the shadow falls below, not above";
    EXPECT_GE(sl, pl + 2 * 12 - 6) << "ink extends ~offset * scale below the glyph";
}

namespace {

// Lowest row with ink among columns [x0, width), or -1.
int lowest_ink_from_column(const HalfBitmap& b, uint32_t x0) {
    for (int y = static_cast<int>(b.height) - 1; y >= 0; --y)
        for (uint32_t x = x0; x < b.width; ++x)
            if (b.pixels[(static_cast<size_t>(y) * b.width + x) * 4 + 3] != 0) return y;
    return -1;
}

}  // namespace

TEST(TextLayout, UnderlineStopsAtTheEndOfItsRun) {
    // "AB" underlined, then capitals (no descenders) that must not be.
    v1::TextElement underlined = block("AB", v1::VERTICAL_ALIGN_TOP);
    underlined.mutable_runs(0)->mutable_style()->set_underline(true);
    *underlined.add_runs() = block("CDEFGHIJKL", v1::VERTICAL_ALIGN_TOP).runs(0);
    v1::TextElement plain = block("AB", v1::VERTICAL_ALIGN_TOP);
    *plain.add_runs() = block("CDEFGHIJKL", v1::VERTICAL_ALIGN_TOP).runs(0);

    CoreTextRasterizer ct;
    HalfBitmap a, b;
    std::string error;
    ASSERT_TRUE(ct.rasterize(underlined, 600, 100, 1, a, error)) << error;
    ASSERT_TRUE(ct.rasterize(plain, 600, 100, 1, b, error)) << error;
    // Menlo 40pt: "AB" ends near x = 48, so x >= 120 is the plain run only.
    EXPECT_EQ(lowest_ink_from_column(a, 120), lowest_ink_from_column(b, 120));
}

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
// Bands separated by `gap` or fewer empty columns/rows count as one (gap 0: any empty line splits them,
// so a two-pass stroke, with its hairline between passes, is two bands).
int bands(const std::vector<bool>& ink, uint32_t w, uint32_t h, bool columns, int* widest = nullptr, int gap = 0) {
    const uint32_t n = columns ? w : h, m = columns ? h : w;
    int count = 0, run = 0, best = 0, empty = gap + 1;
    for (uint32_t i = 0; i < n; ++i) {
        bool any = false;
        for (uint32_t j = 0; j < m && !any; ++j) any = columns ? ink[j * w + i] : ink[i * w + j];
        if (any) {
            if (empty > gap) ++count;
            empty = 0;
            best = std::max(best, ++run);
        } else {
            ++empty;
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
    // And it is thick, not a single underline.
    EXPECT_NE(thick.pixels, render(rtf_text("GO \\ul NEVER\\ulnone  NOW", false), 900, 120).pixels);
}

TEST(TextLayout, WrappedHandDrawnPhraseGetsAStrokePerLine) {
    // Box fits one word per line.
    const auto hd = render(rtf_text("\\ulth NEVER FAILS\\ulnone", true), 260, 260);
    const auto plain = render(rtf_text("NEVER FAILS", false), 260, 260);
    EXPECT_EQ(bands(extra_ink(hd, plain), hd.width, hd.height, false, nullptr, 4), 2);
    // The strokes come from the feature: with the flag off the same RTF draws a straight underline.
    EXPECT_NE(hd.pixels, render(rtf_text("\\ulth NEVER FAILS\\ulnone", false), 260, 260).pixels);
}

namespace {

// Row ranges [first, last] of the bands of extra ink (bands separated by 5 or fewer empty rows are one band).
std::vector<std::pair<uint32_t, uint32_t>> row_bands(const std::vector<bool>& ink, uint32_t w, uint32_t h) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    uint32_t last_ink = 0;
    for (uint32_t y = 0; y < h; ++y) {
        bool any = false;
        for (uint32_t x = 0; x < w && !any; ++x) any = ink[y * w + x];
        if (!any) continue;
        if (out.empty() || y - last_ink > 5) out.emplace_back(y, y);
        out.back().second = last_ink = y;
    }
    return out;
}

// True when `a` and `b` hold the same extra-ink mask over rows [y0, y1].
bool same_mask_rows(const std::vector<bool>& a, const std::vector<bool>& b, uint32_t w, uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y <= y1; ++y)
        for (uint32_t x = 0; x < w; ++x)
            if (a[y * w + x] != b[y * w + x]) return false;
    return true;
}

}  // namespace

TEST(TextLayout, HandDrawnPhraseAcrossParagraphsSeedsOnTheTrimmedPhrase) {
    // Two paragraphs, each only the same phrase: never one merged span, and each keeps the phrase's own seed.
    const auto two = render(rtf_text("\\ulth NEVER FAILS\\ulnone\\par \\ulth NEVER FAILS\\ulnone", true), 900, 200);
    const auto two_plain = render(rtf_text("NEVER FAILS\\par NEVER FAILS", false), 900, 200);
    const auto one = render(rtf_text("\\ulth NEVER FAILS\\ulnone", true), 900, 200);
    const auto one_plain = render(rtf_text("NEVER FAILS", false), 900, 200);
    const auto two_ink = extra_ink(two, two_plain), one_ink = extra_ink(one, one_plain);
    const auto rows = row_bands(two_ink, two.width, two.height);
    ASSERT_EQ(rows.size(), 2u);
    // First paragraph's stroke == the same phrase alone (ordinal 0, piece 0).
    EXPECT_TRUE(same_mask_rows(two_ink, one_ink, two.width, 0, rows[0].second));
    EXPECT_GT(rows[0].second, rows[0].first);
    // Second paragraph is the second occurrence of the phrase: a different stroke from the first.
    const uint32_t dy = rows[1].first - rows[0].first;
    bool differs = false;
    for (uint32_t y = rows[0].first; y <= rows[0].second && !differs; ++y)
        for (uint32_t x = 0; x < two.width && !differs; ++x)
            differs = two_ink[y * two.width + x] != two_ink[(y + dy) * two.width + x];
    EXPECT_TRUE(differs);
}

TEST(TextLayout, HandDrawnSeedIgnoresSpacesInsideTheRun) {
    // Same phrase, same seed, whether the space sits inside or outside the hand-drawn run.
    const auto inside = render(rtf_text("\\ulth NEVER FAILS \\ulnone NOW", true), 900, 120);
    const auto outside = render(rtf_text("\\ulth NEVER FAILS\\ulnone  NOW", true), 900, 120);
    const auto plain = render(rtf_text("NEVER FAILS NOW", false), 900, 120);
    const auto a = extra_ink(inside, plain), b = extra_ink(outside, plain);
    EXPECT_EQ(a, b);
    EXPECT_GT(bands(a, inside.width, inside.height, true), 0);
}

namespace {

// Menlo Regular 40pt (every glyph the same advance), left/top aligned, white.
v1::TextElement menlo_text(const std::string& body) {
    v1::TextElement t;
    t.set_rtf("{\\rtf1\\ansi{\\fonttbl\\f0 Menlo-Regular;}{\\colortbl;\\red255\\green255\\blue255;}"
              "\\pard\\ql\\f0\\fs80\\cf1 " + body + "}");
    t.set_vertical_align(v1::VERTICAL_ALIGN_TOP);
    t.mutable_padding()->set_left(40);
    t.mutable_padding()->set_top(20);
    return t;
}

// Last row holding any ink.
uint32_t last_ink_row(const HalfBitmap& b) {
    uint32_t last = 0;
    for (uint32_t y = 0; y < b.height; ++y)
        for (uint32_t x = 0; x < b.width; ++x)
            if (b.pixels[(static_cast<size_t>(y) * b.width + x) * 4 + 3] > 0) last = y;
    return last;
}

}  // namespace

TEST(TextLayout, HandDrawnUnderlineIsTheSameForLowercaseAndCapsText) {
    // Menlo has equal advances, so the lowercase words and their caps rendering are equally long. These
    // phrases have no descenders, so below the baseline there is only the underline. The strokes must match
    // pixel for pixel whatever the style or geometry is.
    for (const char* phrase : {"never even", "one love", "hear me now", "come near", "no more"}) {
        SCOPED_TRACE(phrase);
        auto lower = menlo_text(std::string("\\ulth ") + phrase + "\\ulnone");
        auto caps = menlo_text(std::string("\\ulth\\caps ") + phrase + "\\ulnone\\caps0");
        lower.set_hand_drawn_underlines(true);
        caps.set_hand_drawn_underlines(true);
        auto lower_plain = menlo_text(phrase), caps_plain = menlo_text(std::string("\\caps ") + phrase + "\\caps0");
        const auto l = render(lower, 900, 120), c = render(caps, 900, 120);
        const auto lp = render(lower_plain, 900, 120), cp = render(caps_plain, 900, 120);
        const auto lm = extra_ink(l, lp), cm = extra_ink(c, cp);
        const uint32_t baseline = std::max(last_ink_row(lp), last_ink_row(cp));
        bool any = false;
        for (uint32_t y = baseline + 1; y < l.height; ++y)
            for (uint32_t x = 0; x < l.width; ++x) {
                any = any || lm[y * l.width + x];
                ASSERT_EQ(lm[y * l.width + x], cm[y * l.width + x]) << "row " << y << " col " << x;
            }
        EXPECT_TRUE(any);
    }
}
