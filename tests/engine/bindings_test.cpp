// Text bindings (CONTRACTS.md section 3): the slide sources stage displays use.
// SPDX-License-Identifier: MPL-2.0
#include <gtest/gtest.h>

#include "core/bindings.h"

using namespace engine;

namespace {

v1::Slide slide(std::initializer_list<const char*> boxes, const char* label = "") {
    v1::Slide s;
    s.set_label(label);
    s.set_notes("watch the band");
    (*s.mutable_metadata())["key"] = "G";
    for (const char* b : boxes) s.add_elements()->mutable_text()->add_runs()->set_text(b);
    s.add_elements()->mutable_shape();  // non-text elements contribute nothing
    return s;
}

}  // namespace

TEST(Bindings, SlideTextJoinsEveryTextBoxWithLineBreaks) {
    EXPECT_EQ(slide_text(slide({"Amazing grace", "how sweet the sound"})), "Amazing grace\nhow sweet the sound");
    EXPECT_EQ(slide_text(slide({})), "");
}

TEST(Bindings, ExpandsCurrentAndNextSlideSources) {
    const v1::Slide cur = slide({"Line one"}, "Verse 1"), next = slide({"Line two"}, "Chorus");
    BindingContext ctx{&cur, &next, "Amazing Grace"};
    EXPECT_EQ(expand_bindings("{slide.current.text}", ctx), "Line one");
    EXPECT_EQ(expand_bindings("Next: {slide.next.text} ({slide.next.label})", ctx), "Next: Line two (Chorus)");
    EXPECT_EQ(expand_bindings("{slide.current.label} / {slide.current.notes}", ctx), "Verse 1 / watch the band");
    EXPECT_EQ(expand_bindings("Key {slide.current.metadata.key}", ctx), "Key G");
    EXPECT_EQ(expand_bindings("{presentation.name}", ctx), "Amazing Grace");
}

TEST(Bindings, MissingSlidesAndUnknownSourcesAreEmpty) {
    BindingContext none;
    EXPECT_EQ(expand_bindings("[{slide.current.text}][{slide.next.label}]", none), "[][]");
    const v1::Slide cur = slide({"x"});
    EXPECT_EQ(expand_bindings("a{no.such.source}b", {&cur, nullptr, ""}), "ab");
}

TEST(Bindings, FormatsAreIgnoredForTextAndBracesEscape) {
    const v1::Slide cur = slide({"x"});
    BindingContext ctx{&cur, nullptr, ""};
    EXPECT_EQ(expand_bindings("{slide.current.text|upper}", ctx), "x");
    EXPECT_EQ(expand_bindings("{{literal}} {slide.current.text}", ctx), "{literal} x");
    EXPECT_EQ(expand_bindings("unclosed {slide", ctx), "unclosed {slide");
}

TEST(Bindings, BindingsInsideSlideTextAreNotExpanded) {
    const v1::Slide cur = slide({"{slide.next.text}"}), next = slide({"no"});
    EXPECT_EQ(expand_bindings("{slide.current.text}", {&cur, &next, ""}), "{slide.next.text}");
}

TEST(Bindings, ExpandsRunsAndKeepsTheirStyle) {
    v1::TextElement t;
    auto* r = t.add_runs();
    r->set_text("{slide.current.text}");
    r->mutable_style()->set_size_pt(64);
    t.add_runs()->set_text("plain");
    EXPECT_TRUE(has_bindings(t));
    const v1::Slide cur = slide({"Amazing grace"});
    const v1::TextElement out = with_bindings_expanded(t, {&cur, nullptr, ""});
    ASSERT_EQ(out.runs_size(), 2);
    EXPECT_EQ(out.runs(0).text(), "Amazing grace");
    EXPECT_EQ(out.runs(0).style().size_pt(), 64);
    EXPECT_EQ(out.runs(1).text(), "plain");

    v1::TextElement none;
    none.add_runs()->set_text("Next:");
    EXPECT_FALSE(has_bindings(none));
}

namespace {

// Cocoa-style RTF the way the app writes slides: bold also switches to the bold face.
v1::Slide rtf_slide(const char* body) {
    v1::Slide s;
    std::string rtf =
        "{\\rtf1\\ansi\\cocoartf2822{\\fonttbl\\f0\\fswiss Helvetica;\\f1\\fswiss Helvetica-Bold;"
        "\\f2\\fnil Brittany-Signature;}{\\colortbl;\\red255\\green255\\blue255;\\red233\\green30\\blue99;}"
        "\\pard\\qc\\f0\\fs48\\cf1 ";
    rtf += body;
    rtf += "}";
    s.add_elements()->mutable_text()->set_rtf(rtf);
    return s;
}

v1::TextElement bound(const char* text) {
    v1::TextElement t;
    auto* r = t.add_runs();
    r->set_text(text);
    r->mutable_style()->set_font_family("Avenir Next");
    r->mutable_style()->set_size_pt(64);
    r->mutable_style()->mutable_fill()->set_r(1);
    r->mutable_style()->mutable_fill()->set_g(1);
    r->mutable_style()->mutable_fill()->set_b(1);
    r->mutable_style()->mutable_fill()->set_a(1);
    return t;
}

const v1::TextRun* run_with(const v1::TextElement& t, const std::string& text) {
    for (const auto& r : t.runs())
        if (r.text() == text) return &r;
    return nullptr;
}

std::string joined(const v1::TextElement& t) {
    std::string out;
    for (const auto& r : t.runs()) out += r.text();
    return out;
}

}  // namespace

TEST(Bindings, SlideTextKeepsTheSlidesEmphasis) {
    const v1::Slide cur = rtf_slide(
        "Amazing \\f1\\b grace\\f0\\b0  how \\cf2 sweet\\cf1  the \\i sound\\i0 \\par "
        "that \\ul saved\\ulnone  a \\f2 wretch\\f0  like me");
    const v1::TextElement out = with_bindings_expanded(bound("Now: {slide.current.text}"), {&cur, nullptr, ""});
    EXPECT_EQ(joined(out), "Now: Amazing grace how sweet the sound\nthat saved a wretch like me");

    // Plain words keep the lower third's own style.
    const v1::TextRun* plain = run_with(out, "Amazing ");
    ASSERT_NE(plain, nullptr);
    EXPECT_EQ(plain->style().font_family(), "Avenir Next");
    EXPECT_EQ(plain->style().font_postscript_name(), "");
    EXPECT_EQ(plain->style().size_pt(), 64);
    EXPECT_LT(plain->style().weight(), 600u);
    EXPECT_FALSE(plain->style().italic());
    EXPECT_FLOAT_EQ(plain->style().fill().g(), 1);
    ASSERT_NE(run_with(out, "Now: "), nullptr);

    const v1::TextRun* bold = run_with(out, "grace");
    ASSERT_NE(bold, nullptr);
    EXPECT_GE(bold->style().weight(), 600u);
    EXPECT_EQ(bold->style().font_family(), "Avenir Next");  // the bold face is not a different font
    EXPECT_EQ(bold->style().font_postscript_name(), "");
    EXPECT_EQ(bold->style().size_pt(), 64);

    const v1::TextRun* color = run_with(out, "sweet");
    ASSERT_NE(color, nullptr);
    EXPECT_NEAR(color->style().fill().r(), 233 / 255.0f, 1e-6);
    EXPECT_NEAR(color->style().fill().g(), 30 / 255.0f, 1e-6);

    const v1::TextRun* italic = run_with(out, "sound");
    ASSERT_NE(italic, nullptr);
    EXPECT_TRUE(italic->style().italic());

    const v1::TextRun* underline = run_with(out, "saved");
    ASSERT_NE(underline, nullptr);
    EXPECT_TRUE(underline->style().underline());

    const v1::TextRun* script = run_with(out, "wretch");
    ASSERT_NE(script, nullptr);
    EXPECT_EQ(script->style().font_postscript_name(), "Brittany-Signature");
    EXPECT_EQ(script->style().size_pt(), 64);
}

TEST(Bindings, SlideTextBaseStyleIsNotEmphasis) {
    // A slide set entirely in bold pink has nothing emphasized.
    const v1::Slide cur = rtf_slide("\\f1\\b\\cf2 Amazing grace");
    const v1::TextElement out = with_bindings_expanded(bound("{slide.current.text}"), {&cur, nullptr, ""});
    ASSERT_EQ(out.runs_size(), 1);
    EXPECT_EQ(out.runs(0).text(), "Amazing grace");
    EXPECT_LT(out.runs(0).style().weight(), 600u);
    EXPECT_FLOAT_EQ(out.runs(0).style().fill().g(), 1);
    EXPECT_EQ(out.runs(0).style().font_family(), "Avenir Next");
}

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

TEST(Bindings, SlideTextWithHandDrawnBaseStyleAddsNoUnderline) {
    // Most characters are hand-drawn, so that is the slide's base style: the lower third's own style stands.
    v1::Slide cur = rtf_slide("\\ulth a long hand drawn phrase here\\ulnone  hi");
    cur.mutable_elements(0)->mutable_text()->set_hand_drawn_underlines(true);
    const v1::TextElement out = with_bindings_expanded(bound("{slide.current.text}"), {&cur, nullptr, ""});
    ASSERT_GT(out.runs_size(), 0);
    for (const auto& r : out.runs()) {
        EXPECT_FALSE(r.style().underline()) << r.text();
        EXPECT_EQ(r.style().underline_style(), v1::UNDERLINE_STYLE_UNSPECIFIED) << r.text();
    }
}

TEST(Bindings, SlideTextHandDrawnRunOverASingleUnderlinedBase) {
    // The base style is a single underline (most characters), so a hand-drawn run still differs from it.
    v1::Slide cur = rtf_slide("\\ul a long single underlined base\\ulnone  \\ulth go\\ulnone");
    cur.mutable_elements(0)->mutable_text()->set_hand_drawn_underlines(true);
    const v1::TextElement out = with_bindings_expanded(bound("{slide.current.text}"), {&cur, nullptr, ""});
    const v1::TextRun* hd = run_with(out, "go");
    ASSERT_NE(hd, nullptr);
    EXPECT_TRUE(hd->style().underline());
    EXPECT_EQ(hd->style().underline_style(), v1::UNDERLINE_STYLE_HAND_DRAWN);
}

TEST(Bindings, SlideTextThickUnderlineWithoutTheFlagStaysThick) {
    const v1::Slide cur = rtf_slide("His love \\ulth never fails\\ulnone  and");
    const v1::TextElement out = with_bindings_expanded(bound("{slide.current.text}"), {&cur, nullptr, ""});
    const v1::TextRun* thick = run_with(out, "never fails");
    ASSERT_NE(thick, nullptr);
    EXPECT_TRUE(thick->style().underline());
    EXPECT_EQ(thick->style().underline_style(), v1::UNDERLINE_STYLE_THICK);
}

TEST(Bindings, SlideTextPlainUnderlineHasNoUnderlineStyle) {
    const v1::Slide cur = rtf_slide("His love \\ul never fails\\ulnone  and");
    const v1::TextElement out = with_bindings_expanded(bound("{slide.current.text}"), {&cur, nullptr, ""});
    const v1::TextRun* plain = run_with(out, "never fails");
    ASSERT_NE(plain, nullptr);
    EXPECT_TRUE(plain->style().underline());
    EXPECT_EQ(plain->style().underline_style(), v1::UNDERLINE_STYLE_UNSPECIFIED);
}
