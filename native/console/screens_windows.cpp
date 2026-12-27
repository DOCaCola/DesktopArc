// SPDX-License-Identifier: MPL-2.0
#include "desktop.hpp"
#include "display_stream.hpp"
#include "duplication.hpp"
#include "encoders.hpp"
#include "log.hpp"
#include "priority.hpp"
#include "wasapi.hpp"

namespace arc::console {
namespace {
class WindowsScreens : public Screens {
    const wasapi::Apartment apartment;
    std::optional<TimerResolution> resolution;
    const std::filesystem::path openh264;

  public:
    explicit WindowsScreens(const std::filesystem::path &openh264) : openh264(openh264) {
        log::attempt([] { raise_thread(THREAD_PRIORITY_ABOVE_NORMAL); });
        log::attempt([&] { resolution.emplace(); });
    }
    std::unique_ptr<capture::Capture> open(const std::string &device, bool hdr) override {
        capture::attach_to_input_desktop();
        // The names of Windows for its displays are ASCII.
        auto screen = std::make_unique<capture::Duplicator>(std::wstring(device.begin(), device.end()), hdr);
        log::attempt([&] { raise_gpu_thread(screen->device()); });
        return screen;
    }
    std::vector<encode::Candidate> encoders(const capture::Capture &screen) override {
        return encode::find_encoders(static_cast<const capture::Duplicator &>(screen).adapter(), openh264);
    }
};
} // namespace
std::unique_ptr<Screens> open_screens(const std::filesystem::path &openh264) {
    return std::make_unique<WindowsScreens>(openh264);
}
} // namespace arc::console
