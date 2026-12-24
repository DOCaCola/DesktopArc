// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_stream_events.h"
#include "identity.hpp"
#include <optional>
#include <stdexcept>
#include <utility>
namespace arc::client {
struct HostKey {
    std::string hex, display, id;
    ArcHostKey key;
    HostKey(const HostKey &) = delete;
    HostKey &operator=(const HostKey &) = delete;
    explicit HostKey(identity::Fingerprint pin)
        : hex(pin.hex()), display(pin.groups()), id(pin.short_id()),
          key{hex.c_str(), display.c_str(), id.c_str()} {}
};
struct ChangedHost {
    identity::Fingerprint pinned, presented;
};
struct SessionEnded : std::runtime_error {
    ArcSessionEnd reason;
    std::optional<ChangedHost> keys;
    SessionEnded(ArcSessionEnd reason, const std::string &message)
        : std::runtime_error(message), reason(reason) {}
    explicit SessionEnded(ChangedHost change)
        : std::runtime_error("device key changed"), reason(ARC_HOST_KEY_CHANGED), keys(change) {}
};
// A connection_lost signal takes the transport resume path.
ArcSessionEnd end_reason(std::string_view reason);
} // namespace arc::client
