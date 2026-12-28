// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "injector.hpp"
#include <utility>

namespace arc::console {
// Only look up a window for a key press or click. Mouse motion can reach
// thousands of events per second.
enum class Target { None, Foreground, Pointer };
inline Target input_target(const InputEvent &event) {
    if (auto key = std::get_if<KeyEvent>(&event); key && key->down)
        return Target::Foreground;
    if (auto button = std::get_if<ButtonEvent>(&event); button && button->down)
        return Target::Pointer;
    return Target::None;
}

class Responsiveness {
    uint32_t unresponsive = 0;

  public:
    // Zero means the destination is responding. An unknown destination
    // provides no evidence of recovery and must not change this state.
    bool changed(uint32_t hung_process) {
        return std::exchange(unresponsive, hung_process) != hung_process;
    }
};
} // namespace arc::console
