// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.pb.h"
#include <cstdio>
#include <optional>
#include <string>

namespace arc::host {
// One outstanding offer per helper. The sender serializes both directions.
class PasteReport {
    using Packet = desktoparc::worker::v1::UserPacket;
    using Failure = Packet::PasteFailure;
    uint64_t serial = 0, pending = 0, grant = 0;

  public:
    void offer(Packet &packet) {
        grant = packet.grant();
        pending = ++serial;
        packet.set_paste_offer(pending);
    }
    void cancel() { pending = 0; }
    std::optional<std::string> take(const Packet &packet) {
        if (!pending || packet.paste_offer() != pending || grant != packet.grant())
            return {};
        const auto &failure = packet.paste_failure();
        std::string reason;
        switch (failure.reason()) {
        case Failure::INVALID_OFFER: reason = "invalid clipboard file list"; break;
        case Failure::NO_DESCRIPTORS: reason = "no usable clipboard file descriptors"; break;
        case Failure::CLIPBOARD_BUSY: {
            char code[11];
            std::snprintf(code, sizeof code, "0x%08X", unsigned(failure.hresult()));
            reason = std::string("OleSetClipboard failed, HRESULT ") + code;
            break;
        }
        case Failure::PREPARATION_FAILED: reason = "could not prepare virtual files"; break;
        default: return {};
        }
        cancel();
        return "Cannot place client files on clipboard: " + reason;
    }
};
} // namespace arc::host
