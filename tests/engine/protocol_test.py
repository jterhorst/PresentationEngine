#!/usr/bin/env python3
"""Protocol integration tests: a real headless engined (with the simulated
Duo 2 SDI output) driven by scripted clients over the Unix socket.

Covers the Phase 1 MVP: handshake and roles, observer permissions, documents
and revisions (stale + Retake), commands and ordered state events,
heartbeats with output health, thumbnails, previews, control handoff by PIN,
reconnect with a resume token, and version mismatch.

    python3 tests/engine/protocol_test.py <path/to/engined>
"""
import ctypes
import ctypes.util
import os
import pathlib
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "enginectl"))

failures = 0


def check(cond, what):
    global failures
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        failures += 1


def read_surface(surface_id):
    """BGRA pixels of an engine preview IOSurface: (width, height, rows of bytes)."""
    io = ctypes.CDLL(ctypes.util.find_library("IOSurface"))
    cf = ctypes.CDLL(ctypes.util.find_library("CoreFoundation"))
    io.IOSurfaceLookup.restype = ctypes.c_void_p
    io.IOSurfaceLookup.argtypes = [ctypes.c_uint32]
    for f in ("IOSurfaceGetWidth", "IOSurfaceGetHeight", "IOSurfaceGetBytesPerRow"):
        getattr(io, f).restype = ctypes.c_size_t
        getattr(io, f).argtypes = [ctypes.c_void_p]
    io.IOSurfaceGetBaseAddress.restype = ctypes.c_void_p
    io.IOSurfaceGetBaseAddress.argtypes = [ctypes.c_void_p]
    io.IOSurfaceLock.argtypes = io.IOSurfaceUnlock.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p]
    cf.CFRelease.argtypes = [ctypes.c_void_p]
    ref = io.IOSurfaceLookup(surface_id)
    if not ref:
        return 0, 0, []
    io.IOSurfaceLock(ref, 1, None)  # read-only
    w, h, bpr = io.IOSurfaceGetWidth(ref), io.IOSurfaceGetHeight(ref), io.IOSurfaceGetBytesPerRow(ref)
    base = io.IOSurfaceGetBaseAddress(ref)
    rows = [ctypes.string_at(base + y * bpr, w * 4) for y in range(h)]
    io.IOSurfaceUnlock(ref, 1, None)
    cf.CFRelease(ref)
    return w, h, rows


def stage_layouts(pb):
    """The app's two built-in layouts: a keyed lower third and a confidence monitor."""
    def text(eid, frame, source, size, color):
        e = pb.Element(id=eid)
        e.transform.position.x, e.transform.position.y = frame[0], frame[1]
        e.transform.size.x, e.transform.size.y = frame[2], frame[3]
        e.text.fit = pb.TEXT_FIT_SHRINK_TO_FIT
        e.text.paragraph.align = pb.TEXT_ALIGN_CENTER
        r = e.text.runs.add(text=source)
        r.style.font_postscript_name = "Helvetica-Bold"
        r.style.size_pt = size
        r.style.fill.r, r.style.fill.g, r.style.fill.b, r.style.fill.a = color
        r.style.shadow.color.a = 0.8
        r.style.shadow.offset.y = 3
        r.style.shadow.blur_radius = 6
        return e
    lower = pb.StageLayout(id="lower-third", name="Lower third", background=pb.Color(a=0))
    lower.elements.append(text("lt-text", (160, 800, 1600, 220), "{slide.current.text}", 56, (1, 1, 1, 1)))
    conf = pb.StageLayout(id="confidence", name="Confidence", background=pb.Color(a=1))
    conf.elements.append(text("cf-now", (60, 60, 1800, 600), "{slide.current.text}", 90, (1, 1, 1, 1)))
    conf.elements.append(text("cf-next", (60, 720, 1800, 300), "Next: {slide.next.text}", 54, (1, 0.8, 0.2, 1)))
    return [lower, conf]


def main():
    engined = sys.argv[1]
    # enginectl's loader generates the Python protos.
    import importlib.machinery
    import importlib.util
    loader = importlib.machinery.SourceFileLoader("enginectl", str(ROOT / "tools/enginectl/enginectl"))
    spec = importlib.util.spec_from_loader("enginectl", loader)
    ctl = importlib.util.module_from_spec(spec)
    loader.exec_module(ctl)
    pb = ctl.load_protos()
    from engine_client import Client, EngineError

    # Short socket path: sun_path is 104 bytes.
    sock = os.path.join(tempfile.mkdtemp(prefix="eng", dir="/tmp"), "e.sock")
    proc = subprocess.Popen([engined, "--serve", "--headless", "--fake-sdi", "--socket", sock],
                            stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.05)

        # --- handshake and roles ---
        a = Client(pb, sock)
        wa = a.hello(kind=pb.CLIENT_KIND_UI, name="UI A")
        check(wa.role == pb.ROLE_CONTROLLER, "first UI is the controller")
        check(set(wa.capabilities) >= {"thumbnails.png", "document.patch", "preview.iosurface"},
              "capabilities negotiated")
        check(a.wait_for("state_snapshot").HasField("state_snapshot"), "snapshot after Welcome")
        a.wait_for("plugin_catalog")

        b = Client(pb, sock)
        wb = b.hello(kind=pb.CLIENT_KIND_UI, name="UI B")
        check(wb.role == pb.ROLE_OBSERVER, "second UI observes")
        try:
            b.request(command=pb.Command(clear_layer=pb.ClearLayer(layer=pb.LAYER_TARGET_ALL)))
            check(False, "observer commands are refused")
        except EngineError as e:
            check(e.error.code == pb.ERROR_CODE_NOT_CONTROLLER, "observer commands are refused (NOT_CONTROLLER)")

        # --- documents ---
        doc = ctl.scene_document(pb, ROOT / "scenes/02_lyrics_dissolve.scene.json")
        r = a.request(load_document=pb.LoadDocument(document=doc))
        check(r.reply.ok.revision == 1, "LoadDocument assigns revision 1")
        got = b.wait_for("document").document.document
        check(got.revision == 1 and got.presentations[0].id == "amazing-grace", "observers get the DocumentSnapshot")

        missing = pb.Document()
        missing.CopyFrom(doc)
        missing.media.add(id="nope", hint_path="/does/not/exist.png", kind=pb.MEDIA_KIND_IMAGE)
        try:
            a.request(load_document=pb.LoadDocument(document=missing))
            check(False, "missing media is refused")
        except EngineError as e:
            check(e.error.code == pb.ERROR_CODE_MEDIA_MISSING and e.error.field_path.startswith("media["),
                  "missing media is refused (MEDIA_MISSING + field_path)")

        # --- commands and ordered state events ---
        a.request(command=pb.Command(take_slide=pb.TakeSlide(presentation_id="amazing-grace", slide_id="s1")))
        ev = b.wait_for("state_event", 3, lambda m: m.state_event.HasField("slide_changed")).state_event
        check(ev.slide_changed.slide_id == "s1", "take -> StateEvent.slide_changed to observers")
        first_rev = ev.state_revision
        a.request(command=pb.Command(clear_layer=pb.ClearLayer(layer=pb.LAYER_TARGET_SLIDE)))
        ev2 = b.wait_for("state_event", 3, lambda m: m.state_event.WhichOneof("event") == "layer_cleared"
                         and m.state_event.layer_cleared == pb.LAYER_TARGET_SLIDE).state_event
        check(ev2.state_revision == first_rev + 1, "state events are ordered: clear is the next revision")

        # --- revisions: edits never re-display; stale + retake ---
        a.request(command=pb.Command(take_slide=pb.TakeSlide(presentation_id="amazing-grace", slide_id="s0")))
        b.wait_for("state_event", 3, lambda m: m.state_event.HasField("slide_changed")
                   and m.state_event.slide_changed.slide_id == "s0")
        edited = pb.Document()
        edited.CopyFrom(doc)
        edited.presentations[0].slides[0].label = "Verse 1 (edited)"
        r2 = a.request(load_document=pb.LoadDocument(document=edited))
        check(r2.reply.ok.revision == 2, "second load is revision 2")
        stale = b.wait_for("state_event", 3, lambda m: m.state_event.HasField("live_slide_stale_changed")).state_event
        check(stale.live_slide_stale_changed.stale and stale.live_slide_stale_changed.taken_from_revision == 1,
              "editing the live slide flags it stale; it keeps revision 1")
        a.request(command=pb.Command(retake=pb.Retake()))
        rt = b.wait_for("state_event", 3, lambda m: m.state_event.HasField("slide_changed")).state_event
        check(rt.slide_changed.taken_from_revision == 2 and not rt.slide_changed.stale, "Retake shows revision 2")

        # --- PatchDocument ---
        slide = pb.Slide()
        slide.CopyFrom(edited.presentations[0].slides[2])
        slide.label = "patched"
        r3 = a.request(patch_document=pb.PatchDocument(base_revision=2, upserts=[
            pb.EntityUpsert(slide=slide, presentation_id="amazing-grace")]))
        check(r3.reply.ok.revision == 3, "PatchDocument upserts a slide (revision 3)")
        try:
            a.request(patch_document=pb.PatchDocument(base_revision=2))
            check(False, "stale patch is refused")
        except EngineError as e:
            check(e.error.code == pb.ERROR_CODE_STALE_REVISION, "stale patch is refused (STALE_REVISION)")

        # --- heartbeat and the SDI output ---
        # Wait for two full one-second fps windows of the SDI output.
        b.inbox = [m for m in b.inbox if m.WhichOneof("body") != "heartbeat"]
        hb = b.wait_for("heartbeat", 6, lambda m: any(o.frames_rendered > 150 for o in m.heartbeat.outputs)).heartbeat
        sdi = [o for o in hb.outputs if o.output_id == "sdi-1"]
        check(bool(sdi) and abs(sdi[0].measured_fps - 59.94) < 0.5 and sdi[0].frames_dropped == 0,
              f"heartbeat: sdi-1 at {sdi[0].measured_fps if sdi else 0:.2f} fps, no drops")
        check(hb.document_revision == 3, "heartbeat carries the document revision")

        # --- thumbnails and previews ---
        th = b.request(thumbnail_request=pb.ThumbnailRequest(presentation_id="amazing-grace", slide_id="s1",
                                                             max_size=pb.Size(width=320))).thumbnail
        check(th.png[:8] == b"\x89PNG\r\n\x1a\n" and th.size.width == 320 and th.size.height == 180,
              "thumbnail PNG 320x180")
        b.request(preview_subscribe=pb.PreviewSubscribe(output_id="sdi-1", max_size=pb.Size(width=480), max_fps=15))
        pf = b.wait_for("preview_frame", 3).preview_frame
        check(pf.surface.surface_id != 0 and pf.size.width == 480, "preview frames arrive as IOSurface ids")

        # --- stage outputs: confidence monitor and a keyed lower third ---
        staged = pb.Document()
        staged.CopyFrom(edited)
        staged.stage_layouts.extend(stage_layouts(pb))
        a.request(load_document=pb.LoadDocument(document=staged))
        mode = pb.VideoMode(size=pb.Size(width=1920, height=1080), frame_rate=pb.Rational(num=60000, den=1001))
        io = pb.IoConfigure(outputs=[
            pb.OutputConfig(id="sdi-1", kind=pb.OUTPUT_KIND_SDI, enabled=True, mode=mode,
                            pixel_format=pb.PIXEL_FORMAT_V210,
                            sdi=pb.SdiTarget(device_id="decklink:fake-duo2-0001:0"),
                            program=pb.ProgramContent(show_slide=True, show_background=True)),
            pb.OutputConfig(id="confidence", kind=pb.OUTPUT_KIND_SDI, enabled=True, mode=mode,
                            pixel_format=pb.PIXEL_FORMAT_V210,
                            sdi=pb.SdiTarget(device_id="decklink:fake-duo2-0001:1"),
                            stage=pb.StageContent(stage_layout_id="confidence")),
            pb.OutputConfig(id="livestream", kind=pb.OUTPUT_KIND_SDI, enabled=True, mode=mode,
                            sdi=pb.SdiTarget(device_id="decklink:fake-duo2-0001:2", key_mode=pb.KEY_MODE_EXTERNAL),
                            stage=pb.StageContent(stage_layout_id="lower-third")),
        ])
        a.request(io_configure=io)
        running = set()
        deadline = time.time() + 5
        while time.time() < deadline and running != {"sdi-1", "confidence", "livestream"}:
            m = a.wait_for("state_event", 3, lambda m: m.state_event.HasField("output_status"))
            st = m.state_event.output_status
            if st.state == pb.DEVICE_STATE_RUNNING:
                running.add(st.output_id)
            elif st.state == pb.DEVICE_STATE_ERROR:
                print("  output error:", st.output_id, st.message)
        check(running == {"sdi-1", "confidence", "livestream"},
              f"program, confidence and keyed lower third all run on the simulated Duo 2 ({sorted(running)})")

        a.request(command=pb.Command(take_slide=pb.TakeSlide(presentation_id="amazing-grace", slide_id="s1")))
        for out in ("confidence", "livestream"):
            a.request(preview_subscribe=pb.PreviewSubscribe(output_id=out, max_size=pb.Size(width=480), max_fps=30))
        time.sleep(0.5)

        def latest(out):
            a.inbox = [m for m in a.inbox if not (m.WhichOneof("body") == "preview_frame"
                                                    and m.preview_frame.output_id == out)]
            return read_surface(a.wait_for("preview_frame", 3, lambda m: m.preview_frame.output_id == out
                                           ).preview_frame.surface.surface_id)

        w, h, rows = latest("livestream")
        alpha = [[r[x * 4 + 3] for x in range(w)] for r in rows]
        top = max(max(r) for r in alpha[: h // 2]) if rows else 255
        band = max(max(r) for r in alpha[int(h * 0.74):]) if rows else 0
        check(bool(rows) and top == 0, "lower third: the top half is fully transparent")
        check(band > 200, f"lower third: the slide text is opaque in the bottom band (max alpha {band})")

        w, h, rows = latest("confidence")
        lit = sum(1 for r in rows for x in range(0, w, 2) if r[x * 4 + 2] > 128) if rows else 0
        check(lit > 200, f"confidence: current and next text are drawn ({lit} bright samples)")

        a.request(command=pb.Command(clear_layer=pb.ClearLayer(layer=pb.LAYER_TARGET_SLIDE)))
        time.sleep(0.3)
        w, h, rows = latest("livestream")
        check(bool(rows) and all(r[x * 4 + 3] == 0 for r in rows for x in range(w)),
              "lower third: nothing live is fully transparent")

        a.inbox = [m for m in a.inbox if m.WhichOneof("body") != "heartbeat"]
        hb = a.wait_for("heartbeat", 6, lambda m: all(o.frames_rendered > 150 for o in m.heartbeat.outputs)
                        and len(m.heartbeat.outputs) == 3).heartbeat
        slow = [(o.output_id, round(o.measured_fps, 2), o.frames_dropped) for o in hb.outputs
                if abs(o.measured_fps - 59.94) > 0.5 or o.frames_dropped]
        check(not slow, f"all three outputs at 59.94 with no drops {slow}")

        # --- control handoff by PIN ---
        b.request(control_request=pb.ControlRequest(display_name="Booth iPad"))
        issued = a.wait_for("control_pin_issued", 3).control_pin_issued
        check(len(issued.pin) == 6 and issued.requester_display_name == "Booth iPad", "PIN shown to the controller only")
        try:
            b.request(control_pin_submit=pb.ControlPinSubmit(pin="000000" if issued.pin != "000000" else "111111"))
            check(False, "wrong PIN refused")
        except EngineError as e:
            check(e.error.code == pb.ERROR_CODE_PIN_INVALID, "wrong PIN refused (PIN_INVALID)")
        b.request(control_pin_submit=pb.ControlPinSubmit(pin=issued.pin))
        ra = a.wait_for("role_changed", 3, lambda m: m.role_changed.your_role == pb.ROLE_OBSERVER).role_changed
        rb = b.wait_for("role_changed", 3, lambda m: m.role_changed.your_role == pb.ROLE_CONTROLLER).role_changed
        check(ra.your_role == pb.ROLE_OBSERVER and rb.your_role == pb.ROLE_CONTROLLER, "roles swap on the right PIN")

        # --- reconnect: a crashed controller gets its seat back with its token ---
        token = wb.resume_token
        b.close(goodbye=False)  # a crash, not a goodbye
        seat = a.wait_for("role_changed", 3, lambda m: m.role_changed.seat.state == pb.CONTROL_SEAT_STATE_RESERVED
                          ).role_changed.seat
        check(seat.state == pb.CONTROL_SEAT_STATE_RESERVED, "the seat is reserved for the dropped controller")
        b2 = Client(pb, sock)
        w2 = b2.hello(kind=pb.CLIENT_KIND_UI, name="UI B", resume_token=token)
        check(w2.role == pb.ROLE_CONTROLLER, "reconnecting with the resume token restores control")

        # --- version mismatch ---
        c = Client(pb, sock)
        try:
            c.request(hello=pb.Hello(protocol=pb.ProtocolVersion(major=2), kind=pb.CLIENT_KIND_TOOL))
            check(False, "protocol major mismatch refused")
        except EngineError as e:
            check(e.error.code == pb.ERROR_CODE_VERSION_MISMATCH, "protocol major mismatch refused")
        for x in (a, b2, c):
            x.close()
    finally:
        proc.terminate()
        try:
            _, err = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            _, err = proc.communicate()
        if failures:
            print(err[-3000:])
    print("ALL PASSED" if not failures else f"{failures} FAILED")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
