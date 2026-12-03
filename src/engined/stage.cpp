// SPDX-License-Identifier: MPL-2.0
#include "engined/stage.h"

#include <dispatch/dispatch.h>

#include <algorithm>
#include <cstdio>
#include <thread>

#include "core/bindings.h"

namespace engine {

namespace {

constexpr size_t kMaxCachedTextures = 48;

BindingContext context_for(const DocumentIndex* doc, uint32_t slide) {
    BindingContext ctx;
    if (!doc || slide == kNone || slide >= doc->slides.size()) return ctx;
    const SlideRef& s = doc->slides[slide];
    ctx.current = s.slide;
    if (slide + 1 < doc->slides.size()) ctx.next = doc->slides[slide + 1].slide;  // document order, across presentations
    ctx.presentation_name = doc->presentations[s.presentation].presentation->name();
    return ctx;
}

bool is_empty(const v1::TextElement& text) {
    if (!text.rtf().empty()) return false;
    for (const auto& r : text.runs())
        if (!r.text().empty()) return false;
    return true;
}

}  // namespace

const v1::StageLayout* find_stage_layout(const DocumentIndex& doc, const std::string& id) {
    for (const auto& l : doc.document().stage_layouts())
        if (l.id() == id) return &l;
    return nullptr;
}

StageRenderer::StageRenderer(rhi::Device& device, TextRasterizer& text) : device_(device), text_(text) {}

StageRenderer::~StageRenderer() {
    wait_idle();
    for (auto& [key, t] : textures_) device_.destroy_texture(t.id);
}

void StageRenderer::wait_idle() {
    while (inbox_->in_flight.load() > 0) std::this_thread::yield();
    drain();
}

const StageView& StageRenderer::update(const std::string& output_id, const std::string& layout_id,
                                       const LiveState& state, double scale) {
    if (inbox_->any.load(std::memory_order_acquire)) drain();
    Entry& e = views_[output_id];
    const uint64_t doc_rev = state.document ? state.document->revision() : UINT64_MAX;
    const uint64_t slide_rev = state.slide_doc ? state.slide_doc->revision() : UINT64_MAX;
    const bool changed = e.dirty || e.layout_id != layout_id || e.document_revision != doc_rev ||
                         e.slide_revision != slide_rev || e.slide != state.slide || e.scale != scale;
    if (!changed) return e.view;
    e.layout_id = layout_id;
    e.document_revision = doc_rev;
    e.slide_revision = slide_rev;
    e.slide = state.slide;
    e.scale = scale;
    e.dirty = false;
    StageView previous = std::move(e.view);
    e.view = {};
    const v1::StageLayout* layout = state.document ? find_stage_layout(*state.document, layout_id) : nullptr;
    if (layout) build(e, *layout, state.slide_doc, state.slide, previous);
    evict();
    return e.view;
}

void StageRenderer::prewarm(const std::string& layout_id, const DocumentIndex& doc, uint32_t slide, double scale) {
    const v1::StageLayout* layout = find_stage_layout(doc, layout_id);
    if (!layout) return;
    const BindingContext ctx = context_for(&doc, slide);
    bool pending = false;
    for (const auto& el : layout->elements())
        if (el.has_text() && !el.hidden()) texture_for(el, with_bindings_expanded(el.text(), ctx), scale, pending);
}

void StageRenderer::build(Entry& e, const v1::StageLayout& layout, const DocumentIndex* slide_doc, uint32_t slide,
                          const StageView& previous) {
    ++generation_;
    e.view.layout = &layout;
    if (layout.has_canvas() && layout.canvas().width() > 0 && layout.canvas().height() > 0) {
        e.view.canvas_w = layout.canvas().width();
        e.view.canvas_h = layout.canvas().height();
    }
    if (layout.has_perspective()) e.view.camera = to_perspective_spec(layout.perspective());
    const BindingContext ctx = context_for(slide_doc, slide);
    e.view.elements.reserve(layout.elements_size());
    for (const auto& el : layout.elements()) {
        ElementRef ref;
        ref.element = &el;
        if (el.has_text() && !el.hidden()) {
            bool pending = false;
            ref.resource = texture_for(el, with_bindings_expanded(el.text(), ctx), e.scale, pending);
            if (pending)  // keep showing the element's previous text until the new one is ready
                for (const auto& old : previous.elements)
                    if (old.element && old.element->id() == el.id()) ref.resource = old.resource;
        }
        e.view.elements.push_back(ref);
    }
}

uint32_t StageRenderer::texture_for(const v1::Element& element, const v1::TextElement& text, double scale,
                                    bool& pending) {
    if (is_empty(text)) return kNoResource;  // a lower third with nothing live stays clear
    const double w = element.transform().size().x(), h = element.transform().size().y();
    std::string key = element.id();
    key += '\x1f';
    key += std::to_string(w) + "x" + std::to_string(h) + "@" + std::to_string(scale);
    key += '\x1f';
    key += text.SerializeAsString();
    if (auto it = textures_.find(key); it != textures_.end()) {
        it->second.last_used = generation_;
        return it->second.id;
    }
    pending = true;
    if (!queued_.insert(key).second) return kNoResource;
    struct Job {
        std::shared_ptr<Inbox> inbox;
        TextRasterizer* text;
        std::string key;
        v1::TextElement element;
        double w, h, scale;
        std::string id;
    };
    inbox_->in_flight.fetch_add(1);
    auto* job = new Job{inbox_, &text_, key, text, w, h, scale, element.id()};
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), job, [](void* ctx) {
        std::unique_ptr<Job> j(static_cast<Job*>(ctx));
        HalfBitmap bmp;
        std::string error;
        if (!j->text->rasterize(j->element, j->w, j->h, j->scale, bmp, error))
            std::fprintf(stderr, "engined: warning: stage text %s: %s\n", j->id.c_str(), error.c_str());
        {
            std::lock_guard lock(j->inbox->mu);
            j->inbox->done.emplace_back(std::move(j->key), std::move(bmp));
        }
        j->inbox->any.store(true, std::memory_order_release);
        j->inbox->in_flight.fetch_sub(1);
    });
    return kNoResource;
}

void StageRenderer::drain() {
    std::vector<std::pair<std::string, HalfBitmap>> done;
    {
        std::lock_guard lock(inbox_->mu);
        done.swap(inbox_->done);
        inbox_->any.store(false, std::memory_order_relaxed);
    }
    if (done.empty()) return;
    for (auto& [key, bmp] : done) {
        queued_.erase(key);
        if (bmp.width == 0 || bmp.height == 0) continue;
        rhi::TextureDesc d;
        d.width = bmp.width;
        d.height = bmp.height;
        d.label = "stage text";
        const rhi::TextureId id = device_.create_texture(d);
        device_.upload_texture(id, bmp.pixels.data(), bmp.bytes_per_row());
        textures_[key] = {id, generation_};
    }
    for (auto& [out, e] : views_) e.dirty = true;
}

void StageRenderer::evict() {
    if (textures_.size() <= kMaxCachedTextures) return;
    // Never a texture a current view draws; Metal keeps any in-flight frame's own reference.
    std::vector<uint32_t> in_use;
    for (const auto& [out, e] : views_)
        for (const auto& r : e.view.elements) in_use.push_back(r.resource);
    while (textures_.size() > kMaxCachedTextures) {
        auto oldest = textures_.end();
        for (auto it = textures_.begin(); it != textures_.end(); ++it) {
            if (std::find(in_use.begin(), in_use.end(), it->second.id) != in_use.end()) continue;
            if (oldest == textures_.end() || it->second.last_used < oldest->second.last_used) oldest = it;
        }
        if (oldest == textures_.end()) break;
        device_.destroy_texture(oldest->second.id);
        textures_.erase(oldest);
    }
}

}  // namespace engine
