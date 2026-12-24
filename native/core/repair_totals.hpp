// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>

namespace arc::rtp {
// Codec payload octets. Exclude the two-byte original sequence on RTX.
struct RepairTotals {
    uint64_t original = 0, retransmitted = 0;
    uint64_t discarded_packets = 0, discarded_bytes = 0, pending_bytes = 0;
};
} // namespace arc::rtp
