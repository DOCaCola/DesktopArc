// SPDX-License-Identifier: MPL-2.0
#pragma once

namespace arc::audio {
constexpr unsigned host_kbps(unsigned channels, bool high) {
    return (channels == 8 ? 448 : channels == 6 ? 320 : 128) + (high ? 128 : 0);
}
} // namespace arc::audio
