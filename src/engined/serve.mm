// engined --serve: the engine process. Listens on a Unix socket for UI
// clients (the native Mac app, enginectl, tests) and drives its outputs.
//
//   engined --serve [--socket PATH] [--headless] [--fake-sdi] [--modules DIR]
//
// Default output: one screen output ("program") in a window, or fullscreen
// on a second display once the controller configures it. --fake-sdi adds an
// SDI output through core.decklink-fake (a simulated Duo 2); simulated outputs
// other than program show in monitor windows, except with --headless.
//
// SPDX-License-Identifier: MPL-2.0
#import <AppKit/AppKit.h>

#include <signal.h>

#include <filesystem>
#include <string>
#include <vector>

#include "engined/engine.h"
#include "engined/monitor_window.h"
#include "engined/sessions.h"
#include "engined/socket_server.h"
#include "rhi_metal/metal_device.h"
#include "text/coretext_layout.h"

namespace engine {

std::string default_socket_path() {
    if (const char* env = std::getenv("ENGINE_SOCKET")) return env;
    const char* home = std::getenv("HOME");
    const std::string dir = std::string(home ? home : "/tmp") + "/Library/Application Support/PresentationEngine";
    std::filesystem::create_directories(dir);
    return dir + "/engine.sock";
}

namespace {

std::string option(const std::vector<std::string>& a, const char* name, const std::string& fallback) {
    for (size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == name) return a[i + 1];
    return fallback;
}

bool flag(const std::vector<std::string>& a, const char* name) {
    for (const auto& x : a)
        if (x == name) return true;
    return false;
}

v1::OutputConfig program_screen() {
    v1::OutputConfig c;
    c.set_id("program");
    c.set_name("Program");
    c.set_kind(v1::OUTPUT_KIND_SCREEN);
    c.set_enabled(true);
    c.mutable_screen();
    c.mutable_mode()->mutable_size()->set_width(1920);
    c.mutable_mode()->mutable_size()->set_height(1080);
    auto* p = c.mutable_program();
    p->set_show_background(true);
    p->set_show_slide(true);
    p->set_show_fixtures(true);
    return c;
}

v1::OutputConfig fake_sdi() {
    v1::OutputConfig c;
    c.set_id("sdi-1");
    c.set_name("SDI 1 (simulated Duo 2)");
    c.set_kind(v1::OUTPUT_KIND_SDI);
    c.set_enabled(true);
    c.mutable_sdi()->set_device_id("decklink:fake-duo2-0001:0");
    c.mutable_mode()->mutable_size()->set_width(1920);
    c.mutable_mode()->mutable_size()->set_height(1080);
    c.mutable_mode()->mutable_frame_rate()->set_num(60000);
    c.mutable_mode()->mutable_frame_rate()->set_den(1001);
    c.set_pixel_format(v1::PIXEL_FORMAT_V210);
    c.mutable_program()->set_show_slide(true);
    return c;
}

struct Server {
    std::unique_ptr<rhi_metal::MetalDevice> device;
    CoreTextRasterizer text;
    ImageIODecoder images;
    MonotonicClock clock;
    std::unique_ptr<Engine> engine;
    SocketServer socket;
    std::unique_ptr<Sessions> sessions;
};

Server* g_server = nullptr;
dispatch_source_t g_signal_sources[2];  // ARC: must outlive run_serve's loop, or they're cancelled

}  // namespace

int run_serve(const std::vector<std::string>& args, const std::string& exe_dir) {
    signal(SIGPIPE, SIG_IGN);
    @autoreleasepool {
        NSApplication* app = NSApplication.sharedApplication;
        // No Dock icon: the UI is the app; the engine only shows output windows.
        app.activationPolicy = NSApplicationActivationPolicyAccessory;

        auto* s = new Server();
        g_server = s;
        std::string error;
        s->device = rhi_metal::MetalDevice::create(error);
        if (!s->device) {
            std::fprintf(stderr, "engined: %s\n", error.c_str());
            return 1;
        }
        s->engine = std::make_unique<Engine>(*s->device, s->text, s->images, s->clock);
        s->engine->modules().load_dir(option(args, "--modules", exe_dir));

        v1::IoConfigure io;
        MonitorWindow::set_enabled(!flag(args, "--headless"));
        if (!flag(args, "--headless")) *io.add_outputs() = program_screen();
        if (flag(args, "--fake-sdi")) *io.add_outputs() = fake_sdi();
        s->engine->configure(io);

        const std::string path = option(args, "--socket", default_socket_path());
        s->sessions = std::make_unique<Sessions>(*s->engine, s->socket);
        if (!s->socket.listen(path, s->sessions.get(), error)) {
            std::fprintf(stderr, "engined: %s\n", error.c_str());
            return 1;
        }
        std::fprintf(stderr, "engined: listening on %s\n", path.c_str());
        std::fflush(stderr);

        // SIGTERM/SIGINT: stop cleanly on the main queue.
        int n = 0;
        for (int sig : {SIGTERM, SIGINT}) {
            signal(sig, SIG_IGN);
            dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sig, 0, dispatch_get_main_queue());
            g_signal_sources[n++] = src;
            dispatch_source_set_event_handler_f(src, [](void*) {
                g_server->socket.stop();
                g_server->sessions.reset();
                g_server->engine.reset();
                std::exit(0);
            });
            dispatch_resume(src);
        }
        [app run];
    }
    return 0;
}

}  // namespace engine
