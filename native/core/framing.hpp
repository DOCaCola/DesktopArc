// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace arc {
inline constexpr size_t max_frame = 4 * 1024 * 1024;

inline uint32_t frame_size(std::string_view data) {
    if (data.size() < 4)
        throw std::invalid_argument("short IPC header");
    uint32_t len = 0;
    for (unsigned i = 0; i < 4; i++)
        len |= uint32_t(uint8_t(data[i])) << (8 * i);
    if (len > max_frame)
        throw std::length_error("IPC message exceeds 4 MiB");
    return len;
}
} // namespace arc
