// SPDX-License-Identifier: MPL-2.0
#include "virtual_driver.hpp"
#include "state_file.hpp"
#include "temp.hpp"
#include <iostream>

int main() try {
    using namespace arc::host;
    // Inspect the installed adapter without installing, enabling or disabling it.
    auto device = VirtualDriver::find();
    if (device && device->instance_id().empty())
        throw std::runtime_error("missing virtual adapter identity");
    std::cout << "Virtual adapter " << (!device ? "absent" : device->disabled() ? "disabled" : "enabled")
              << std::endl;
    arc::test::Temp temp;
    auto directory = temp.root / "driver";
    auto file = directory / "vdd_settings.xml";
    arc::display::VirtualCatalog catalog{1, {{1920, 1080, 60}}};
    VirtualDriver::write_settings(directory, catalog);
    if (state::read(file) != catalog.settings_xml())
        throw std::runtime_error("initial catalog");
    catalog.outputs = 2;
    catalog.modes.push_back({2560, 1440, 120});
    VirtualDriver::write_settings(directory, catalog);
    if (state::read(file) != catalog.settings_xml() || std::filesystem::exists(directory / "vdd_settings.xml.tmp"))
        throw std::runtime_error("catalog replacement");
    try {
        VirtualDriver::write_settings(directory, {0, {}});
        throw std::runtime_error("empty driver settings accepted");
    } catch (const std::invalid_argument &) {
        if (state::read(file) != catalog.settings_xml())
            throw std::runtime_error("invalid layout disturbed existing catalog");
    }
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
