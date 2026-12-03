// The engine side of the protocol (CONTRACTS.md, section 1): handshake,
// roles and the control seat, PIN handoff, documents, commands, state
// snapshots and ordered events, heartbeats, previews and thumbnails.
// Runs on the engine thread.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <dispatch/dispatch.h>

#include <map>
#include <memory>
#include <set>
#include <string>

#include "engine/v1/envelope.pb.h"
#include "engined/engine.h"
#include "engined/socket_server.h"

namespace engine {

struct SessionOptions {
    uint32_t heartbeat_ms = 500;
    uint32_t missed_heartbeats = 6;
    Nanos reconnect_grace = 15 * kNanosPerSecond;  // controller seat held for its resume token
    Nanos pin_lifetime = 120 * kNanosPerSecond;
    uint32_t pin_attempts = 3;
};

class Sessions final : public SocketServer::Handler, public EngineListener {
public:
    Sessions(Engine& engine, SocketServer& server, SessionOptions options = {});
    ~Sessions() override;

    void client_connected(SocketServer::ClientId id) override;
    void client_message(SocketServer::ClientId id, const std::string& bytes) override;
    void client_disconnected(SocketServer::ClientId id) override;

    void live_state_changed() override;
    void preview_ready(Output& output, const PreviewPool& pool, uint32_t surface_id) override;
    void outputs_changed() override;

private:
    struct Session {
        SocketServer::ClientId client = 0;
        bool welcomed = false;
        std::string session_id;
        std::string resume_token;
        std::string display_name;
        v1::ClientKind kind = v1::CLIENT_KIND_UNSPECIFIED;
        v1::Role role = v1::ROLE_UNSPECIFIED;
        std::set<std::string> capabilities;
        uint64_t seq = 0;
        std::map<std::string, PreviewPool*> previews;  // output id -> pool
    };

    // What clients last heard, to turn live-state changes into ordered events.
    struct Published {
        std::string slide_presentation, slide_id;
        uint64_t slide_revision = 0;
        Nanos slide_taken_at = -1;
        bool slide_stale = false;
        bool has_slide = false;
        const void* background = nullptr;
        Nanos background_set_at = -1;
        std::map<std::string, Nanos> fixtures;  // id -> shown at
    };

    void send(Session& s, v1::EngineMessage& m, uint64_t reply_to = 0);
    void broadcast(v1::EngineMessage& m, bool welcomed_only = true);
    void reply_ok(Session& s, uint64_t request_id, uint64_t revision = 0, const std::string& id = "");
    void reply_error(Session& s, uint64_t request_id, v1::ErrorCode code, const std::string& message,
                     const std::string& field = "");

    void handle_hello(Session& s, const v1::ClientMessage& m);
    void handle_control_request(Session& s, const v1::ClientMessage& m);
    void handle_pin(Session& s, const v1::ClientMessage& m);
    void handle_patch(Session& s, const v1::ClientMessage& m);
    void handle_thumbnail(Session& s, const v1::ClientMessage& m);
    void handle_preview(Session& s, const v1::ClientMessage& m);

    void set_controller(Session* s);
    void announce_roles();
    v1::ControlSeat seat() const;
    v1::StateSnapshot snapshot();
    void send_document(Session* only);
    void heartbeat();
    void expire_reservation();
    std::string new_id();
    v1::LiveSlide live_slide() const;
    v1::LiveBackground live_background() const;

    Engine& engine_;
    SocketServer& server_;
    SessionOptions options_;
    std::string instance_id_;
    std::map<SocketServer::ClientId, Session> sessions_;
    uint64_t state_revision_ = 0;  // protocol state revision: +1 per StateEvent
    Published published_;

    // The control seat.
    std::string controller_session_;   // occupied by this session id, or ""
    std::string reserved_token_;       // RESERVED for this resume token until reserved_until_
    std::string reserved_name_;
    Nanos reserved_until_ = 0;

    struct PinRequest {
        std::string requester_session;
        std::string pin;
        Nanos expires = 0;
        uint32_t attempts = 0;
    };
    std::unique_ptr<PinRequest> pin_;

    dispatch_source_t heartbeat_timer_ = nullptr;
};

}  // namespace engine
