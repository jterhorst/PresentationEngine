# v1 prototype: what works and how to try it

The prototype is the engine (this repo) plus the native Mac app ([PresentationMacUI](https://github.com/jterhorst/PresentationMacUI)). It covers Phase 0, the Phase 1 protocol MVP and a first cut of the Phase 2 app.

## Try it (about 5 minutes)

```sh
# Engine
cd PresentationEngine
cmake -S . -B build/mac -G Ninja -DPython3_EXECUTABLE=$(which python3)   # needs: brew install cmake ninja protobuf googletest; pip install slangpy
cmake --build build/mac

# App
cd ../PresentationMacUI
scripts/setup_python.sh            # once: Python runtime for the .docx/.pages importers
scripts/build_app.sh               # build/Presenter.app, with engined bundled inside
open build/Presenter.app
```

On first launch the app creates a demo library (the engine's reference scenes plus a lyrics document built from the Lyrics template) and a "Sunday Service" playlist. It starts its own engine, which opens a **Program** window and a simulated SDI output.

1. Click a slide to take it. Use Right/Space and Left to step through it; steps continue into the next document. The live slide gets a red outline and the next one an orange outline.
2. Watch the right pane. The output previews are the engine's own frames, shared as IOSurfaces. Live layers each have a clear button, and F1–F4 also clear.
3. Press Edit (⌘E). Click a text box to edit its text, font, size, color and alignment; use Add > Box; drag to move; drag the corner handle to resize. If you edit the live slide, it shows **Out of date**. Output doesn't change until you press **Retake** (⌘R).
4. Choose File > Import… (⇧⌘I) and pick a `.docx` or `.pages` file. Set the options in the Open panel, then confirm in the review sheet. Nothing is written to the library before then.
5. Open Settings (⌘,) > Outputs. Choose a second display to make Program fullscreen there.
6. To test control handoff, run `tools/enginectl/enginectl watch` in another terminal, or connect a second client. An observer's Request control shows the controller a 6-digit PIN.

## What's in it

| Area | Status |
| --- | --- |
| Rendering | Metal compositor in linear RGBA16F, perspective 3D, nine blend modes, SDF shapes with stroke and shadow, RTF text through Core Text (containers, exclusions, shrink to fit), still images, cut and dissolve (backgrounds dissolve with the slide) |
| Outputs | Screen (window, or borderless fullscreen on a chosen display); SDI through `core.decklink` / `core.decklink-fake`, driven by the module's clock into GPU-shared buffers (zero copy), including fill + key (BGRA8, alpha drives the pair connector). Stage outputs draw a `StageLayout` with slide bindings; the app ships a confidence layout (current and next slide) and a transparent lower third for livestream keying |
| Protocol | Unix socket, Hello/Welcome, controller/observer, seat RESERVED for the resume token then VACANT, PIN handoff, LoadDocument, PatchDocument, commands, StateSnapshot plus ordered StateEvents, heartbeats with output health, previews, PNG thumbnails, IoConfigure |
| Performance gate | Per-frame counters for every reference scene, checked against `perf/baseline.json` on every PR, with zero engine allocations and zero lock waits per frame |
| App | Toolbar plus three panes from the workspace layout; libraries, playlists (references, drag to add), slide grid with engine thumbnails, live and next markers, output previews and health, live layers, Edit mode (strip, canvas, inspector), import with review sheet and templates, observer and PIN sheets, auto-reconnect with the resume token |

Tests: `ctest` in `build/mac` (engine, 64 tests including the protocol end to end), `swift test` (app core, 27 tests, one against a real engine), and `scripts/test_importers.sh`.

## Prototype shortcuts (deliberate, to revisit)

- **Preview transport.** Previews use global IOSurface IDs over the Unix socket, not the contract's XPC mach-port transport. Global surfaces are deprecated but work for unsandboxed local processes.
- **One engine thread.** Control and rendering share the main thread. The counters measure only the frame itself. Splitting control from rendering is the first Phase 1 hardening item.
- **Media.** The engine reads `hint_path` directly (`media.local_path`); there is no upload or media store yet. Stills only; video comes next.
- **Configuration.** IoConfigure rebuilds every output, not a diff.
- **Edit canvas.** It shows the engine's render, a round trip per edit. Local rendering through the shared C++ layout library comes later.
- **Stage bindings.** Slide and presentation sources only (`slide.current.*`, `slide.next.*`, `presentation.name`); clock, timers and plugin values render empty. Bindings expand in text runs, not inside RTF. They re-expand when what's live changes rather than every frame (the same result for these sources), and text rasterizes on a background queue, so a stage element can show its previous text for a frame or two after a take. "Next" is the next slide in document order. Stage outputs have no reference scene yet.
- **Missing pieces.** There is no NDI, plugins or the web UI yet.
- **DeckLink.** The SDK adapter builds with `-DDECKLINK_SDK_DIR=...` (see `modules/decklink/README.md`) but is untested on hardware, and the app can only choose the simulated Duo 2 until the protocol lists devices.
