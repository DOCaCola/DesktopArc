// SPDX-License-Identifier: MPL-2.0
#include "virtual_layout.hpp"
#include <iostream>
#include <pugixml.hpp>

namespace {
using namespace arc::display;
namespace pb = desktoparc::v1;
void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}
void invalid(const pb::DisplayRequest &request) {
    try {
        VirtualLayout::plan(request, {});
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("invalid layout accepted");
}
VirtualDisplaySpec spec(unsigned width, unsigned height, unsigned refresh = 0) {
    VirtualDisplaySpec result;
    result.set_width_px(width);
    result.set_height_px(height);
    result.set_refresh_mhz(refresh);
    return result;
}
void exercise() {
    pb::DisplayRequest request;
    request.set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    invalid(request);
    ClientScreen screen;
    screen.set_width_px(3025);
    screen.set_height_px(1965);
    screen.set_scale_percent(200);
    auto screens = std::array{screen};
    auto matched = VirtualLayout::plan(request, screens);
    auto &first = matched.displays.at(0);
    check(first.width_px() == 3024 && first.height_px() == 1964 &&
          first.scale_percent() == 200 && first.refresh_mhz() == 60000, "matched screen and default rate");
    request.set_sizing(pb::VIRTUAL_DISPLAY_SIZING_FIXED);
    *request.add_virtual_displays() = spec(1921, 1081, 59940);
    *request.add_virtual_displays() = spec(8192, 4608, 120000);
    request.mutable_virtual_displays(1)->set_x(-7680);
    request.mutable_virtual_displays(1)->set_scale_percent(500);
    *request.add_anticipated_sizes() = spec(1, 1600);
    *request.add_anticipated_sizes() = spec(1513, 951, 120000);
    auto fixed = VirtualLayout::plan(request, screens);
    auto &second = fixed.displays.at(1);
    check(second.width_px() == 7680 && second.height_px() == 4320 && second.x() == -7680 &&
          second.scale_percent() == 300 && fixed.displays[0].scale_percent() == 100, "fixed bounds and positions");
    screens.front().set_fullscreen_width_px(9500);
    screens.front().set_fullscreen_height_px(6500);
    screens.front().set_refresh_mhz(120000);
    auto running = VirtualCatalog::build(fixed, screens);
    check(std::ranges::all_of(running.modes, [](auto mode) {
        return mode.width <= max_virtual_width && mode.height <= max_virtual_height;
    }), "bound client fullscreen suggestions");
    check(running.serves(fixed) && fixed.anticipated.size() == 1 && running.outputs == 2 &&
          running.modes.at(0) == Mode{1920, 1080, 60} && running.modes.at(3) == Mode{1512, 950, 120},
          "requested modes before anticipated modes");
    fixed.anticipated.push_back(spec(1776, 998, 120000));
    check(!running.serves(fixed), "new anticipated mode requires reconfiguration");
    auto xml = running.settings_xml();
    pugi::xml_document settings;
    check(settings.load_string(xml.c_str()), "well-formed driver XML");
    auto root = settings.child("vdd_settings");
    check(root.child("monitors").child("count").text().as_uint() == 2 &&
          root.child("global").child("g_refresh_rate").text().as_uint() == 60 &&
          root.child("cursor").child("HardwareCursor").text().as_bool() &&
          !root.child("logging").child("debuglogging").text().as_bool(true), "driver options");
    size_t index = 0;
    for (auto item : root.child("resolutions").children("resolution")) {
        Mode mode{item.child("width").text().as_uint(), item.child("height").text().as_uint(),
                  item.child("refresh_rate").text().as_uint()};
        check(mode == running.modes.at(index++), "driver mode order");
    }
    check(index == running.modes.size(), "all modes written");
    pb::DisplayStatus active;
    active.set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    auto current = active.add_displays();
    current->set_width_px(7680);
    current->set_height_px(4320);
    current->set_refresh_mhz(120000);
    check(!running.fit(fixed, active), "multiple outputs cannot be resized as one");
    auto window = VirtualLayout{{spec(1520, 960, 120000)}, {}};
    auto fit = running.fit(window, active);
    check(fit && fit->width_px() == 1512 && fit->height_px() == 950, "fit running mode without restart");
    current->set_resolution_set_by_app(true);
    check(!running.fit(window, active), "respect an application's mode");
    current->set_resolution_set_by_app(false);
    current->set_width_px(1512);
    current->set_height_px(950);
    check(!running.fit(window, active), "no redundant mode change");
    *request.add_virtual_displays() = spec(0, 1080);
    invalid(request);
    request.clear_virtual_displays();
    for (int i = 0; i <= arc::max_displays; ++i)
        *request.add_virtual_displays() = spec(1280, 720);
    invalid(request);
}
} // namespace
int main() try {
    exercise();
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
