// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "virtual_layout.hpp"
#include <filesystem>
#include <memory>

namespace arc::host {
// The owner thread holds one device instance throughout a topology change.
class VirtualDriver {
    struct Device;
    std::unique_ptr<Device> device;
    explicit VirtualDriver(std::unique_ptr<Device>);

  public:
    ~VirtualDriver();
    static std::unique_ptr<VirtualDriver> find();
    const std::wstring &instance_id() const;
    bool disabled() const;
    static void write_settings(const std::filesystem::path &directory, const display::VirtualCatalog &);
    // Only after the console has saved its physical topology.
    void start(const display::VirtualCatalog &);
    void stop();
};
} // namespace arc::host
