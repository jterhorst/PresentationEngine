// SPDX-License-Identifier: MPL-2.0
#include "core/bindings.h"

#include <algorithm>
#include <vector>

#include "text/rtf.h"

namespace engine {

std::string slide_text(const v1::Slide& slide) {
    std::string out;
    for (const auto& e : slide.elements()) {
        if (!e.has_text()) continue;
        if (!out.empty()) out += '\n';
        out += text::styled_text_of(e.text()).plain();
    }
    return out;
}

namespace {

std::string value_of(std::string_view source, const BindingContext& ctx) {
    auto slide_source = [&](std::string_view rest, const v1::Slide* s) -> std::string {
        if (!s) return {};
        if (rest == "text") return slide_text(*s);
        if (rest == "label") return s->label();
        if (rest == "notes") return s->notes();
        constexpr std::string_view meta = "metadata.";
        if (rest.substr(0, meta.size()) == meta) {
            auto it = s->metadata().find(std::string(rest.substr(meta.size())));
            return it == s->metadata().end() ? std::string() : it->second;
        }
        return {};
    };
    constexpr std::string_view cur = "slide.current.", next = "slide.next.";
    if (source.substr(0, cur.size()) == cur) return slide_source(source.substr(cur.size()), ctx.current);
    if (source.substr(0, next.size()) == next) return slide_source(source.substr(next.size()), ctx.next);
    if (source == "presentation.name") return std::string(ctx.presentation_name);
    return {};  // unknown or not built yet: empty text
}

// The slide whose styled text `source` stands for ("slide.current.text"), or nullptr.
const v1::Slide* styled_slide_of(std::string_view source, const BindingContext& ctx) {
    if (source == "slide.current.text") return ctx.current;
    if (source == "slide.next.text") return ctx.next;
    return nullptr;
}

// Walks `text`, handing literal stretches to `literal` and binding sources (format stripped) to `binding`.
template <class Literal, class Binding>
void scan(std::string_view text, Literal&& literal, Binding&& binding) {
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        if ((c == '{' || c == '}') && i + 1 < text.size() && text[i + 1] == c) {  // "{{" / "}}"
            literal(text.substr(i, 1));
            i += 2;
            continue;
        }
        if (c == '{') {
            const size_t close = text.find('}', i + 1);
            if (close == std::string_view::npos) {  // unterminated: literal
                literal(text.substr(i));
                break;
            }
            std::string_view body = text.substr(i + 1, close - i - 1);
            binding(body.substr(0, body.find('|')));  // text values take no format
            i = close + 1;
            continue;
        }
        const size_t next = text.find_first_of("{}", i + 1);
        literal(text.substr(i, next == std::string_view::npos ? std::string_view::npos : next - i));
        i = next == std::string_view::npos ? text.size() : next;
    }
}

// The style most of the slide's text is set in. Emphasis is whatever differs from it.
text::CharStyle base_style(const std::vector<text::StyledText>& boxes) {
    std::vector<std::pair<text::CharStyle, size_t>> counts;
    for (const auto& box : boxes)
        for (const auto& p : box.paragraphs)
            for (const auto& r : p.runs) {
                if (r.text.empty()) continue;
                auto it = std::find_if(counts.begin(), counts.end(), [&](const auto& c) { return c.first == r.style; });
                if (it == counts.end()) counts.emplace_back(r.style, r.text.size());
                else it->second += r.text.size();
            }
    if (counts.empty()) return {};
    return std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
               return a.second < b.second;
           })->first;
}

// "Helvetica-Bold" -> "Helvetica": PostScript names put the face after a hyphen, so
// a bold or italic face of the base font is not a font change.
std::string_view family_of(std::string_view font) { return font.substr(0, font.find('-')); }

// `style` (the binding's) plus the run's emphasis over the slide's base style.
// Size and the base font and color stay the stage layout's.
v1::TextStyle emphasized(v1::TextStyle style, const text::CharStyle& run, const text::CharStyle& base) {
    if (run.bold && !base.bold) style.set_weight(std::max<uint32_t>(style.weight(), 700));
    if (run.italic && !base.italic) style.set_italic(true);
    if (run.underline && !(base.underline && base.underline_kind == run.underline_kind)) {
        style.set_underline(true);
        if (run.underline_kind == text::UnderlineKind::HandDrawn) style.set_underline_style(v1::UNDERLINE_STYLE_HAND_DRAWN);
        else if (run.underline_kind == text::UnderlineKind::Thick) style.set_underline_style(v1::UNDERLINE_STYLE_THICK);
    }
    if (run.caps && !base.caps) style.set_text_case(v1::TEXT_CASE_UPPER);
    if (!(run.color == base.color)) {
        auto* f = style.mutable_fill();
        f->set_r(run.color.r);
        f->set_g(run.color.g);
        f->set_b(run.color.b);
        f->set_a(run.color.a);
    }
    if (family_of(run.font) != family_of(base.font)) style.set_font_postscript_name(run.font);
    return style;
}

// Appends the slide's text (as slide_text() joins it) as runs in `style`, keeping its emphasis.
void append_slide_runs(const v1::Slide& slide, const v1::TextStyle& style, v1::TextElement& out) {
    std::vector<text::StyledText> boxes;
    for (const auto& e : slide.elements())
        if (e.has_text()) boxes.push_back(text::styled_text_of(e.text()));
    const text::CharStyle base = base_style(boxes);
    const int first = out.runs_size();
    bool any = false;
    auto add = [&](const std::string& t, const v1::TextStyle& st) {
        if (t.empty()) return;
        any = true;
        if (out.runs_size() > first) {
            v1::TextRun* last = out.mutable_runs(out.runs_size() - 1);
            if (last->style().SerializeAsString() == st.SerializeAsString()) {
                last->mutable_text()->append(t);
                return;
            }
        }
        v1::TextRun* r = out.add_runs();
        r->set_text(t);
        *r->mutable_style() = st;
    };
    for (const auto& box : boxes) {
        if (any) add("\n", style);
        for (size_t p = 0; p < box.paragraphs.size(); ++p) {
            if (p > 0) add("\n", style);
            for (const auto& r : box.paragraphs[p].runs) add(r.text, emphasized(style, r.style, base));
        }
    }
}

}  // namespace

std::string expand_bindings(std::string_view text, const BindingContext& ctx) {
    std::string out;
    out.reserve(text.size());
    scan(text, [&](std::string_view s) { out += s; }, [&](std::string_view source) { out += value_of(source, ctx); });
    return out;
}

bool has_bindings(const v1::TextElement& text) {
    for (const auto& r : text.runs()) {
        const std::string& t = r.text();
        for (size_t i = 0; (i = t.find('{', i)) != std::string::npos;) {
            if (i + 1 < t.size() && t[i + 1] == '{') {
                i += 2;
                continue;
            }
            if (t.find('}', i + 1) != std::string::npos) return true;
            break;
        }
    }
    return false;
}

v1::TextElement with_bindings_expanded(const v1::TextElement& text, const BindingContext& ctx) {
    v1::TextElement out = text;
    out.clear_runs();
    for (const auto& r : text.runs()) {
        std::string pending;
        auto flush = [&] {
            if (pending.empty()) return;
            v1::TextRun* n = out.add_runs();
            n->set_text(std::move(pending));
            *n->mutable_style() = r.style();
            pending.clear();
        };
        scan(
            r.text(), [&](std::string_view s) { pending += s; },
            [&](std::string_view source) {
                if (const v1::Slide* slide = styled_slide_of(source, ctx)) {
                    flush();
                    append_slide_runs(*slide, r.style(), out);
                } else {
                    pending += value_of(source, ctx);
                }
            });
        flush();
    }
    return out;
}

}  // namespace engine
