// SPDX-License-Identifier: MPL-2.0
// Captures the primary monitor. Needs a signed-in desktop.
#include "desktop.hpp"
#include "duplication.hpp"
#include <chrono>
#include <iostream>

using namespace arc::capture;
static void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
int main() try {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
        std::cout << "No monitor in this session\n";
        return 77;
    }
    auto desktop = attach_to_input_desktop();
    check(desktop == input_desktop(), "input desktop");
    Duplicator output(monitor.szDevice, false);
    const auto area = output.area();
    check(EqualRect(&area, &monitor.rcMonitor), "area of the monitor");
    auto other = adapter_of(monitor.szDevice), own = output.adapter();
    check(other.LowPart == own.LowPart && other.HighPart == own.HighPart, "display adapter");

    // The first frame has the whole picture. Later ones wait for a change.
    bool picture = false, pointer = false;
    uint64_t time = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (int n = 0; std::chrono::steady_clock::now() < end; ++n) {
        SetCursorPos(area.left + 100 + n % 50, area.top + 100);
        auto captured = output.next_frame(100);
        if (!captured)
            continue;
        check(captured->time >= time, "time of a frame");
        time = captured->time;
        picture |= captured->picture != nullptr;
        if (captured->position)
            pointer |= captured->position->x >= 100 && captured->position->x < 150 && captured->position->y == 100;
    }
    check(picture && pointer, "a picture and the pointer");
    std::cout << output.width() << " x " << output.height() << " pixels captured\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
