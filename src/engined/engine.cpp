// SPDX-License-Identifier: MPL-2.0
#include "engined/engine.h"

#include <IOSurface/IOSurface.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <filesystem>
#include <map>

#include "core/reference_scene.h"
#include "engined/png_writer.h"

namespace engine {

namespace {

constexpr size_t kMaxExtensionBytes = 64 * 1024;          // per extension (CONTRACTS.md 2, rule 3)
constexpr size_t kMaxDocumentExtensionBytes = 8u << 20;    // per document

void set_error(v1::Error& e, v1::ErrorCode code, const std::string& message, const std::string& field = "") {
    e.set_code(code);
    e.set_message(message);
    e.set_field_path(field);
}

// Sums extension sizes everywhere they can live; fails on the first oversize one.
bool check_extensions(const v1::Document& d, v1::Error& error) {
    size_t total = 0;
    auto add = [&](const google::protobuf::Map<std::string, v1::Extension>& ext, const std::string& where) {
        for (const auto& [owner, x] : ext) {
            const size_t n = x.ByteSizeLong();
            if (n > kMaxExtensionBytes) {
                set_error(error, v1::ERROR_CODE_INVALID_ARGUMENT, "extension over 64 KiB", where + ".extensions[" + owner + "]");
                return false;
            }
            total += n;
        }
        return true;
    };
    if (!add(d.extensions(), "document")) return false;
    for (int p = 0; p < d.presentations_size(); ++p) {
        const auto& pres = d.presentations(p);
        const std::string pp = "presentations[" + std::to_string(p) + "]";
        if (!add(pres.extensions(), pp)) return false;
        for (int s = 0; s < pres.slides_size(); ++s) {
            const std::string sp = pp + ".slides[" + std::to_string(s) + "]";
            if (!add(pres.slides(s).extensions(), sp)) return false;
            for (int e = 0; e < pres.slides(s).elements_size(); ++e)
                if (!add(pres.slides(s).elements(e).extensions(), sp + ".elements[" + std::to_string(e) + "]")) return false;
        }
    }
    if (total > kMaxDocumentExtensionBytes) {
        set_error(error, v1::ERROR_CODE_INVALID_ARGUMENT, "document extension data over 8 MiB", "document");
        return false;
    }
    return true;
}

}  // namespace

// Offscreen slide renders for thumbnails: one compositor and readback texture per size.
struct Engine::Thumbnailer {
    struct Target {
        std::unique_ptr<Compositor> compositor;
        rhi::TextureId readback = rhi::kNoTexture;
        RenderList list;
    };
    std::map<std::pair<uint32_t, uint32_t>, Target> targets;
};

Engine::Engine(rhi_metal::MetalDevice& device, TextRasterizer& text, ImageDecoder& images, const Clock& clock)
    : device_(device), text_(text), images_(images), clock_(clock), modules_(clock),
      sizes_(std::make_unique<DeviceResourceSizes>(device)), thumbs_(std::make_unique<Thumbnailer>()),
      stage_(device, text) {}

Engine::~Engine() {
    for (auto& o : outputs_) o->stop();
    outputs_.clear();
    device_.wait_idle();
    for (auto& [size, t] : thumbs_->targets)
        if (t.readback != rhi::kNoTexture) device_.destroy_texture(t.readback);
    thumbs_->targets.clear();
    for (auto& d : docs_) release_resources(*d, device_);
}

bool Engine::load_document(v1::Document document, v1::Error& error) {
    // Media must exist before a document references it. The prototype engine
    // shares the client's disk (capability "media.local_path"); upload comes later.
    for (int i = 0; i < document.media_size(); ++i) {
        const auto& m = document.media(i);
        std::error_code ec;
        if (m.hint_path().empty() || !std::filesystem::is_regular_file(m.hint_path(), ec)) {
            set_error(error, v1::ERROR_CODE_MEDIA_MISSING, "media not available to the engine: " + m.id(),
                      "media[" + std::to_string(i) + "]");
            return false;
        }
    }
    if (!check_extensions(document, error)) return false;

    document.set_revision(++revision_);  // the engine assigns revisions
    auto doc = std::make_unique<DocumentIndex>(std::move(document), revision_);
    double out_h = 1080;
    for (const auto& o : outputs_) out_h = std::max<double>(out_h, o->desc().height);
    const PrepareReport report = prepare_resources(*doc, device_, text_, images_, out_h / doc->canvas_height());
    for (const auto& w : report.warnings) std::fprintf(stderr, "engined: warning: %s\n", w.c_str());

    LiveCommand load;
    load.kind = LiveCommand::Kind::LoadDocument;
    load.document = doc.get();
    docs_.push_back(std::move(doc));
    queue_.push(load);
    if (outputs_.empty()) {  // headless: nothing ticks, so apply now
        state_.apply_pending(queue_, clock_.now());
        after_frame();
    }
    return true;
}

bool Engine::command(const v1::Command& command, v1::Error& error) {
    const DocumentIndex* doc = current_document();
    if (!doc) {
        set_error(error, v1::ERROR_CODE_INVALID_ARGUMENT, "no document loaded");
        return false;
    }
    LiveCommand c;
    if (command.has_set_background()) {
        operator_backgrounds_.push_back(std::make_unique<v1::Background>(command.set_background().background()));
        if (operator_backgrounds_.size() > 64) operator_backgrounds_.pop_front();  // keep recent ones alive
        c.kind = LiveCommand::Kind::SetBackground;
        c.background = operator_backgrounds_.back().get();
    } else if (command.has_media_transport()) {
        set_error(error, v1::ERROR_CODE_UNSUPPORTED, "media transport arrives with video playback");
        return false;
    } else {
        std::string message;
        auto lc = to_live_command(command, *doc, message);
        if (!lc) {
            set_error(error, v1::ERROR_CODE_UNKNOWN_ID, message);
            return false;
        }
        c = *lc;
        if (c.kind == LiveCommand::Kind::Retake && state_.slide == kNone) {
            set_error(error, v1::ERROR_CODE_INVALID_ARGUMENT, "nothing live to retake");
            return false;
        }
    }
    if (c.kind == LiveCommand::Kind::TakeSlide)  // stage text ready before the frame that shows the take
        for (const auto& o : outputs_)
            if (o->config().has_stage() && o->state == v1::DEVICE_STATE_RUNNING)
                stage_.prewarm(o->config().stage().stage_layout_id(), *doc, c.index,
                               o->desc().height / doc->canvas_height());
    if (!queue_.push(c)) {
        set_error(error, v1::ERROR_CODE_BUSY, "command queue full");
        return false;
    }
    if (outputs_.empty()) {
        state_.apply_pending(queue_, clock_.now());
        after_frame();
    }
    return true;
}

Output* Engine::find_output(const std::string& id) {
    for (auto& o : outputs_)
        if (o->id() == id) return o.get();
    return nullptr;
}

void Engine::configure(const v1::IoConfigure& io) {
    // Prototype: rebuild every output. Phase 3 diffs configs to keep running outputs untouched.
    for (auto& o : outputs_) {
        o->stop();
        stage_.forget(o->id());
    }
    outputs_.clear();
    device_.wait_idle();
    io_ = io;
    for (const auto& cfg : io.outputs()) {
        std::unique_ptr<Output> out;
        switch (cfg.kind()) {
        case v1::OUTPUT_KIND_SCREEN: out = make_screen_output(*this, cfg); break;
        case v1::OUTPUT_KIND_SDI:
        case v1::OUTPUT_KIND_MODULE: out = make_module_output(*this, cfg); break;
        default:
            std::fprintf(stderr, "engined: output %s: kind not supported yet\n", cfg.id().c_str());
            continue;
        }
        if (!cfg.enabled()) {
            out->state = v1::DEVICE_STATE_DISABLED;
        } else {
            std::string error;
            if (!out->start(error)) {
                out->state = v1::DEVICE_STATE_ERROR;
                out->message = error;
                std::fprintf(stderr, "engined: output %s: %s\n", cfg.id().c_str(), error.c_str());
            }
        }
        outputs_.push_back(std::move(out));
    }
    notify_outputs_changed();
}

void Engine::render(Output& output, Nanos t, rhi::CommandList& cmd) {
    AllocationScope allocs;
    state_.apply_pending(queue_, t);
    if (output.config().has_stage()) {
        const double canvas_h = state_.document ? state_.document->canvas_height() : 1080;
        const StageView& view =
            stage_.update(output.id(), output.config().stage().stage_layout_id(), state_, output.desc().height / canvas_h);
        resolve_stage(view, output.desc(), *sizes_, output.list());
    } else {
        resolve(state_, t, output.desc(), *sizes_, output.list());
    }
    output.compositor().encode(output.list(), cmd);
    counters_.allocations += allocs.count();
    counters_.driver_allocations += allocs.driver_count();
    counters_.offscreen_textures += output.compositor().take_offscreen_count();
    output.note_frame(t);
}

void Engine::after_frame() {
    retire_documents();
    if (state_.state_revision != published_revision_) {
        published_revision_ = state_.state_revision;
        if (listener_) listener_->live_state_changed();
    }
    if (outputs_dirty_) {
        outputs_dirty_ = false;
        if (listener_) listener_->outputs_changed();
    }
}

void Engine::notify_outputs_changed() {
    outputs_dirty_ = true;
    if (listener_) {
        outputs_dirty_ = false;
        listener_->outputs_changed();
    }
}

void Engine::notify_preview(Output& output, PreviewPool* pool, int index) {
    if (listener_ && output.owns(pool)) listener_->preview_ready(output, *pool, IOSurfaceGetID(pool->surfaces[index]));
}

namespace {
struct PostedPreviews {
    Engine* engine;
    std::string output_id;
    std::array<Output::PreviewWrite, 4> writes;
    int count;
};
}  // namespace

void Engine::post_previews(const std::string& output_id, const std::array<Output::PreviewWrite, 4>& writes, int count) {
    if (count == 0) return;
    // GPU completion thread -> engine thread. The output or pool may be gone by
    // then; notify_preview checks.
    auto* p = new PostedPreviews{this, output_id, writes, count};
    dispatch_async_f(dispatch_get_main_queue(), p, [](void* ctx) {
        std::unique_ptr<PostedPreviews> p(static_cast<PostedPreviews*>(ctx));
        if (Output* o = p->engine->find_output(p->output_id))
            for (int i = 0; i < p->count; ++i) p->engine->notify_preview(*o, p->writes[i].pool, p->writes[i].index);
    });
}

void Engine::retire_documents() {
    // Every revision but the newest goes once no live layer renders from it.
    // Revisions still queued are newer than anything live, so never retired here.
    if (docs_.size() < 2) return;
    for (size_t i = 0; i + 1 < docs_.size();) {
        if (state_.references(docs_[i].get())) {
            ++i;
            continue;
        }
        release_resources(*docs_[i], device_);
        docs_.erase(docs_.begin() + static_cast<ptrdiff_t>(i));
    }
}

bool Engine::thumbnail_png(const std::string& presentation_id, const std::string& slide_id, uint32_t max_w,
                           uint32_t max_h, std::vector<uint8_t>& png, uint32_t& w, uint32_t& h) {
    const DocumentIndex* doc = current_document();
    if (!doc) return false;
    auto idx = doc->find_slide(presentation_id, slide_id);
    if (!idx) return false;
    // Fit the canvas aspect inside max size; default 320 wide.
    const double aspect = doc->canvas_width() / doc->canvas_height();
    if (!max_w && !max_h) max_w = 320;
    w = max_w ? max_w : static_cast<uint32_t>(max_h * aspect);
    if (max_h && w / aspect > max_h) w = static_cast<uint32_t>(max_h * aspect);
    w = std::max<uint32_t>(16, std::min<uint32_t>(w, 1920)) & ~1u;
    h = std::max<uint32_t>(2, static_cast<uint32_t>(w / aspect)) & ~1u;

    auto& target = thumbs_->targets[{w, h}];
    if (!target.compositor) {
        target.compositor = std::make_unique<Compositor>(device_, OutputDesc{w, h});
        rhi::TextureDesc d;
        d.width = w;
        d.height = h;
        d.format = rhi::PixelFormat::BGRA8Unorm;
        d.shader_write = true;
        d.cpu_readable = true;
        d.label = "thumbnail";
        target.readback = device_.create_texture(d);
    }
    // The slide alone, as it would look taken: its own background, no fixtures.
    LiveState s;
    LiveCommand load;
    load.kind = LiveCommand::Kind::LoadDocument;
    load.document = doc;
    s.apply(load, 0);
    LiveCommand take;
    take.kind = LiveCommand::Kind::TakeSlide;
    take.index = *idx;
    take.has_transition_override = true;  // cut
    s.apply(take, 0);
    s.fixture_count = 0;
    resolve(s, 0, OutputDesc{w, h}, *sizes_, target.list);
    rhi::CommandList& cmd = device_.begin_frame();
    target.compositor->encode(target.list, cmd);
    cmd.convert_to_bgra8(target.compositor->composite(), target.readback);
    device_.end_frame(nullptr, nullptr);
    device_.wait_idle();
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    if (!device_.read_texture(target.readback, bgra.data(), static_cast<size_t>(w) * 4)) return false;
    return encode_png_bgra(bgra.data(), w, h, png);
}

}  // namespace engine
