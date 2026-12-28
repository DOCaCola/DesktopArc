// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"
#include "session.hpp"
#include "session_status.hpp"
#include "protocol.hpp"
#include <functional>
#include <stop_token>
#include <vector>
namespace arc::client {
class BrokerAccount;
class ClientLogin;
class Media;
class DirectInput;
class Preferences;
class Sharing;
struct SharingSink;
enum class HostLookup { DeviceID, DeviceIDOrName };
struct BrokerRoute {
    broker::Address address;
    broker::Mode mode = broker::Mode::Automatic;
    std::optional<std::string> proxy, bind;
    HostLookup lookup = HostLookup::DeviceID;
};
struct SessionAccess {
    std::string account;
    desktoparc::v1::Role role;
    std::vector<std::string> adapters;
};
struct SessionEvents {
    virtual ~SessionEvents() = default;
    virtual void host_update(const HostUpdate &) = 0;
    virtual void display_offer(const SessionAccess &, const desktoparc::v1::Hello &,
                           const desktoparc::v1::DisplayOffer &, bool renewed) = 0;
    virtual void streaming(const desktoparc::v1::DisplayStatus &) = 0;
    virtual void audio_endpoints(const desktoparc::v1::AudioEndpoints &) = 0;
    virtual void gamepad_status(const desktoparc::v1::GamepadStatus &) = 0;
    virtual void gamepad_feedback(const desktoparc::v1::GamepadFeedback &) = 0;
    void stopped(std::bitset<max_gamepads> motors) {
        for (uint32_t slot = 0; slot < max_gamepads; ++slot) {
            if (!motors.test(slot))
                continue;
            desktoparc::v1::GamepadFeedback off;
            off.set_index(slot);
            gamepad_feedback(off);
        }
    }
    virtual void input_ownership(bool granted) = 0;
    virtual void lock_keys(const desktoparc::v1::LockKeys &) = 0;
    virtual void capture_hint(const desktoparc::v1::CaptureHint &) = 0;
    virtual void microphone_sending(bool sending) = 0;
    virtual void microphone_unavailable(const std::string &reason) = 0;
    virtual void reconnecting(uint32_t attempt, const std::string &reason) = 0;
};
struct SessionConfig {
    std::string host;
    uint16_t port = 40400;
    std::optional<identity::Fingerprint> pin;
    std::filesystem::path key = "arc-probe.key";
    std::string device_name = "DesktopArc probe";
    std::optional<desktoparc::v1::Hello> capabilities;
    bool paired = false;
    ClientLogin *login = nullptr;
    bool choose_displays = false;
    std::chrono::seconds timeout{15};
    std::optional<BrokerRoute> broker;
    BrokerAccount *account = nullptr;
    SessionEvents *events = nullptr;
    Preferences *preferences = nullptr;
    Sharing *sharing = nullptr;
    SharingSink *sharing_sink = nullptr;
    std::optional<std::string> bind;
};
using ApprovalPrompt =
    std::function<void(const std::string &origin, const std::string &code, std::chrono::seconds)>;
struct AccountInfo {
    std::string device_id, email, display_name;
};
AccountInfo enroll_device(const SessionConfig &, const ApprovalPrompt &, std::stop_token = {});
struct ProbeResult {
    identity::Fingerprint fingerprint;
    std::optional<desktoparc::v1::Hello> welcome;
    std::optional<SessionAccess> signed_in;
};
// A probe with a video sink returns after the first complete keyframe.
// A running session keeps streaming until cancellation or a peer error.
ProbeResult probe(const SessionConfig &, Media *video = nullptr);
void stream(const SessionConfig &, Media &media, DirectInput &input, std::stop_token stop);
} // namespace arc::client
