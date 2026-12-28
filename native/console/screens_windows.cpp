// SPDX-License-Identifier: MPL-2.0
#include "desktop.hpp"
#include "display_stream.hpp"
#include "duplication.hpp"
#include "encoders.hpp"
#include "log.hpp"
#include "priority.hpp"
#include "topology.hpp"
#include "wasapi.hpp"

namespace arc::console {
namespace {
class WindowsScreens : public Screens {
    const wasapi::Apartment apartment;
    std::optional<TimerResolution> resolution;
    const encode::Catalog &catalog;

  public:
    explicit WindowsScreens(const encode::Catalog &catalog) : catalog(catalog) {
        log::attempt([] { raise_thread(THREAD_PRIORITY_ABOVE_NORMAL); });
        log::attempt([&] { resolution.emplace(); });
    }
    Opened open(const std::string &device, bool hdr) override {
        capture::attach_to_input_desktop();
        // The names of Windows for its displays are ASCII.
        auto screen = std::make_unique<capture::Duplicator>(std::wstring(device.begin(), device.end()), hdr);
        log::attempt([&] { raise_gpu_thread(screen->device()); });
        const auto monitors = display::monitors({});
        auto current = std::ranges::find(monitors, device, &desktoparc::v1::HostMonitor::device_name);
        if (current == monitors.end())
            throw capture::NoOutput("display disappeared while opening capture");
        return {std::move(screen), current->refresh_mhz(), current->scale_percent()};
    }
    std::vector<encode::Candidate> encoders(const capture::Capture &screen) override {
        return catalog.find(static_cast<const capture::Duplicator &>(screen).adapter());
    }
};
} // namespace
std::unique_ptr<Screens> open_screens(const encode::Catalog &catalog) {
    return std::make_unique<WindowsScreens>(catalog);
}
} // namespace arc::console
