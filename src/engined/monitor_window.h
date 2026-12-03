// Output windows besides Program: a screen output with no display of its own,
// and the monitor window a simulated SDI output (core.decklink-fake) shows,
// so what goes "on the wire" can be watched without a card. They share one
// placement: a row along the bottom of the main screen, right to left.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <memory>
#include <string>

#include "rhi/rhi.h"

#ifdef __OBJC__
@class NSWindow;
#endif

namespace engine {

class Engine;

#ifdef __OBJC__
// Sizes a window's content to fit width x height in a monitor slot, and puts
// it in the next free slot along the bottom of the main screen.
void place_monitor_window(NSWindow* window, uint32_t width, uint32_t height);
#endif

class MonitorWindow {
public:
    // Off for a headless engine (--headless): open() then returns nullptr.
    static void set_enabled(bool enabled);
    static std::unique_ptr<MonitorWindow> open(Engine& engine, const std::string& title, uint32_t width,
                                               uint32_t height);
    virtual ~MonitorWindow() = default;

    // Inside a frame: converts the composite into the window's next drawable
    // and presents it with the frame's command buffer. Skips when the window
    // has no drawable to spare; the output itself never waits on it.
    virtual void encode(rhi::CommandList& cmd, rhi::TextureId composite) = 0;
};

}  // namespace engine
