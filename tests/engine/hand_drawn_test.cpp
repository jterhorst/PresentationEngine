// Hand-drawn underline geometry: deterministic, two styles.
// SPDX-License-Identifier: MPL-2.0
#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>
#include <string>
#include <utility>

#include "text/hand_drawn.h"

using namespace engine::text;

namespace {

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
    const auto a = hand_drawn_underline(300, 60, s, HandDrawnStyle::DoublePass),
               b = hand_drawn_underline(300, 60, s, HandDrawnStyle::DoublePass);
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
    const auto strokes = hand_drawn_underline(300, 60, 7, HandDrawnStyle::Brush);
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
    const auto strokes = hand_drawn_underline(300, 60, 7, HandDrawnStyle::DoublePass);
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

TEST(HandDrawn, DoublePassSecondStrokeStaysBelowTheFirst) {
    for (uint64_t seed = 1; seed <= 40; ++seed) {
        const auto strokes = hand_drawn_underline(600, 60, seed, HandDrawnStyle::DoublePass);
        EXPECT_LT(mean_y(strokes[1]), mean_y(strokes[0]) - 0.03 * 60) << seed;
    }
}

namespace {

// The stroke's centerline: a polyline's points, or a filled outline's upper/lower halves averaged.
std::vector<Point> centerline_of(const HandDrawnStroke& s) {
    if (!s.filled) return s.points;
    std::vector<Point> c;
    const size_t n = s.points.size() / 2;
    for (size_t i = 0; i < n; ++i) c.push_back({s.points[i].x, (s.points[i].y + s.points[s.points.size() - 1 - i].y) / 2});
    return c;
}

// How far the centerline's highest point rises above the straight line between its ends,
// and where along the stroke (0..1) that point is.
std::pair<double, double> arch(const HandDrawnStroke& s) {
    const auto c = centerline_of(s);
    const Point a = c.front(), b = c.back();
    double best = -1e9, at = 0;
    for (size_t i = 0; i < c.size(); ++i) {
        const double chord = a.y + (b.y - a.y) * (c[i].x - a.x) / (b.x - a.x);
        if (c[i].y - chord > best) {
            best = c[i].y - chord;
            at = static_cast<double>(i) / (c.size() - 1);
        }
    }
    return {best, at};
}

}  // namespace

TEST(HandDrawn, StrokesArchUpOverTheirEnds) {
    for (uint64_t seed = 1; seed <= 20; ++seed)
        for (HandDrawnStyle style : {HandDrawnStyle::Brush, HandDrawnStyle::DoublePass})
            for (const auto& stroke : hand_drawn_underline(600, 60, seed, style))
                EXPECT_GT(arch(stroke).first, 0.12 * 60) << seed;
    // Higher over a long phrase than a short word, within limits.
    const double short_word = arch(hand_drawn_underline(120, 60, 3, HandDrawnStyle::Brush)[0]).first;
    const double long_phrase = arch(hand_drawn_underline(600, 60, 3, HandDrawnStyle::Brush)[0]).first;
    EXPECT_GT(long_phrase, short_word);
    EXPECT_GT(short_word, 0.03 * 60);
    EXPECT_LT(long_phrase, 0.35 * 60);
}

TEST(HandDrawn, ArchTopSitsOnTheStrokeBaselineSoItNeverRisesIntoTheWords) {
    for (uint64_t seed = 1; seed <= 20; ++seed)
        for (HandDrawnStyle style : {HandDrawnStyle::Brush, HandDrawnStyle::DoublePass}) {
            const auto c = centerline_of(hand_drawn_underline(600, 60, seed, style)[0]);
            double top = -1e9;
            for (const auto& p : c) top = std::max(top, p.y);
            EXPECT_NEAR(top, 0, 0.02 * 60) << seed;
        }
}

TEST(HandDrawn, StrokesAreNotSymmetrical) {
    for (uint64_t seed = 1; seed <= 20; ++seed)
        for (HandDrawnStyle style : {HandDrawnStyle::Brush, HandDrawnStyle::DoublePass}) {
            const auto stroke = hand_drawn_underline(600, 60, seed, style)[0];
            const auto c = centerline_of(stroke);
            // The high point is off-center, and the two ends sit at different heights.
            EXPECT_GT(std::abs(arch(stroke).second - 0.5), 0.08) << seed;
            EXPECT_GT(std::abs(c.back().y - c.front().y), 0.03 * 60) << seed;
        }
    // The brush is heaviest early and trails off: its thickest point is in the first half.
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        const auto s = hand_drawn_underline(600, 60, seed, HandDrawnStyle::Brush)[0];
        const size_t n = s.points.size() / 2;
        size_t thickest = 0;
        double t_max = 0;
        for (size_t i = 0; i < n; ++i) {
            const double t = s.points[i].y - s.points[s.points.size() - 1 - i].y;
            if (t > t_max) t_max = t, thickest = i;
        }
        EXPECT_LT(static_cast<double>(thickest) / (n - 1), 0.45) << seed;
    }
}

TEST(HandDrawn, NothingForAnEmptyPhrase) {
    EXPECT_TRUE(hand_drawn_underline(0, 60, 1, HandDrawnStyle::Brush).empty());
    EXPECT_TRUE(hand_drawn_underline(100, 0, 1, HandDrawnStyle::Brush).empty());
}

TEST(HandDrawn, StyleIsChosenByTheCaller) {
    EXPECT_EQ(hand_drawn_underline(300, 60, 7, HandDrawnStyle::Brush).size(), 1u);
    EXPECT_EQ(hand_drawn_underline(300, 60, 7, HandDrawnStyle::DoublePass).size(), 2u);
}

TEST(HandDrawn, NormalizedPhraseFoldsCaseAndCollapsesWhitespace) {
    EXPECT_EQ(normalized_phrase("Never  Fails"), "never fails");
    EXPECT_EQ(normalized_phrase("  never\t\xC2\xA0\nfails\xE2\x80\xA8 "), "never fails");
    EXPECT_EQ(normalized_phrase("NEVER FAILS"), normalized_phrase("never fails"));
    EXPECT_EQ(normalized_phrase(" \t "), "");
}

TEST(HandDrawn, PlanIgnoresCaseAndWhitespaceShape) {
    for (const char* base : {"never fails", "amazing grace", "holy holy", "great is thy faithfulness", "our god"}) {
        const std::string phrase = base;
        std::string upper = phrase, spaced;
        for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        for (char c : phrase) spaced += (c == ' ') ? std::string(" \t\xC2\xA0\xE2\x80\xA8 ") : std::string(1, c);
        for (int ordinal = 0; ordinal < 4; ++ordinal) {
            const auto plan = hand_drawn_plan(phrase, ordinal);
            for (const std::string& variant : {upper, " " + phrase + "\n", spaced}) {
                const auto other = hand_drawn_plan(variant, ordinal);
                EXPECT_EQ(plan.phrase, other.phrase) << variant;
                EXPECT_EQ(plan.style, other.style) << variant;
                EXPECT_EQ(plan.seed_for_piece(0), other.seed_for_piece(0)) << variant;
            }
        }
    }
}

TEST(HandDrawn, PlanKeepsOneStyleAcrossPiecesWithAPieceSeedEach) {
    const auto plan = hand_drawn_plan("never fails", 0);
    EXPECT_EQ(plan.style, hand_drawn_style(hand_drawn_seed("never fails", 0, 0)));
    EXPECT_EQ(plan.seed_for_piece(0), hand_drawn_seed("never fails", 0, 0));
    EXPECT_EQ(plan.seed_for_piece(2), hand_drawn_seed("never fails", 0, 2));
    EXPECT_NE(plan.seed_for_piece(0), plan.seed_for_piece(1));
    // The same phrase's later occurrence is a different plan.
    EXPECT_NE(plan.seed_for_piece(0), hand_drawn_plan("never fails", 1).seed_for_piece(0));
}

// Golden values: they pin the hash and the geometry so every platform draws the same strokes.
TEST(HandDrawn, GoldenSeedAndStrokePoint) {
    EXPECT_EQ(hand_drawn_seed("never fails", 0, 0), 11261854202557725908ull);
    const auto strokes = hand_drawn_underline(300, 60, 12345, HandDrawnStyle::DoublePass);
    ASSERT_EQ(strokes.size(), 2u);
    EXPECT_EQ(hand_drawn_style(hand_drawn_seed("never fails", 0, 0)), HandDrawnStyle::DoublePass);  // pins seed -> style
    EXPECT_DOUBLE_EQ(strokes[0].points[10].y, -0.083790024466912527);
}
