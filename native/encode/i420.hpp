// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>

namespace arc::encode {
// Converts a BGRA picture to the planes Y, U and V in BT.709 with limited
// range, without gaps between the rows. A color value is the mean of two by
// two pixels, so the width and the height are even.
inline void convert_to_i420(const uint8_t *pixels, size_t stride, uint32_t width, uint32_t height, uint8_t *planes) {
    // In units of 1/65536, with rounding
    constexpr int half = 1 << 15;
    auto *luma = planes, *u = planes + size_t(width) * height, *v = u + size_t(width / 2) * (height / 2);
    for (uint32_t y = 0; y < height; ++y, luma += width) {
        const auto *row = pixels + y * stride;
        for (uint32_t x = 0; x < width; ++x)
            luma[x] = uint8_t((4064 * row[4 * x] + 40254 * row[4 * x + 1] + 11966 * row[4 * x + 2] + (16 << 16) + half) >> 16);
    }
    for (uint32_t y = 0; y < height; y += 2, u += width / 2, v += width / 2) {
        const auto *upper = pixels + y * stride, *lower = upper + stride;
        for (uint32_t x = 0; x < width / 2; ++x) {
            auto sum = [&](size_t color) {
                const auto left = 8 * size_t(x) + color, right = left + 4;
                return upper[left] + upper[right] + lower[left] + lower[right];
            };
            const int blue = sum(0), green = sum(1), red = sum(2);
            u[x] = uint8_t((28785 * blue - 22189 * green - 6596 * red + (128 << 18) + 4 * half) >> 18);
            v[x] = uint8_t((-2639 * blue - 26145 * green + 28784 * red + (128 << 18) + 4 * half) >> 18);
        }
    }
}
} // namespace arc::encode
