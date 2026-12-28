// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "virtual_layout.hpp"
#include <filesystem>
#include <memory>

namespace arc::host {
// The owner thread holds one device instance throughout a topology change.
struct VirtualDevice {
    virtual ~VirtualDevice() = default;
    virtual const std::wstring &instance_id() const = 0;
    virtual bool disabled() const = 0;
    virtual void start(const display::VirtualCatalog &) = 0;
    virtual void stop() = 0;
};
class VirtualDriver final : public VirtualDevice {
    struct Device;
    std::unique_ptr<Device> device;
    explicit VirtualDriver(std::unique_ptr<Device>);

  public:
    ~VirtualDriver() override;
    static std::unique_ptr<VirtualDriver> find();
    static void create_node();
    static void update(const std::filesystem::path &inf);
    void remove_node();
    const std::wstring &instance_id() const override;
    bool disabled() const override;
    static constexpr wchar_t settings_directory[] = LR"(C:\VirtualDisplayDriver)";
    // Installation only, with the host stopped. Returns the old directory's
    // new path if it had to be moved aside.
    static std::filesystem::path install_settings(const std::filesystem::path &directory);
    // Creates the directory for SYSTEM and Administrators with read access for
    // the driver. Refuses an existing one that anyone else owns or can change.
    static void prepare_settings(const std::filesystem::path &directory);
    static void write_settings(const std::filesystem::path &directory, const display::VirtualCatalog &);
    // Only after the console has saved its physical topology.
    void start(const display::VirtualCatalog &) override;
    void stop() override;
};
} // namespace arc::host
