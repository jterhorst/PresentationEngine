// Loads native modules (include/engine/module.h) with dlopen and keeps the
// providers they register. One host for the engine process.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/clock.h"
#include "engine/module.h"

namespace engine {

class ModuleHost {
public:
    explicit ModuleHost(const Clock& clock);
    ~ModuleHost();
    ModuleHost(const ModuleHost&) = delete;
    ModuleHost& operator=(const ModuleHost&) = delete;

    // Loads a module dylib once; returns its id, or "" with `error` set.
    std::string load(const std::string& path, std::string& error);
    // Loads every *.dylib in `dir` (the engine's modules folder).
    void load_dir(const std::string& dir);

    struct OutputProvider {
        std::string module_id;
        em_output_provider provider;
    };
    const std::vector<OutputProvider>& outputs() const { return outputs_; }

    // The provider owning `device_id` (enumerates each), optionally limited to a module.
    const OutputProvider* find_output(const std::string& device_id, const std::string& module_id = "") const;

    int64_t now_ns() const { return clock_.now(); }

private:
    static int64_t host_now(void* ctx);
    static void host_log(void* ctx, em_log_level level, const char* module_id, const char* message);
    static em_result host_register_output(void* ctx, const em_output_provider* p);
    static em_result host_register_input(void* ctx, const em_input_provider* p);
    static void host_devices_changed(void* ctx, const char* module_id);

    struct Loaded {
        std::string path;
        void* handle = nullptr;
        const em_module_descriptor* descriptor = nullptr;
        void* module_ctx = nullptr;
    };

    const Clock& clock_;
    em_host_api api_{};
    std::vector<Loaded> loaded_;
    std::vector<OutputProvider> outputs_;
    std::vector<em_input_provider> inputs_;
    std::string loading_id_;
};

}  // namespace engine
