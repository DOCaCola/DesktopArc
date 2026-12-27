// SPDX-License-Identifier: MPL-2.0
#include "pointer.hpp"
#include <cstdio>
#include <stdexcept>

using namespace arc::capture;
static void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
int main() try {
    using Bytes = std::vector<uint8_t>;
    // Ten by two pixels in rows of four bytes. The upper mask keeps the screen
    // and the lower one inverts it.
    const Bytes masks{0b00111111, 0xff, 9, 9, 0xff, 0xff, 9, 9, 0b01010000, 0, 9, 9, 0, 0b01000000, 9, 9};
    auto image = convert({ShapeKind::Monochrome, 10, 4, 4, 3, 1, masks});
    Bytes argb(80);
    argb[0] = argb[4] = argb[5] = argb[6] = argb[7] = 255;
    check(image.width == 10 && image.height == 2 && image.argb == argb, "monochrome pixels");
    check(image.inversion_mask == Bytes{0b00010000, 0, 0, 0b01000000}, "inverted pixels");

    const Bytes color{1, 2, 3, 4, 5, 6, 7, 8};
    image = convert({ShapeKind::Color, 2, 1, 8, -1, 5, color});
    check(image.argb == Bytes{4, 3, 2, 1, 8, 7, 6, 5} && image.inversion_mask.empty(), "color");
    check(image.hotspot_x == -1 && image.hotspot_y == 5 && image.hash == 0xdd51d736f52e124f, "hash");
    check(extend_hash(image.hash, Bytes{1}) != image.hash, "extended hash");

    // One pixel replaces the screen, one leaves it and one inverts it.
    const Bytes masked{1, 2, 3, 0, 0, 0, 0, 255, 0, 0, 1, 255};
    image = convert({ShapeKind::MaskedColor, 3, 1, 12, 0, 0, masked});
    check(image.argb == Bytes{255, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0}, "masked color");
    check(image.inversion_mask == Bytes{0b00100000}, "inverted color");
    puts("Pointer shapes converted");
} catch (const std::exception &error) {
    fprintf(stderr, "%s\n", error.what());
    return 1;
}
