// SPDX-License-Identifier: MPL-2.0
#include "i420.hpp"
#include <cmath>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

static void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
struct Color {
    double red, green, blue;
    // The definition of BT.709 with limited range
    double luma() const { return .2126 * red + .7152 * green + .0722 * blue; }
    double y() const { return 16 + 219 * luma() / 255; }
    double u() const { return 128 + 224 * (blue - luma()) / 1.8556 / 255; }
    double v() const { return 128 + 224 * (red - luma()) / 1.5748 / 255; }
};

int main() try {
    constexpr uint32_t width = 38, height = 22;
    // The rows of a GPU have gaps.
    constexpr size_t stride = 256;
    std::mt19937 random(1);
    std::vector<uint8_t> pixels(stride * height), planes(width * height * 3 / 2 + 1, 0xaa);
    for (int run = 0; run < 200; ++run) {
        // Plain colors reach the limits of every value.
        const bool plain = run % 2;
        const uint32_t color = random();
        for (size_t n = 0; n < pixels.size(); ++n)
            pixels[n] = plain ? (color >> n % 4 * 8 & 1 ? 255 : 0) : uint8_t(random());
        arc::encode::convert_to_i420(pixels.data(), stride, width, height, planes.data());
        auto pixel = [&](size_t x, size_t y) {
            const auto *p = &pixels[y * stride + 4 * x];
            return Color{double(p[2]), double(p[1]), double(p[0])};
        };
        auto close = [](uint8_t value, double expected) { return std::abs(value - expected) <= .52; };
        for (size_t y = 0; y < height; ++y)
            for (size_t x = 0; x < width; ++x)
                require(close(planes[y * width + x], pixel(x, y).y()), "the brightness of a pixel");
        for (size_t y = 0; y < height / 2; ++y)
            for (size_t x = 0; x < width / 2; ++x) {
                Color mean{};
                for (auto part : {pixel(2 * x, 2 * y), pixel(2 * x + 1, 2 * y), pixel(2 * x, 2 * y + 1),
                                  pixel(2 * x + 1, 2 * y + 1)}) {
                    mean.red += part.red / 4;
                    mean.green += part.green / 4;
                    mean.blue += part.blue / 4;
                }
                const auto at = width * height + y * (width / 2) + x;
                require(close(planes[at], mean.u()), "the blue difference");
                require(close(planes[at + width * height / 4], mean.v()), "the red difference");
            }
        require(planes.back() == 0xaa, "nothing after the planes");
    }
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
