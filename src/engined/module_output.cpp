// Module output: an SDI (or other module) output through the native module ABI.
//
// The module's clock drives rendering: frame_needed arrives on the module's
// thread, the engine thread renders that frame at its display time into a
// GPU-shared buffer it owns, and the GPU completion schedules that buffer
// with the module. On Apple silicon the buffer is the same memory the card
// reads: zero copy (architecture.md, "Video I/O").
//
// SPDX-License-Identifier: MPL-2.0
#include <dispatch/dispatch.h>

#include <atomic>
#include <memory>
#include <vector>

#include "engined/engine.h"
#include "engined/monitor_window.h"
#include "engined/output.h"

namespace engine {

namespace {

constexpr uint32_t kPreroll = 3;

// Simulated cards (core.decklink-fake) have no wire to watch, so their
// outputs get a monitor window. Program on SDI is left out: it would only
// repeat the Program window.
bool wants_monitor(const v1::OutputConfig& c) {
    return c.has_sdi() && c.sdi().device_id().rfind("decklink:fake-", 0) == 0 && !c.has_program();
}
constexpr uint32_t kSlack = 4;  // buffers beyond preroll, so rendering never waits on the card

em_pixel_format to_em(v1::PixelFormat f, bool keyed) {
    if (keyed) return EM_PIXEL_FORMAT_BGRA8;  // DeckLink keys from BGRA alpha
    switch (f) {
    case v1::PIXEL_FORMAT_UYVY8: return EM_PIXEL_FORMAT_UYVY8;
    case v1::PIXEL_FORMAT_BGRA8: return EM_PIXEL_FORMAT_BGRA8;
    default: return EM_PIXEL_FORMAT_V210;
    }
}

}  // namespace

class ModuleOutput;

// State shared with module and GPU threads. Outlives the output while
// callbacks are in flight (held by shared_ptr in posted work).
struct ModuleShared {
    std::atomic<bool> alive{true};
    ModuleOutput* output = nullptr;  // engine thread only, checked against alive
    em_output_provider provider{};
    em_output_handle* handle = nullptr;
    std::vector<std::atomic<uint64_t>> slot_frame;  // frame number + 1 using each buffer; 0 = free
    std::atomic<uint64_t> dropped{0};
    std::atomic<uint64_t> late{0};
    std::atomic<int> genlock{EM_GENLOCK_NOT_USED};
    std::atomic<int> last_error{EM_OK};
    std::weak_ptr<ModuleShared> self;  // lets module-thread callbacks keep this alive
    explicit ModuleShared(size_t slots) : slot_frame(slots) {}
};

class ModuleOutput final : public Output {
public:
    ModuleOutput(Engine& e, const v1::OutputConfig& c) : Output(e, c) {}
    ~ModuleOutput() override { stop(); }

    bool start(std::string& error) override {
        std::string device_id, module_id;
        bool genlock = false;
        em_key_mode key = EM_KEY_MODE_NONE;
        if (config_.has_sdi()) {
            device_id = config_.sdi().device_id();
            genlock = config_.sdi().genlock();
            key = config_.sdi().key_mode() == v1::KEY_MODE_EXTERNAL   ? EM_KEY_MODE_EXTERNAL
                  : config_.sdi().key_mode() == v1::KEY_MODE_INTERNAL ? EM_KEY_MODE_INTERNAL
                                                                      : EM_KEY_MODE_NONE;
        } else if (config_.has_module()) {
            device_id = config_.module().device_id();
            module_id = config_.module().module_id();
        }
        const ModuleHost::OutputProvider* p = engine_.modules().find_output(device_id, module_id);
        if (!p) {
            state = v1::DEVICE_STATE_DEVICE_MISSING;
            error = "no module provides device " + device_id;
            return false;
        }
        shared_ = std::make_shared<ModuleShared>(kPreroll + kSlack);
        shared_->self = shared_;
        shared_->output = this;
        shared_->provider = p->provider;

        params_ = {};
        params_.struct_size = sizeof params_;
        device_id_ = device_id;
        params_.device_id = device_id_.c_str();
        params_.mode = {desc_.width, desc_.height, {rate_.num, rate_.den}, config_.mode().interlaced()};
        // Fill + key: the card keys from the BGRA alpha, so keyed outputs are always BGRA8.
        params_.format = to_em(config_.pixel_format(), key == EM_KEY_MODE_EXTERNAL);
        if (params_.format == EM_PIXEL_FORMAT_BGRA8 && key != EM_KEY_MODE_EXTERNAL) params_.format = EM_PIXEL_FORMAT_V210;
        params_.key_mode = key;
        params_.genlock = genlock;
        params_.preroll_frames = kPreroll;
        const auto& prov = shared_->provider;
        if (em_result r = prov.query_buffer_requirements(prov.provider_ctx, &params_, &req_); r != EM_OK) {
            error = "module rejected the output mode (" + std::to_string(r) + ")";
            return false;
        }
        buffers_.clear();
        for (uint32_t i = 0; i < kPreroll + kSlack; ++i)
            buffers_.push_back(engine_.device().create_buffer(req_.size_bytes, "module output"));

        em_output_callbacks cb{};
        cb.struct_size = sizeof cb;
        cb.engine_ctx = shared_.get();
        cb.frame_needed = &ModuleOutput::on_frame_needed;
        cb.frame_completed = &ModuleOutput::on_frame_completed;
        cb.status_changed = &ModuleOutput::on_status_changed;
        // The callbacks get the raw pointer; keep the shared state alive as long as the handle.
        callback_owner_ = shared_;
        if (em_result r = prov.open(prov.provider_ctx, &params_, &cb, &shared_->handle); r != EM_OK) {
            error = "module open failed (" + std::to_string(r) + ")";
            state = r == EM_ERR_DEVICE_NOT_FOUND ? v1::DEVICE_STATE_DEVICE_MISSING : v1::DEVICE_STATE_ERROR;
            return false;
        }

        if (wants_monitor(config_))
            monitor_ = MonitorWindow::open(engine_, (config_.name().empty() ? id() : config_.name()) + " (simulated)",
                                           desc_.width, desc_.height);

        // Preroll: render frames 0..preroll-1 for the first slots, then start.
        const Nanos start_at = engine_.clock().now() + rate_.edge(kPreroll + 2);
        start_at_ = start_at;
        for (uint64_t f = 0; f < kPreroll; ++f) render_frame(f, start_at + rate_.edge(f));
        engine_.device().wait_idle();
        if (em_result r = prov.start(shared_->handle, start_at); r != EM_OK) {
            error = "module start failed (" + std::to_string(r) + ")";
            return false;
        }
        state = v1::DEVICE_STATE_RUNNING;
        genlock_requested_ = genlock;
        return true;
    }

    void stop() override {
        if (!shared_) return;
        shared_->alive.store(false);
        if (shared_->handle) {
            shared_->provider.stop(shared_->handle);
            engine_.device().wait_idle();  // no completion will schedule after this
            shared_->provider.close(shared_->handle);
            shared_->handle = nullptr;
        }
        monitor_.reset();
        shared_.reset();
        state = v1::DEVICE_STATE_DISABLED;
    }

    // Engine thread: render frame `frame` for display at `display_ns` into its buffer.
    void render_frame(uint64_t frame, Nanos display_ns) {
        const uint32_t slot = static_cast<uint32_t>(frame % buffers_.size());
        uint64_t expected = 0;
        if (!shared_->slot_frame[slot].compare_exchange_strong(expected, frame + 1)) {
            ++frames_dropped;  // the card still holds that buffer: let it repeat a frame
            return;
        }
        rhi::CommandList& cmd = engine_.device().begin_frame();
        engine_.render(*this, display_ns, cmd);
        Done& done = done_[slot];
        done.shared = shared_.get();
        done.engine = &engine_;
        done.output_id = &config_.id();
        done.frame = frame;
        done.display_ns = display_ns;
        done.slot = slot;
        done.data = engine_.device().buffer_contents(buffers_[slot]);
        done.native = engine_.device().native_buffer(buffers_[slot]);
        done.req = req_;
        done.params = params_;
        done.preview_count = encode_previews(cmd, display_ns, done.previews);
        const auto kind = params_.format == EM_PIXEL_FORMAT_BGRA8   ? rhi::ConvertKind::BGRA8Keyed
                          : params_.format == EM_PIXEL_FORMAT_UYVY8 ? rhi::ConvertKind::UYVY
                                                                    : rhi::ConvertKind::V210;
        cmd.convert_to_buffer(kind, compositor_->composite(), buffers_[slot], req_.row_bytes / 4);
        if (monitor_) monitor_->encode(cmd, compositor_->composite());
        engine_.device().end_frame(&ModuleOutput::on_gpu_done, &done);
        engine_.after_frame();
    }

    void refresh_status() {
        if (!shared_) return;
        frames_dropped = shared_->dropped.load();
        if (genlock_requested_) {
            switch (shared_->genlock.load()) {
            case EM_GENLOCK_LOCKED: genlock = v1::GENLOCK_STATE_LOCKED; break;
            case EM_GENLOCK_LOCKING: genlock = v1::GENLOCK_STATE_LOCKING; break;
            default: genlock = v1::GENLOCK_STATE_NO_REFERENCE; break;
            }
        }
        if (shared_->last_error.load() == EM_ERR_DEVICE_LOST) {
            state = v1::DEVICE_STATE_DEVICE_MISSING;
            message = "device removed";
        }
        em_output_status st{};
        if (shared_->handle && shared_->provider.get_status(shared_->handle, &st) == EM_OK) buffer_depth = st.buffered_frames;
    }

private:
    struct Done {
        ModuleShared* shared = nullptr;
        Engine* engine = nullptr;
        const std::string* output_id = nullptr;
        uint64_t frame = 0;
        Nanos display_ns = 0;
        uint32_t slot = 0;
        void* data = nullptr;
        void* native = nullptr;
        em_buffer_requirements req{};
        em_output_open_params params{};
        std::array<PreviewWrite, 4> previews{};
        int preview_count = 0;
    };

    // GPU completion thread: the frame is in the buffer; hand it to the module.
    static void on_gpu_done(void* ctx) {
        auto* d = static_cast<Done*>(ctx);
        if (!d->shared->alive.load()) {
            d->shared->slot_frame[d->slot].store(0);
            return;
        }
        em_video_buffer b{};
        b.struct_size = sizeof b;
        b.format = d->params.format;
        b.width = d->params.mode.width;
        b.height = d->params.mode.height;
        b.row_bytes = d->req.row_bytes;
        b.data = d->data;
        b.size_bytes = d->req.size_bytes;
        b.native_handle = d->native;
        b.frame_number = d->frame;
        b.presentation_time_ns = d->display_ns;
        if (d->shared->handle && d->shared->provider.schedule_video(d->shared->handle, &b) != EM_OK)
            d->shared->slot_frame[d->slot].store(0);
        d->engine->post_previews(*d->output_id, d->previews, d->preview_count);
    }

    // Module thread.
    static void on_frame_needed(void* ctx, uint64_t frame, int64_t display_ns, int64_t) {
        auto* shared = static_cast<ModuleShared*>(ctx);
        if (!shared->alive.load()) return;
        struct Need {
            std::shared_ptr<ModuleShared> keep;
            uint64_t frame;
            int64_t display;
        };
        // The posted work keeps the shared state alive; `output` is only used if still alive.
        auto keep = shared->self.lock();
        if (!keep) return;
        auto* need = new Need{std::move(keep), frame, display_ns};
        dispatch_async_f(dispatch_get_main_queue(), need, [](void* c) {
            std::unique_ptr<Need> n(static_cast<Need*>(c));
            if (n->keep->alive.load()) n->keep->output->render_frame(n->frame, n->display);
        });
    }

    static void on_frame_completed(void* ctx, uint64_t frame, em_frame_result r) {
        auto* shared = static_cast<ModuleShared*>(ctx);
        auto& slot = shared->slot_frame[frame % shared->slot_frame.size()];
        uint64_t mine = frame + 1;
        slot.compare_exchange_strong(mine, 0);  // the card is done reading that buffer
        if (r == EM_FRAME_DROPPED) shared->dropped.fetch_add(1);
        if (r == EM_FRAME_LATE) shared->late.fetch_add(1);
    }

    static void on_status_changed(void* ctx, const em_output_status* s) {
        auto* shared = static_cast<ModuleShared*>(ctx);
        shared->genlock.store(s->genlock);
        shared->last_error.store(s->last_error);
        shared->dropped.store(s->frames_dropped);
    }

    std::shared_ptr<ModuleShared> shared_;
    std::shared_ptr<ModuleShared> callback_owner_;  // the module's callbacks hold a raw pointer to this
    em_output_open_params params_{};
    em_buffer_requirements req_{};
    std::string device_id_;
    std::vector<rhi::BufferId> buffers_;
    std::array<Done, kPreroll + kSlack> done_;
    std::unique_ptr<MonitorWindow> monitor_;
    Nanos start_at_ = 0;
    bool genlock_requested_ = false;
};

std::unique_ptr<Output> make_module_output(Engine& engine, const v1::OutputConfig& config) {
    return std::make_unique<ModuleOutput>(engine, config);
}

void refresh_module_status(Output& o) {
    if (auto* m = dynamic_cast<ModuleOutput*>(&o)) m->refresh_status();
}

}  // namespace engine
