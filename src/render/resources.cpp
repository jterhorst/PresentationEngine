// SPDX-License-Identifier: MPL-2.0
#include "render/resources.h"

#include <algorithm>
#include <atomic>
#include <thread>

namespace engine {

namespace {

rhi::TextureId upload(rhi::Device& device, const HalfBitmap& bmp, const char* label, PrepareReport& report) {
    rhi::TextureDesc d;
    d.width = bmp.width;
    d.height = bmp.height;
    d.label = label;
    const rhi::TextureId id = device.create_texture(d);
    device.upload_texture(id, bmp.pixels.data(), bmp.bytes_per_row());
    report.bytes_uploaded += bmp.pixels.size() * sizeof(uint16_t);
    return id;
}

}  // namespace

PrepareReport prepare_resources(DocumentIndex& doc, rhi::Device& device, TextRasterizer& text,
                                ImageDecoder& images, double scale) {
    PrepareReport report;
    const auto& media = doc.document().media();
    for (int i = 0; i < media.size(); ++i) {
        const auto& m = media[i];
        if (m.kind() != v1::MEDIA_KIND_IMAGE) {
            report.warnings.push_back("media " + m.id() + ": only stills in the prototype");
            continue;
        }
        HalfBitmap bmp;
        std::string error;
        if (!images.decode(m.hint_path(), bmp, error)) {
            report.warnings.push_back("media " + m.id() + ": " + error);
            continue;
        }
        doc.media_resources[i] = upload(device, bmp, "media", report);
        ++report.media_textures;
    }
    // Text rasterizes on every core (Core Text objects aren't shared between
    // threads); only the uploads run on the calling thread.
    std::vector<ElementRef*> texts;
    for (auto& ref : doc.elements)
        if (ref.element->has_text()) texts.push_back(&ref);
    std::vector<HalfBitmap> bitmaps(texts.size());
    std::vector<std::string> errors(texts.size());
    std::vector<char> ok(texts.size(), 0);
    std::atomic<size_t> next{0};
    auto work = [&] {
        for (size_t i; (i = next.fetch_add(1)) < texts.size();) {
            const v1::Element& e = *texts[i]->element;
            ok[i] = text.rasterize(e.text(), e.transform().size().x(), e.transform().size().y(), scale, bitmaps[i], errors[i]);
        }
    };
    const unsigned workers = std::min<unsigned>(std::max(1u, std::thread::hardware_concurrency()), 8u);
    std::vector<std::thread> pool;
    for (unsigned w = 1; w < workers && w < texts.size(); ++w) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
    for (size_t i = 0; i < texts.size(); ++i) {
        if (!ok[i]) {
            report.warnings.push_back("text " + texts[i]->element->id() + ": " + errors[i]);
            continue;
        }
        texts[i]->resource = upload(device, bitmaps[i], "text", report);
        ++report.text_textures;
    }
    return report;
}

void release_resources(DocumentIndex& doc, rhi::Device& device) {
    for (auto& ref : doc.elements)
        if (ref.resource != kNoResource) {
            device.destroy_texture(ref.resource);
            ref.resource = kNoResource;
        }
    for (auto& r : doc.media_resources)
        if (r != kNoResource) {
            device.destroy_texture(r);
            r = kNoResource;
        }
}

}  // namespace engine
