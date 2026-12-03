# Hand-drawn underline for emphasis — design

Status: approved 2026-11-29 (prototype, `v1-prototype` branch in both repos).

## Goal

Words a design preset marks for a hand-drawn underline get one, on every
output: program, confidence display and livestream lower third. First user:
Richwoods' gold "Black Diamond Emphasis" words. A multi-word phrase gets one
continuous stroke.

## Decisions

| Question | Decision |
| --- | --- |
| Where it shows | Everywhere the text goes: program and stage outputs |
| What triggers it | The preset's style rule (`"underline": "hand_drawn"`), not the font or color |
| Look | Two styles: **A** brush swoosh (filled, tapered, rising slightly right) and **B** double pass (two round-capped strokes, second shorter and offset) |
| Which style | Chosen per phrase from a stable seed, never per take |
| Encoding in slide RTF | `\ulth` (thick underline), which Cocoa round-trips; `\ulwave`/`\ulhwave` do not |
| Scope of the reinterpretation | Only in text elements the importer flagged; `\ulth` elsewhere stays a straight thick underline |

## Data flow

1. **Preset.** The Richwoods rules `rw-style-bold-scripture-emphasis` and
   `rw-style-scripture-comment-emphasis` add `"underline": "hand_drawn"` to
   their `then` style. The preset file is outside the repo
   (`~/Library/Application Support/Presenter/presets/richwoods.json`).
2. **Importer** (`PresentationMacUI/importers/core.design-import`). The
   style pass treats `underline` as a run modifier (it sets the segment's
   `underline` flag); for the value `"hand_drawn"` it also records
   `underline_style: "hand_drawn"` in the segment's style (body segments
   only; the scripture reference box is out of scope). A run with it is written with `\ulth` (ended by the run's group),
   and the adapter builds engine `TextElement`s directly, so it sets
   `el.text.hand_drawn_underlines = True` itself. No importer.proto change.
3. **Engine model** (`proto/engine/v1/document.proto`, CONTRACTS.md):
   - `TextElement.hand_drawn_underlines` (bool, field 11): thick underlines in
     this element's RTF draw hand-drawn.
   - `TextStyle.underline_style` (enum `UnderlineStyle`, field 12):
     `UNDERLINE_STYLE_UNSPECIFIED` (= single when `underline` is set),
     `SINGLE`, `THICK`, `HAND_DRAWN`. Runs (no Cocoa round trip) may say
     `HAND_DRAWN` directly.
   - `text::CharStyle` gains `UnderlineKind underline_kind` (Single, Thick,
     HandDrawn), set by `\ul` / `\ulth` / `\ulnone`, and by
     `styled_text_of` from `underline_style`. `styled_text_of` upgrades Thick
     to HandDrawn when the element's `hand_drawn_underlines` is set.
4. **Stage outputs.** `with_bindings_expanded` carries emphasis from the
   slide's styled text (`emphasized()` in `core/bindings.cpp`). A run whose
   kind is HandDrawn and differs from the slide's base style sets the output
   run's `underline = true`, `underline_style = HAND_DRAWN`.

## Drawing (`src/text/coretext_layout.cpp`)

- **Spans.** After framesetting, collect character ranges whose run style is
  HandDrawn. Merge neighbouring ranges separated only by whitespace into one
  span, so "never fails" is one span even when split across runs. Span rules as
  built: whitespace (space, tab, U+00A0, newline, U+2028) is trimmed from both
  ends of a span; spans merge across gaps of spaces, tabs and U+2028 within a
  paragraph, never across a paragraph break. A piece whose right-to-left line
  runs backwards is drawn from its smaller x offset.
- **Lines.** For each `CTLine`, intersect each span with the line's string
  range; each piece is one stroke from the x offset of its first character to
  the trailing edge of its last non-whitespace character. A phrase that wraps
  gets one stroke per line.
- **Geometry.** Stroke spans the piece's width plus 5% overshoot each side.
  Each stroke arches up (Jason, 2026-11-29: "more of a curve", "going up",
  "ends shouldn't be so symmetrical"): its high point rises above the line
  between its ends by 3% of its length, clamped to 0.05–0.16 em, and leans
  toward one end (inner control points lift unevenly, lean 35–65%). The ends
  sit 0.04–0.08 em apart in height, either way. The brush is heaviest at
  22–38% of its length and trails off. Strokes hang from the top of the first
  stroke's arch, so the arch peaks at the stroke baseline and never rises into
  the words; the ends drop below it. The double pass's second stroke keeps the
  first one's slope (±0.02 em) so it stays below it, with its own arch and lean.
  Vertical position: the font's underline position (`CTFontGetUnderlinePosition`)
  plus 0.08 em further down. Thickness from the font size of the piece's first
  character: style A peaks at 0.07 em, style B strokes are 0.045 em and
  0.035 em.
- **Order and color.** Drawn before the glyphs (descenders overlap it), in the
  color of the piece's first character.
- **No CT underline.** HandDrawn runs do not set
  `kCTUnderlineStyleAttributeName`.

## Stable randomness

The phrase is normalized before hashing: Unicode case-folded (so a `\caps`
run, which displays uppercase, matches the same words in mixed case), every run
of whitespace (space, tab, U+00A0, newline, U+2028) collapsed to one ASCII
space, and the ends trimmed. `normalized_phrase` in `hand_drawn.cpp` owns the
whitespace rule and ASCII lowercasing; `coretext_layout.cpp` case-folds the
substring first (`CFStringFold`). The ordinal counts spans with the same
normalized phrase in the element.

Seed = FNV-1a 64 of the normalized phrase + `#` + its ordinal + `#` + the
line-piece index. The style (A or B) is chosen per phrase, not per piece:
`hand_drawn_style(hand_drawn_seed(phrase, ordinal, 0))`, the top bit of a
splitmix64 PRNG's first draw. `hand_drawn_underline(length, em, seed, style)`
takes that style explicitly and draws its jitter from a fresh PRNG seeded with
the piece's own seed (control point offsets within ±0.02 em, B's second-stroke
length 80-92%). No time, address or global state goes in.

Guarantee: the same normalized phrase with the same ordinal gets the same style
in every output and every take. Per-line jitter may differ when wrapping
differs between outputs. A phrase repeated across text boxes that a stage
output joins into one element can get a different ordinal there, and so a
different style. The same holds for a phrase broken by an RTF `\line`: it is
one span in the program output but two on stage outputs.

Any platform seam must case-fold exactly as `CFStringFold(kCFCompareCaseInsensitive)`
does before `normalized_phrase`, or non-ASCII phrases seed differently. The
jitter PRNG is seeded with `seed ^ 0x2545F4914F6CDD1D` so it is independent of
the style draw.

## Tests (each fails before its code exists)

1. `rtf_test`: `\ulth` parses as Thick; `\ulth` in an element with
   `hand_drawn_underlines` resolves to HandDrawn via `styled_text_of`; `\ul`
   stays Single.
2. `bindings_test`: a hand-drawn word in an RTF slide expands to a run with
   `underline_style == HAND_DRAWN`; base-style hand-drawn is not emphasis.
3. `text_layout_test`:
   - ink below the baseline under the space in "never fails" (continuity);
   - two rasterizations are byte-identical (stability);
   - a `\ul` single-underline render is unchanged by the feature;
   - a phrase wrapped across two lines has ink under both lines.
4. Importer (`tests/`): the Richwoods preset turns a scripture bold word into
   `\ulth` and sets `hand_drawn_underlines`.
5. Visual check: render a Richwoods scripture slide and a lower third to PNG.

## Out of scope

- pp7gen and WorshipKit design-rules vocabulary (`docs/design_rules.md`,
  `ruleVocabulary.ts`) don't learn `hand_drawn`; the prototype's import code
  diverges from pp7gen parity for this one attribute. Re-exporting the preset
  with `scripts/export_worshipkit_preset.rb` would drop it.
- A draw-on animation.
- Hand-drawn underlines in the native slide editor's own rendering beyond what
  the shared rasterizer gives.
