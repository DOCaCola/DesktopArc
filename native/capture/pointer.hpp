// SPDX-License-Identifier: MPL-2.0
// Pointer shapes of Desktop Duplication, converted for the client.
#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace arc::capture {
struct CursorImage {
    // Covers everything below, so the host sends the pixels of a shape once.
    uint64_t hash;
    uint32_t width, height;
    int32_t hotspot_x, hotspot_y;
    // The A, R, G and B bytes of each pixel with premultiplied alpha
    std::vector<uint8_t> argb;
    // One bit per pixel, the most significant one first, in rows of whole
    // bytes. Empty when no pixel inverts.
    std::vector<uint8_t> inversion_mask;
    bool operator==(const CursorImage &) const = default;
};
// The values of DXGI_OUTDUPL_POINTER_SHAPE_TYPE
enum class ShapeKind : uint32_t { Monochrome = 1, Color = 2, MaskedColor = 4 };
struct RawShape {
    ShapeKind kind;
    // A monochrome shape has two masks below each other, which makes it twice
    // as high as the pointer.
    uint32_t width, height, pitch;
    int32_t hotspot_x, hotspot_y;
    std::span<const uint8_t> data;
};
CursorImage convert(const RawShape &);
// Continues the hash of a shape over properties that change how it shows.
uint64_t extend_hash(uint64_t hash, std::span<const uint8_t> bytes);
} // namespace arc::capture
