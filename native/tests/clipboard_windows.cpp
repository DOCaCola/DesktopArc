// SPDX-License-Identifier: MPL-2.0
#include "clipboard_formats.hpp"
#include "clipboard_content.hpp"
#include <iostream>
#include <windows.h>
#include <objbase.h>

using namespace arc::clipboard;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("clipboard conversion failed");
}
int main() try {
    arc::agent::ClipboardContent state;
    state.begin({7, {text, png}, false}, false);
    state.publish();
    state.ready({7, text, "complete"});
    state.cancel(7);
    check(!state.receiving(7) && state.owned->formats.at(text) == "complete");
    state.disconnect();
    state.ready({7, png, "late"});
    check(state.owned->formats.size() == 1 && state.owned->formats.at(text) == "complete");
    state.begin({7, {text}, false}, false);
    state.ready({7, text, "next owner"});
    check(state.owned->formats.at(text) == "complete");
    state.owned.reset(); // WM_DESTROYCLIPBOARD during EmptyClipboard
    state.publish();
    check(state.owned->formats.at(text) == "next owner");
    state.begin({8, {text, png}, false}, false);
    state.ready({8, text, "partial"});
    state.cancel(8);
    state.owned.reset();
    state.publish();
    check(!state.receiving(8) && state.owned->formats.at(text) == "partial");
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
