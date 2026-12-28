// SPDX-License-Identifier: MPL-2.0
#include "clipboard_formats.hpp"
#include <iostream>
#include <windows.h>
#include <objbase.h>

using namespace arc::clipboard;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("clipboard conversion failed");
}
int main() try {
    check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
    const std::string wire = "Grüße" + std::string(1, char(10)) + "東京 🦊";
    auto unicode = to_unicode(wire);
    check(unicode.size() > wire.size() && unicode.back() == 0 && from_unicode(unicode) == wire);
    BITMAPINFOHEADER header{};
    header.biSize = sizeof header;
    header.biWidth = 2;
    header.biHeight = 1;
    header.biPlanes = 1;
    header.biBitCount = 24;
    std::string dib(reinterpret_cast<const char *>(&header), sizeof header);
    for (unsigned byte : {1, 2, 3, 10, 20, 30, 0, 0})
        dib.push_back(char(byte));
    auto png = to_png(dib);
    auto pixels = to_dib(png);
    check(pixels.size() == sizeof(BITMAPV5HEADER) + 8);
    auto data = pixels.substr(sizeof(BITMAPV5HEADER));
    check(data[0] == 1 && data[2] == 3 && data[4] == 10 && data[6] == 30);
    pixels.back() = 90;
    check(to_dib(to_png(pixels)) == pixels);
    bool rejected = false;
    try {
        to_png(dib.substr(0, 12));
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    check(rejected);
    CoUninitialize();
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
