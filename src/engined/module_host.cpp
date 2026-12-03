// SPDX-License-Identifier: MPL-2.0
#include "engined/module_host.h"

#include <dlfcn.h>

#include <cstdio>
#include <filesystem>

namespace engine {

ModuleHost::ModuleHost(const Clock& clock) : clock_(clock) {
    api_.abi_version = EM_ABI_VERSION;
    api_.struct_size = sizeof api_;
    api_.host_ctx = this;
    api_.now_ns = host_now;
    api_.log = host_log;
    api_.register_output_provider = host_register_output;
    api_.register_input_provider = host_register_input;
    api_.devices_changed = host_devices_changed;
}

ModuleHost::~ModuleHost() {
    // Callers close every handle first (outputs stop before the host goes).
    for (auto it = loaded_.rbegin(); it != loaded_.rend(); ++it) {
        if (it->descriptor && it->descriptor->shutdown) it->descriptor->shutdown(it->module_ctx);
        if (it->handle) dlclose(it->handle);
    }
}

std::string ModuleHost::load(const std::string& path, std::string& error) {
    for (const auto& l : loaded_)
        if (l.path == path) return l.descriptor->id;
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        error = dlerror();
        return "";
    }
    auto entry = reinterpret_cast<em_module_entry_fn>(dlsym(handle, EM_MODULE_ENTRY_SYMBOL));
    const em_module_descriptor* d = entry ? entry() : nullptr;
    if (!d || d->abi_version != EM_ABI_VERSION) {
        error = !d ? "missing em_module_entry" : "module ABI version mismatch";
        dlclose(handle);
        return "";
    }
    Loaded l{path, handle, d, nullptr};
    loading_id_ = d->id;
    if (d->init(&api_, &l.module_ctx) != EM_OK) {
        error = std::string("init failed: ") + d->id;
        dlclose(handle);
        return "";
    }
    loading_id_.clear();
    loaded_.push_back(l);
    std::fprintf(stderr, "engined: loaded module %s %s (%s)\n", d->id, d->version, d->license);
    return d->id;
}

void ModuleHost::load_dir(const std::string& dir) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (e.path().extension() != ".dylib") continue;
        std::string error;
        if (load(e.path().string(), error).empty())
            std::fprintf(stderr, "engined: module %s: %s\n", e.path().c_str(), error.c_str());
    }
}

const ModuleHost::OutputProvider* ModuleHost::find_output(const std::string& device_id,
                                                          const std::string& module_id) const {
    for (const auto& o : outputs_) {
        if (!module_id.empty() && o.module_id != module_id) continue;
        em_device_info devs[32];
        uint32_t n = 0;
        o.provider.enumerate(o.provider.provider_ctx, devs, 32, &n);
        for (uint32_t i = 0; i < n && i < 32; ++i)
            if (device_id == devs[i].id) return &o;
    }
    return nullptr;
}

int64_t ModuleHost::host_now(void* ctx) { return static_cast<ModuleHost*>(ctx)->clock_.now(); }

void ModuleHost::host_log(void*, em_log_level level, const char* module_id, const char* message) {
    static const char* names[] = {"", "debug", "info", "warning", "error"};
    std::fprintf(stderr, "engined: [%s] %s: %s\n", names[level >= 1 && level <= 4 ? level : 0], module_id, message);
}

em_result ModuleHost::host_register_output(void* ctx, const em_output_provider* p) {
    auto* self = static_cast<ModuleHost*>(ctx);
    if (!p || p->struct_size < sizeof(em_output_provider)) return EM_ERR_INVALID_ARGUMENT;
    self->outputs_.push_back({self->loading_id_, *p});
    return EM_OK;
}

em_result ModuleHost::host_register_input(void* ctx, const em_input_provider* p) {
    auto* self = static_cast<ModuleHost*>(ctx);
    if (!p || p->struct_size < sizeof(em_input_provider)) return EM_ERR_INVALID_ARGUMENT;
    self->inputs_.push_back(*p);
    return EM_OK;
}

void ModuleHost::host_devices_changed(void*, const char* module_id) {
    std::fprintf(stderr, "engined: devices changed in %s\n", module_id);
}

}  // namespace engine
