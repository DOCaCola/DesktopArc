// SPDX-License-Identifier: MPL-2.0
#include "pointer.hpp"
#include <algorithm>
#include <array>

namespace arc::capture {
namespace {
std::array<uint8_t, 4> little_endian(uint32_t value) {
    return {uint8_t(value), uint8_t(value >> 8), uint8_t(value >> 16), uint8_t(value >> 24)};
}
} // namespace

// FNV-1a
uint64_t extend_hash(uint64_t hash, std::span<const uint8_t> bytes) {
    for (auto byte : bytes)
        hash = (hash ^ byte) * 0x100000001b3;
    return hash;
}
CursorImage convert(const RawShape &shape) {
    const auto width = shape.width;
    const auto height = shape.kind == ShapeKind::Monochrome ? shape.height / 2 : shape.height;
    const auto stride = (width + 7) / 8;
    CursorImage image{0, width, height, shape.hotspot_x, shape.hotspot_y, {}, {}};
    image.argb.resize(size_t(width) * height * 4);
    image.inversion_mask.resize(size_t(stride) * height);
    bool inverts = false;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t bit = 0x80 >> (x % 8);
            auto set = [&](std::array<uint8_t, 4> argb) {
                std::ranges::copy(argb, image.argb.begin() + (size_t(y) * width + x) * 4);
            };
            auto invert = [&] {
                image.inversion_mask[size_t(y) * stride + x / 8] |= bit;
                inverts = true;
            };
            if (shape.kind == ShapeKind::Monochrome) {
                // The first mask keeps the screen and the second one inverts it.
                bool keep = shape.data[size_t(y) * shape.pitch + x / 8] & bit;
                bool flip = shape.data[size_t(y + height) * shape.pitch + x / 8] & bit;
                if (!keep)
                    set(flip ? std::array<uint8_t, 4>{255, 255, 255, 255} : std::array<uint8_t, 4>{255, 0, 0, 0});
                else if (flip)
                    invert();
                continue;
            }
            auto pixel = shape.data.subspan(size_t(y) * shape.pitch + size_t(x) * 4).first<4>();
            uint8_t blue = pixel[0], green = pixel[1], red = pixel[2], alpha = pixel[3];
            if (shape.kind == ShapeKind::Color)
                set({alpha, red, green, blue});
            else if (!alpha)
                set({255, red, green, blue});
            // The color combines with the screen by XOR. Black leaves it as it
            // is, and any other color counts as inverting.
            else if (red || green || blue)
                invert();
        }
    if (!inverts)
        image.inversion_mask.clear();
    image.hash = 0xcbf29ce484222325;
    for (auto value : {width, height, uint32_t(shape.hotspot_x), uint32_t(shape.hotspot_y)})
        image.hash = extend_hash(image.hash, little_endian(value));
    image.hash = extend_hash(extend_hash(image.hash, image.argb), image.inversion_mask);
    return image;
}
} // namespace arc::capture
