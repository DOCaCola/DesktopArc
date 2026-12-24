// SPDX-License-Identifier: MPL-2.0
#include "gamepad_host.hpp"
#include <iostream>

int main() try {
    auto factory = arc::host::windows_gamepads();
    if (!factory) {
        std::cerr << "No compatible controller bus\n";
        return 77;
    }
    arc::host::HostGamepads pads;
    for (unsigned round = 0; round < 2; ++round) {
        for (unsigned slot = 0; slot < arc::max_gamepads; ++slot) {
            auto result = pads.attach(slot, factory, [] {});
            if (!result.attached())
                throw std::runtime_error(result.message());
        }
        pads.remove(0);
        pads.clear();
    }
    std::cout << "Attached and released four neutral controllers twice\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
