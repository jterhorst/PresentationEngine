// SPDX-License-Identifier: MPL-2.0
#include "engined/sessions.h"

#include <cstdio>
#include <cstdlib>

namespace engine {

namespace {

const char* const kEngineCapabilities[] = {"preview.iosurface", "thumbnails.png", "document.patch", "media.local_path"};

std::string random_hex(size_t bytes) {
    std::string raw(bytes, '\0');
    arc4random_buf(raw.data(), bytes);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned char c : raw) {
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out;
}

// Upserts and removals on top-level entities (CONTRACTS.md, "Documents and revisions").
template <class Repeated, class Entity>
void upsert_by_id(Repeated& list, const Entity& e) {
    for (auto& x : list)
        if (x.id() == e.id()) {
            x = e;
            return;
        }
    *list.Add() = e;
}

template <class Repeated>
bool remove_by_id(Repeated& list, const std::string& id) {
    for (int i = 0; i < list.size(); ++i)
        if (list.Get(i).id() == id) {
            list.DeleteSubrange(i, 1);
            return true;
        }
    return false;
}

}  // namespace

Sessions::Sessions(Engine& engine, SocketServer& server, SessionOptions options)
    : engine_(engine), server_(server), options_(options), instance_id_(random_hex(8)) {
    engine_.set_listener(this);
    heartbeat_timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    const uint64_t interval = uint64_t(options_.heartbeat_ms) * 1'000'000;
    dispatch_source_set_timer(heartbeat_timer_, dispatch_time(DISPATCH_TIME_NOW, int64_t(interval)), interval, interval / 10);
    dispatch_set_context(heartbeat_timer_, this);
    dispatch_source_set_event_handler_f(heartbeat_timer_, [](void* ctx) { static_cast<Sessions*>(ctx)->heartbeat(); });
    dispatch_resume(heartbeat_timer_);
}

Sessions::~Sessions() {
    engine_.set_listener(nullptr);
    if (heartbeat_timer_) {
        dispatch_source_cancel(heartbeat_timer_);
        dispatch_release(heartbeat_timer_);
    }
}

std::string Sessions::new_id() { return random_hex(8); }

// ---- Plumbing -------------------------------------------------------------------

void Sessions::send(Session& s, v1::EngineMessage& m, uint64_t reply_to) {
    m.set_seq(++s.seq);
    m.set_reply_to(reply_to);
    server_.send(s.client, m.SerializeAsString());
}

void Sessions::broadcast(v1::EngineMessage& m, bool welcomed_only) {
    for (auto& [id, s] : sessions_)
        if (!welcomed_only || s.welcomed) send(s, m);
}

void Sessions::reply_ok(Session& s, uint64_t request_id, uint64_t revision, const std::string& id) {
    if (!request_id) return;
    v1::EngineMessage m;
    m.mutable_reply()->mutable_ok()->set_revision(revision);
    m.mutable_reply()->mutable_ok()->set_id(id);
    send(s, m, request_id);
}

void Sessions::reply_error(Session& s, uint64_t request_id, v1::ErrorCode code, const std::string& message,
                           const std::string& field) {
    v1::EngineMessage m;
    auto* e = m.mutable_reply()->mutable_error();
    e->set_code(code);
    e->set_message(message);
    e->set_field_path(field);
    send(s, m, request_id);
}

// ---- Connections ----------------------------------------------------------------

void Sessions::client_connected(SocketServer::ClientId id) {
    Session s;
    s.client = id;
    sessions_[id] = s;
}

void Sessions::client_disconnected(SocketServer::ClientId id) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    Session s = it->second;
    for (auto& [out_id, pool] : s.previews)
        if (Output* o = engine_.find_output(out_id)) o->unsubscribe_preview(pool);
    sessions_.erase(it);
    if (pin_ && pin_->requester_session == s.session_id) pin_.reset();
    if (s.role == v1::ROLE_CONTROLLER) {
        // Hold the seat for the controller's resume token so a crashed UI gets it back.
        controller_session_.clear();
        reserved_token_ = s.resume_token;
        reserved_name_ = s.display_name;
        reserved_until_ = engine_.clock().now() + options_.reconnect_grace;
        announce_roles();
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, options_.reconnect_grace + 1'000'000), dispatch_get_main_queue(),
                         this, [](void* ctx) { static_cast<Sessions*>(ctx)->expire_reservation(); });
    }
}

void Sessions::expire_reservation() {
    if (reserved_token_.empty() || engine_.clock().now() < reserved_until_) return;
    reserved_token_.clear();
    reserved_name_.clear();
    announce_roles();  // now VACANT: the first observer to ask gets control, no PIN
}

void Sessions::client_message(SocketServer::ClientId id, const std::string& bytes) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    Session& s = it->second;
    v1::ClientMessage m;
    if (!m.ParseFromString(bytes)) {
        reply_error(s, 0, v1::ERROR_CODE_INVALID_ARGUMENT, "malformed message");
        return;
    }
    const uint64_t rid = m.request_id();
    if (!s.welcomed) {
        if (m.body_case() != v1::ClientMessage::kHello) {
            reply_error(s, rid, v1::ERROR_CODE_INVALID_ARGUMENT, "send Hello first");
            return;
        }
        handle_hello(s, m);
        return;
    }
    const bool controller = s.role == v1::ROLE_CONTROLLER;
    auto need_controller = [&]() {
        if (controller) return true;
        reply_error(s, rid, v1::ERROR_CODE_NOT_CONTROLLER, "only the controller can do that");
        return false;
    };

    switch (m.body_case()) {
    case v1::ClientMessage::kGoodbye:
        // A clean goodbye gives the seat up now; only a dropped connection holds it for a reconnect.
        if (controller) {
            set_controller(nullptr);
            s.role = v1::ROLE_OBSERVER;
            announce_roles();
        }
        server_.disconnect(id);
        break;
    case v1::ClientMessage::kControlRequest: handle_control_request(s, m); break;
    case v1::ClientMessage::kControlPinSubmit: handle_pin(s, m); break;
    case v1::ClientMessage::kReleaseControl:
        if (!need_controller()) break;
        set_controller(nullptr);
        reply_ok(s, rid);
        announce_roles();
        break;
    case v1::ClientMessage::kLoadDocument: {
        if (!need_controller()) break;
        v1::Error error;
        if (!engine_.load_document(m.load_document().document(), error)) {
            reply_error(s, rid, error.code(), error.message(), error.field_path());
            break;
        }
        reply_ok(s, rid, engine_.document_revision());
        send_document(nullptr);
        break;
    }
    case v1::ClientMessage::kPatchDocument:
        if (need_controller()) handle_patch(s, m);
        break;
    case v1::ClientMessage::kCommand: {
        if (!need_controller()) break;
        v1::Error error;
        if (!engine_.command(m.command(), error)) reply_error(s, rid, error.code(), error.message(), error.field_path());
        else reply_ok(s, rid);
        break;
    }
    case v1::ClientMessage::kIoConfigure:
        if (!need_controller()) break;
        engine_.configure(m.io_configure());
        reply_ok(s, rid);
        break;
    case v1::ClientMessage::kStateSnapshotRequest: {
        v1::EngineMessage out;
        *out.mutable_state_snapshot() = snapshot();
        send(s, out, rid);
        break;
    }
    case v1::ClientMessage::kPreviewSubscribe:
    case v1::ClientMessage::kPreviewUnsubscribe: handle_preview(s, m); break;
    case v1::ClientMessage::kThumbnailRequest: handle_thumbnail(s, m); break;
    case v1::ClientMessage::kMediaQuery: {
        // Local engine reading hint paths (media.local_path): nothing to upload.
        v1::EngineMessage out;
        out.mutable_media_query_result();
        send(s, out, rid);
        break;
    }
    case v1::ClientMessage::kSettingsGet: {
        v1::EngineMessage out;
        auto* v = out.mutable_settings();
        v->set_scope(m.settings_get().scope());
        v->set_version(1);
        v->set_ui_schema_json(R"({"schema":1,"layout":{"type":"section","title":"Engine","children":[)"
                              R"({"type":"readout","label":"Version","bind":"version"}]}})");
        v->set_values_json(R"j({"version":"0.1.0 (prototype)"})j");
        send(s, out, rid);
        break;
    }
    case v1::ClientMessage::kHello: reply_error(s, rid, v1::ERROR_CODE_INVALID_ARGUMENT, "already said hello"); break;
    default: reply_error(s, rid, v1::ERROR_CODE_UNSUPPORTED, "not supported by the prototype engine yet"); break;
    }
}

// ---- Handshake and roles --------------------------------------------------------

void Sessions::handle_hello(Session& s, const v1::ClientMessage& m) {
    const auto& h = m.hello();
    if (h.protocol().major() != 1) {
        reply_error(s, m.request_id(), v1::ERROR_CODE_VERSION_MISMATCH, "engine speaks protocol 1.x");
        server_.disconnect(s.client);
        return;
    }
    s.session_id = new_id();
    s.resume_token = random_hex(16);
    s.display_name = h.display_name().empty() ? h.client_name() : h.display_name();
    s.kind = h.kind();
    for (const auto& c : h.capabilities())
        for (const char* mine : kEngineCapabilities)
            if (c == mine) s.capabilities.insert(c);

    if (h.kind() == v1::CLIENT_KIND_PLUGIN_HOST) {
        s.role = v1::ROLE_PLUGIN;
    } else if (!h.resume_token().empty() && h.resume_token() == reserved_token_ &&
               engine_.clock().now() < reserved_until_) {
        s.role = v1::ROLE_CONTROLLER;  // a relaunched controller gets its seat back
        reserved_token_.clear();
        controller_session_ = s.session_id;
    } else if (h.kind() == v1::CLIENT_KIND_UI && controller_session_.empty() && reserved_token_.empty()) {
        s.role = v1::ROLE_CONTROLLER;  // the first UI to connect controls
        controller_session_ = s.session_id;
    } else {
        s.role = v1::ROLE_OBSERVER;
    }

    v1::EngineMessage out;
    auto* w = out.mutable_welcome();
    w->mutable_protocol()->set_major(1);
    w->mutable_protocol()->set_minor(0);
    w->set_engine_version("0.1.0");
    w->set_engine_instance_id(instance_id_);
    w->set_session_id(s.session_id);
    w->set_role(s.role);
    w->set_resume_token(s.resume_token);
    for (const auto& c : s.capabilities) w->add_capabilities(c);
    w->set_heartbeat_interval_ms(options_.heartbeat_ms);
    w->set_missed_heartbeats_before_disconnect(options_.missed_heartbeats);
    *w->mutable_seat() = seat();
    send(s, out, m.request_id());
    s.welcomed = true;

    // Then: the document, live state, and the (empty, for now) plugin catalog.
    send_document(&s);
    v1::EngineMessage snap;
    *snap.mutable_state_snapshot() = snapshot();
    send(s, snap);
    v1::EngineMessage catalog;
    catalog.mutable_plugin_catalog();
    send(s, catalog);
    if (s.role == v1::ROLE_CONTROLLER) announce_roles();
}

v1::ControlSeat Sessions::seat() const {
    v1::ControlSeat seat;
    if (!controller_session_.empty()) {
        seat.set_state(v1::CONTROL_SEAT_STATE_OCCUPIED);
        seat.set_controller_session_id(controller_session_);
        for (const auto& [id, s] : sessions_)
            if (s.session_id == controller_session_) seat.set_controller_display_name(s.display_name);
    } else if (!reserved_token_.empty()) {
        seat.set_state(v1::CONTROL_SEAT_STATE_RESERVED);
        seat.set_controller_display_name(reserved_name_);
        seat.set_reserved_until_ns(reserved_until_);
    } else {
        seat.set_state(v1::CONTROL_SEAT_STATE_VACANT);
    }
    return seat;
}

void Sessions::set_controller(Session* s) {
    for (auto& [id, x] : sessions_)
        if (x.role == v1::ROLE_CONTROLLER) x.role = v1::ROLE_OBSERVER;
    controller_session_.clear();
    if (s) {
        s->role = v1::ROLE_CONTROLLER;
        controller_session_ = s->session_id;
        reserved_token_.clear();
    }
    pin_.reset();
}

void Sessions::announce_roles() {
    const v1::ControlSeat st = seat();
    for (auto& [id, s] : sessions_) {
        if (!s.welcomed) continue;
        v1::EngineMessage m;
        m.mutable_role_changed()->set_your_role(s.role);
        *m.mutable_role_changed()->mutable_seat() = st;
        send(s, m);
    }
}

void Sessions::handle_control_request(Session& s, const v1::ClientMessage& m) {
    if (s.role != v1::ROLE_OBSERVER) {
        reply_error(s, m.request_id(), v1::ERROR_CODE_INVALID_ARGUMENT, "only observers request control");
        return;
    }
    if (controller_session_.empty() && reserved_token_.empty()) {
        set_controller(&s);  // VACANT: first to ask, no PIN
        reply_ok(s, m.request_id());
        announce_roles();
        return;
    }
    Session* ctl = nullptr;
    for (auto& [id, x] : sessions_)
        if (x.session_id == controller_session_) ctl = &x;
    if (!ctl) {
        reply_error(s, m.request_id(), v1::ERROR_CODE_BUSY, "the controller is reconnecting; try again shortly");
        return;
    }
    // A 6-digit PIN, shown only to the controller.
    char pin[8];
    std::snprintf(pin, sizeof pin, "%06u", arc4random_uniform(1'000'000));
    pin_ = std::make_unique<PinRequest>(PinRequest{s.session_id, pin, engine_.clock().now() + options_.pin_lifetime, 0});
    if (!m.control_request().display_name().empty()) s.display_name = m.control_request().display_name();
    v1::EngineMessage out;
    auto* issued = out.mutable_control_pin_issued();
    issued->set_requester_session_id(s.session_id);
    issued->set_requester_display_name(s.display_name);
    issued->set_pin(pin);
    issued->set_expires_at_ns(pin_->expires);
    send(*ctl, out);
    reply_ok(s, m.request_id());
}

void Sessions::handle_pin(Session& s, const v1::ClientMessage& m) {
    const uint64_t rid = m.request_id();
    if (!pin_ || pin_->requester_session != s.session_id) {
        reply_error(s, rid, v1::ERROR_CODE_PIN_INVALID, "no control request pending");
        return;
    }
    auto end_request = [&](v1::ErrorCode reason) {
        for (auto& [id, x] : sessions_)
            if (x.session_id == controller_session_) {
                v1::EngineMessage out;
                out.mutable_control_request_ended()->set_requester_session_id(s.session_id);
                out.mutable_control_request_ended()->set_reason(reason);
                send(x, out);
            }
        pin_.reset();
    };
    if (engine_.clock().now() > pin_->expires) {
        reply_error(s, rid, v1::ERROR_CODE_PIN_EXPIRED, "that PIN has expired; ask again");
        end_request(v1::ERROR_CODE_PIN_EXPIRED);
        return;
    }
    if (m.control_pin_submit().pin() != pin_->pin) {
        if (++pin_->attempts >= options_.pin_attempts) {
            reply_error(s, rid, v1::ERROR_CODE_PIN_LOCKED_OUT, "too many wrong PINs");
            end_request(v1::ERROR_CODE_PIN_LOCKED_OUT);
        } else {
            reply_error(s, rid, v1::ERROR_CODE_PIN_INVALID, "wrong PIN");
        }
        return;
    }
    set_controller(&s);  // roles swap atomically; everyone hears RoleChanged
    reply_ok(s, rid);
    announce_roles();
}

// ---- Documents ------------------------------------------------------------------

void Sessions::send_document(Session* only) {
    const DocumentIndex* doc = engine_.current_document();
    if (!doc) return;
    v1::EngineMessage m;
    *m.mutable_document()->mutable_document() = doc->document();
    if (only) send(*only, m);
    else broadcast(m);
}

void Sessions::handle_patch(Session& s, const v1::ClientMessage& m) {
    const uint64_t rid = m.request_id();
    if (!s.capabilities.count("document.patch")) {
        reply_error(s, rid, v1::ERROR_CODE_UNSUPPORTED, "negotiate document.patch first");
        return;
    }
    const auto& p = m.patch_document();
    const DocumentIndex* cur = engine_.current_document();
    if (!cur || p.base_revision() != engine_.document_revision()) {
        reply_error(s, rid, v1::ERROR_CODE_STALE_REVISION, "base_revision is not current", "patch_document.base_revision");
        return;
    }
    v1::Document doc = cur->document();
    for (const auto& u : p.upserts()) {
        switch (u.entity_case()) {
        case v1::EntityUpsert::kPresentation: upsert_by_id(*doc.mutable_presentations(), u.presentation()); break;
        case v1::EntityUpsert::kSlide: {
            bool found = false;
            for (auto& pres : *doc.mutable_presentations())
                if (pres.id() == u.presentation_id()) {
                    upsert_by_id(*pres.mutable_slides(), u.slide());
                    found = true;
                }
            if (!found) {
                reply_error(s, rid, v1::ERROR_CODE_UNKNOWN_ID, "no presentation " + u.presentation_id(),
                            "patch_document.upserts.presentation_id");
                return;
            }
            break;
        }
        case v1::EntityUpsert::kFixture: upsert_by_id(*doc.mutable_fixtures(), u.fixture()); break;
        case v1::EntityUpsert::kStageLayout: upsert_by_id(*doc.mutable_stage_layouts(), u.stage_layout()); break;
        case v1::EntityUpsert::kMedia: upsert_by_id(*doc.mutable_media(), u.media()); break;
        case v1::EntityUpsert::kPlaylist: *doc.mutable_playlist() = u.playlist(); break;
        default: break;
        }
    }
    for (const auto& id : p.removed_ids()) {
        if (remove_by_id(*doc.mutable_presentations(), id) || remove_by_id(*doc.mutable_fixtures(), id) ||
            remove_by_id(*doc.mutable_stage_layouts(), id) || remove_by_id(*doc.mutable_media(), id))
            continue;
        for (auto& pres : *doc.mutable_presentations()) remove_by_id(*pres.mutable_slides(), id);
    }
    v1::Error error;
    if (!engine_.load_document(std::move(doc), error)) {
        reply_error(s, rid, error.code(), error.message(), error.field_path());
        return;
    }
    reply_ok(s, rid, engine_.document_revision());
    send_document(nullptr);
}

// ---- Previews and thumbnails ------------------------------------------------------

void Sessions::handle_preview(Session& s, const v1::ClientMessage& m) {
    const uint64_t rid = m.request_id();
    if (m.has_preview_unsubscribe()) {
        auto it = s.previews.find(m.preview_unsubscribe().output_id());
        if (it != s.previews.end()) {
            if (Output* o = engine_.find_output(it->first)) o->unsubscribe_preview(it->second);
            s.previews.erase(it);
        }
        reply_ok(s, rid);
        return;
    }
    const auto& sub = m.preview_subscribe();
    if (!s.capabilities.count("preview.iosurface")) {
        reply_error(s, rid, v1::ERROR_CODE_UNSUPPORTED, "this engine offers preview.iosurface only");
        return;
    }
    Output* o = engine_.find_output(sub.output_id());
    if (!o) {
        reply_error(s, rid, v1::ERROR_CODE_UNKNOWN_ID, "no output " + sub.output_id(), "preview_subscribe.output_id");
        return;
    }
    if (auto old = s.previews.find(sub.output_id()); old != s.previews.end()) o->unsubscribe_preview(old->second);
    s.previews[sub.output_id()] = o->subscribe_preview(sub.max_size().width(), sub.max_size().height(), sub.max_fps());
    reply_ok(s, rid);
}

void Sessions::preview_ready(Output& output, const PreviewPool& pool, uint32_t surface_id) {
    for (auto& [id, s] : sessions_) {
        auto it = s.previews.find(output.id());
        if (it == s.previews.end() || it->second != &pool) continue;
        v1::EngineMessage m;
        auto* f = m.mutable_preview_frame();
        f->set_output_id(output.id());
        f->set_frame_number(pool.frames);
        f->set_presented_at_ns(engine_.clock().now());
        f->mutable_size()->set_width(pool.width);
        f->mutable_size()->set_height(pool.height);
        f->mutable_surface()->set_surface_id(surface_id);  // global IOSurface id (prototype transport)
        send(s, m);
    }
}

void Sessions::handle_thumbnail(Session& s, const v1::ClientMessage& m) {
    const auto& t = m.thumbnail_request();
    std::vector<uint8_t> png;
    uint32_t w = 0, h = 0;
    if (!engine_.thumbnail_png(t.presentation_id(), t.slide_id(), t.max_size().width(), t.max_size().height(), png, w, h)) {
        reply_error(s, m.request_id(), v1::ERROR_CODE_UNKNOWN_ID, "no slide " + t.presentation_id() + "/" + t.slide_id());
        return;
    }
    v1::EngineMessage out;
    auto* th = out.mutable_thumbnail();
    th->set_presentation_id(t.presentation_id());
    th->set_slide_id(t.slide_id());
    th->set_document_revision(engine_.document_revision());
    th->mutable_size()->set_width(w);
    th->mutable_size()->set_height(h);
    th->set_png(png.data(), png.size());
    send(s, out, m.request_id());
}

// ---- Live state -------------------------------------------------------------------

v1::LiveSlide Sessions::live_slide() const {
    const LiveState& st = engine_.state();
    v1::LiveSlide ls;
    const SlideRef& ref = st.slide_doc->slides[st.slide];
    ls.set_presentation_id(st.slide_doc->presentations[ref.presentation].presentation->id());
    ls.set_slide_id(ref.slide->id());
    ls.set_taken_from_revision(st.slide_doc->revision());
    ls.set_stale(st.slide_stale);
    ls.set_taken_at_ns(st.slide_taken_at);
    return ls;
}

v1::LiveBackground Sessions::live_background() const {
    const LiveState& st = engine_.state();
    v1::LiveBackground b;
    *b.mutable_background() = *st.background;
    b.set_owner(st.background_doc ? "slide" : "operator");
    b.set_set_at_ns(st.background_set_at);
    return b;
}

v1::StateSnapshot Sessions::snapshot() {
    const LiveState& st = engine_.state();
    v1::StateSnapshot snap;
    snap.set_state_revision(state_revision_);
    snap.set_document_revision(engine_.document_revision());
    snap.set_engine_time_ns(engine_.clock().now());
    if (st.background) *snap.mutable_background() = live_background();
    if (st.slide != kNone) *snap.mutable_slide() = live_slide();
    for (uint32_t i = 0; i < st.fixture_count; ++i) {
        auto* f = snap.add_fixtures();
        const auto& def = *st.document->fixtures[st.fixtures[i]].fixture;
        f->set_fixture_id(def.id());
        f->set_owner("operator");
        f->set_z(def.z());
        f->set_shown_at_ns(st.fixture_shown_at[i]);
    }
    for (const auto& o : engine_.outputs()) {
        refresh_module_status(*o);
        *snap.add_outputs() = o->status();
    }
    *snap.mutable_seat() = seat();
    *snap.mutable_io() = engine_.io();
    return snap;
}

void Sessions::live_state_changed() {
    // Turn the change into ordered deltas: each StateEvent is state_revision + 1.
    const LiveState& st = engine_.state();
    const Nanos now = engine_.clock().now();
    auto emit = [&](auto&& fill) {
        v1::EngineMessage m;
        auto* e = m.mutable_state_event();
        e->set_state_revision(++state_revision_);
        e->set_engine_time_ns(now);
        fill(*e);
        broadcast(m);
    };

    // Slide
    if (st.slide != kNone) {
        const v1::LiveSlide ls = live_slide();
        const bool moved = !published_.has_slide || ls.presentation_id() != published_.slide_presentation ||
                           ls.slide_id() != published_.slide_id || ls.taken_at_ns() != published_.slide_taken_at ||
                           ls.taken_from_revision() != published_.slide_revision;
        if (moved) emit([&](v1::StateEvent& e) { *e.mutable_slide_changed() = ls; });
        else if (ls.stale() != published_.slide_stale)
            emit([&](v1::StateEvent& e) { *e.mutable_live_slide_stale_changed() = ls; });
        published_.has_slide = true;
        published_.slide_presentation = ls.presentation_id();
        published_.slide_id = ls.slide_id();
        published_.slide_taken_at = ls.taken_at_ns();
        published_.slide_revision = ls.taken_from_revision();
        published_.slide_stale = ls.stale();
    } else if (published_.has_slide) {
        emit([&](v1::StateEvent& e) { e.set_layer_cleared(v1::LAYER_TARGET_SLIDE); });
        published_.has_slide = false;
    }

    // Background (set_at only matters while there is one)
    if (st.background != published_.background ||
        (st.background && st.background_set_at != published_.background_set_at)) {
        if (st.background) emit([&](v1::StateEvent& e) { *e.mutable_background_changed() = live_background(); });
        else emit([&](v1::StateEvent& e) { e.set_layer_cleared(v1::LAYER_TARGET_BACKGROUND); });
        published_.background = st.background;
        published_.background_set_at = st.background_set_at;
    }

    // Fixtures
    std::map<std::string, Nanos> now_fixtures;
    for (uint32_t i = 0; i < st.fixture_count; ++i)
        now_fixtures[st.document->fixtures[st.fixtures[i]].fixture->id()] = st.fixture_shown_at[i];
    for (const auto& [id, at] : published_.fixtures)
        if (!now_fixtures.count(id)) emit([&](v1::StateEvent& e) { e.set_fixture_dismissed(id); });
    for (uint32_t i = 0; i < st.fixture_count; ++i) {
        const auto& def = *st.document->fixtures[st.fixtures[i]].fixture;
        if (published_.fixtures.count(def.id())) continue;
        emit([&](v1::StateEvent& e) {
            auto* f = e.mutable_fixture_shown();
            f->set_fixture_id(def.id());
            f->set_owner("operator");
            f->set_z(def.z());
            f->set_shown_at_ns(st.fixture_shown_at[i]);
        });
    }
    published_.fixtures = std::move(now_fixtures);
}

void Sessions::outputs_changed() {
    for (const auto& o : engine_.outputs()) {
        v1::EngineMessage m;
        auto* e = m.mutable_state_event();
        e->set_state_revision(++state_revision_);
        e->set_engine_time_ns(engine_.clock().now());
        *e->mutable_output_status() = o->status();
        broadcast(m);
    }
}

void Sessions::heartbeat() {
    v1::EngineMessage m;
    auto* hb = m.mutable_heartbeat();
    hb->set_engine_time_ns(engine_.clock().now());
    hb->set_state_revision(state_revision_);
    hb->set_document_revision(engine_.document_revision());
    for (const auto& o : engine_.outputs()) {
        refresh_module_status(*o);
        *hb->add_outputs() = o->health();
    }
    broadcast(m);
    expire_reservation();
}

}  // namespace engine
