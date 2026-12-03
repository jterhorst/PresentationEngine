// SPDX-License-Identifier: MPL-2.0
#include "text/hand_drawn.h"

#include <algorithm>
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

// How high a stroke arches above the line between its ends: higher over longer phrases, within limits.
double arch_height(double length, double em) { return std::clamp(0.03 * length, 0.05 * em, 0.16 * em); }

// How far one end of a stroke sits above or below the other.
double end_rise(Rng& rng, double em) { return rng.range(0.04, 0.08) * em * (rng.unit() < 0.5 ? -1 : 1); }

// A hand-drawn centerline from (x0, y0) to (x1, y0 + rise) that arches `arch`
// above its chord. One inner control point lifts more than the other, so the
// high point leans toward one end; both also jitter.
void centerline(Rng& rng, double x0, double x1, double y0, double rise, double arch, double jitter, Curve& c) {
    const double w = x1 - x0;
    const double pull = arch / 0.75;  // a cubic's midpoint moves 3/4 of its inner control points' offset
    const double lean = rng.range(0.35, 0.65) * (rng.unit() < 0.5 ? -1 : 1);
    c[0] = {x0, y0};
    c[1] = {x0 + w / 3, y0 + rise / 3 + pull * (1 + lean) + rng.range(-jitter, jitter)};
    c[2] = {x0 + 2 * w / 3, y0 + 2 * rise / 3 + pull * (1 - lean) + rng.range(-jitter, jitter)};
    c[3] = {x1, y0 + rise};
}

HandDrawnStroke polyline(const Curve& c, double width) {
    HandDrawnStroke s;
    s.width = width;
    for (int i = 0; i <= kSamples; ++i) s.points.push_back(bezier(c, static_cast<double>(i) / kSamples));
    return s;
}

}  // namespace

std::string normalized_phrase(std::string_view phrase) {
    std::string out;
    bool pending = false;
    for (size_t i = 0; i < phrase.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(phrase[i]);
        size_t skip = 0;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') skip = 1;
        else if (c == 0xC2 && i + 1 < phrase.size() && static_cast<unsigned char>(phrase[i + 1]) == 0xA0) skip = 2;
        else if (c == 0xE2 && i + 2 < phrase.size() && static_cast<unsigned char>(phrase[i + 1]) == 0x80 &&
                 static_cast<unsigned char>(phrase[i + 2]) == 0xA8) skip = 3;
        if (skip) {
            pending = !out.empty();
            i += skip - 1;
            continue;
        }
        if (pending) out += ' ';
        pending = false;
        out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
    }
    return out;
}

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

HandDrawnPlan hand_drawn_plan(std::string_view span_text, int ordinal) {
    HandDrawnPlan plan;
    plan.phrase = normalized_phrase(span_text);
    plan.ordinal = ordinal;
    plan.style = hand_drawn_style(hand_drawn_seed(plan.phrase, ordinal, 0));
    return plan;
}

std::vector<HandDrawnStroke> hand_drawn_underline(double length, double em, uint64_t seed, HandDrawnStyle style) {
    std::vector<HandDrawnStroke> out;
    if (length <= 0 || em <= 0) return out;
    // Not the style draw's stream: the style comes from `seed` itself, so offset it to keep jitter independent.
    Rng rng{seed ^ 0x2545F4914F6CDD1Dull};
    const double over = 0.05 * length, jitter = 0.02 * em, arch = arch_height(length, em);
    Curve c;
    if (style == HandDrawnStyle::Brush) {
        // One filled shape around an arched centerline, pointed at both ends: it
        // lands heavy early and trails off into a long thin tail.
        centerline(rng, -over, length + over, 0, end_rise(rng, em), arch, jitter, c);
        const double peak = 0.07 * em;
        const double heaviest = rng.range(0.22, 0.38);           // where along the stroke it is thickest
        const double skew = std::log(0.5) / std::log(heaviest);  // t^skew reaches 1/2 there
        HandDrawnStroke s;
        s.filled = true;
        std::vector<Point> lower;
        for (int i = 0; i <= kSamples; ++i) {
            const double t = static_cast<double>(i) / kSamples;
            const Point p = bezier(c, t);
            const double half = peak / 2 * std::pow(std::sin(kPi * std::pow(t, skew)), 0.6);
            s.points.push_back({p.x, p.y + half});
            lower.push_back({p.x, p.y - half});
        }
        s.points.insert(s.points.end(), lower.rbegin(), lower.rend());
        out.push_back(std::move(s));
    } else {
        // Two quick pen strokes: the full one, then a shorter one a little below.
        const double rise = end_rise(rng, em);
        centerline(rng, -over, length + over, 0, rise, arch, jitter, c);
        out.push_back(polyline(c, 0.045 * em));
        const double len2 = (length + 2 * over) * rng.range(0.80, 0.92);
        const double x0 = -over + rng.range(0.02, 0.08) * length;
        // The quicker second pass keeps roughly the first one's slope, so it stays below it,
        // with its own arch and lean, sized to its own length.
        const double rise2 = rise * len2 / (length + 2 * over) + rng.range(-0.02, 0.02) * em;
        centerline(rng, x0, x0 + len2, -0.09 * em + rise * (x0 + over) / (length + 2 * over), rise2,
                   arch_height(len2, em) * rng.range(0.85, 1.1), jitter, c);
        out.push_back(polyline(c, 0.035 * em));
    }
    // Hang the strokes from the top of the first one's arch: the arch peaks at the
    // stroke baseline and the ends drop below it, so it never rises into the words.
    const HandDrawnStroke& first = out.front();
    const size_t n = first.filled ? first.points.size() / 2 : first.points.size();
    double top = -1e300;
    for (size_t i = 0; i < n; ++i) {
        const double y = first.filled ? (first.points[i].y + first.points[first.points.size() - 1 - i].y) / 2
                                      : first.points[i].y;
        top = std::max(top, y);
    }
    for (auto& s : out)
        for (auto& p : s.points) p.y -= top;
    return out;
}

}  // namespace engine::text
