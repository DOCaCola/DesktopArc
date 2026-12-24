// SPDX-License-Identifier: MPL-2.0
// USB HID keyboard page, macOS virtual key codes and Windows set 1 scan codes.
#include "keymap.hpp"
#include <array>

namespace arc::keys {
namespace {
constexpr auto mac_codes = [] {
    std::array<Usage, 128> result{};

    result[0x00] = 0x04;
    result[0x01] = 0x16;
    result[0x02] = 0x07;
    result[0x03] = 0x09;
    result[0x04] = 0x0b;
    result[0x05] = 0x0a;
    result[0x06] = 0x1d;
    result[0x07] = 0x1b;
    result[0x08] = 0x06;
    result[0x09] = 0x19;
    result[0x0a] = 0x64;
    result[0x0b] = 0x05;
    result[0x0c] = 0x14;
    result[0x0d] = 0x1a;
    result[0x0e] = 0x08;
    result[0x0f] = 0x15;
    result[0x10] = 0x1c;
    result[0x11] = 0x17;
    result[0x12] = 0x1e;
    result[0x13] = 0x1f;
    result[0x14] = 0x20;
    result[0x15] = 0x21;
    result[0x16] = 0x23;
    result[0x17] = 0x22;
    result[0x18] = 0x2e;
    result[0x19] = 0x26;
    result[0x1a] = 0x24;
    result[0x1b] = 0x2d;
    result[0x1c] = 0x25;
    result[0x1d] = 0x27;
    result[0x1e] = 0x30;
    result[0x1f] = 0x12;
    result[0x20] = 0x18;
    result[0x21] = 0x2f;
    result[0x22] = 0x0c;
    result[0x23] = 0x13;
    result[0x24] = 0x28;
    result[0x25] = 0x0f;
    result[0x26] = 0x0d;
    result[0x27] = 0x34;
    result[0x28] = 0x0e;
    result[0x29] = 0x33;
    result[0x2a] = 0x31;
    result[0x2b] = 0x36;
    result[0x2c] = 0x38;
    result[0x2d] = 0x11;
    result[0x2e] = 0x10;
    result[0x2f] = 0x37;
    result[0x30] = 0x2b;
    result[0x31] = 0x2c;
    result[0x32] = 0x35;
    result[0x33] = 0x2a;
    result[0x35] = 0x29;
    result[0x36] = 0xe7;
    result[0x37] = 0xe3;
    result[0x38] = 0xe1;
    result[0x39] = 0x39;
    result[0x3a] = 0xe2;
    result[0x3b] = 0xe0;
    result[0x3c] = 0xe5;
    result[0x3d] = 0xe6;
    result[0x3e] = 0xe4;
    result[0x40] = 0x6c;
    result[0x41] = 0x63;
    result[0x43] = 0x55;
    result[0x45] = 0x57;
    result[0x47] = 0x53;
    result[0x48] = 0x80;
    result[0x49] = 0x81;
    result[0x4a] = 0x7f;
    result[0x4b] = 0x54;
    result[0x4c] = 0x58;
    result[0x4e] = 0x56;
    result[0x4f] = 0x6d;
    result[0x50] = 0x6e;
    result[0x51] = 0x67;
    result[0x52] = 0x62;
    result[0x53] = 0x59;
    result[0x54] = 0x5a;
    result[0x55] = 0x5b;
    result[0x56] = 0x5c;
    result[0x57] = 0x5d;
    result[0x58] = 0x5e;
    result[0x59] = 0x5f;
    result[0x5a] = 0x6f;
    result[0x5b] = 0x60;
    result[0x5c] = 0x61;
    result[0x5d] = 0x89;
    result[0x5e] = 0x87;
    result[0x5f] = 0x85;
    result[0x60] = 0x3e;
    result[0x61] = 0x3f;
    result[0x62] = 0x40;
    result[0x63] = 0x3c;
    result[0x64] = 0x41;
    result[0x65] = 0x42;
    result[0x66] = 0x91;
    result[0x67] = 0x44;
    result[0x68] = 0x90;
    result[0x69] = 0x68;
    result[0x6a] = 0x6b;
    result[0x6b] = 0x69;
    result[0x6d] = 0x43;
    result[0x6e] = 0x65;
    result[0x6f] = 0x45;
    result[0x71] = 0x6a;
    result[0x72] = 0x49;
    result[0x73] = 0x4a;
    result[0x74] = 0x4b;
    result[0x75] = 0x4c;
    result[0x76] = 0x3d;
    result[0x77] = 0x4d;
    result[0x78] = 0x3b;
    result[0x79] = 0x4e;
    result[0x7a] = 0x3a;
    result[0x7b] = 0x50;
    result[0x7c] = 0x4f;
    result[0x7d] = 0x51;
    result[0x7e] = 0x52;
    return result;
}();
struct Entry {
    std::string_view windows, mac;
    std::optional<WindowsKey> injection;
};
constexpr auto descriptions = [] {
    std::array<Entry, 256> result{};
    using enum WindowsKey::Kind;
    result[0x04] = {"A", "A", WindowsKey{Scan, 0x1e}};
    result[0x05] = {"B", "B", WindowsKey{Scan, 0x30}};
    result[0x06] = {"C", "C", WindowsKey{Scan, 0x2e}};
    result[0x07] = {"D", "D", WindowsKey{Scan, 0x20}};
    result[0x08] = {"E", "E", WindowsKey{Scan, 0x12}};
    result[0x09] = {"F", "F", WindowsKey{Scan, 0x21}};
    result[0x0a] = {"G", "G", WindowsKey{Scan, 0x22}};
    result[0x0b] = {"H", "H", WindowsKey{Scan, 0x23}};
    result[0x0c] = {"I", "I", WindowsKey{Scan, 0x17}};
    result[0x0d] = {"J", "J", WindowsKey{Scan, 0x24}};
    result[0x0e] = {"K", "K", WindowsKey{Scan, 0x25}};
    result[0x0f] = {"L", "L", WindowsKey{Scan, 0x26}};
    result[0x10] = {"M", "M", WindowsKey{Scan, 0x32}};
    result[0x11] = {"N", "N", WindowsKey{Scan, 0x31}};
    result[0x12] = {"O", "O", WindowsKey{Scan, 0x18}};
    result[0x13] = {"P", "P", WindowsKey{Scan, 0x19}};
    result[0x14] = {"Q", "Q", WindowsKey{Scan, 0x10}};
    result[0x15] = {"R", "R", WindowsKey{Scan, 0x13}};
    result[0x16] = {"S", "S", WindowsKey{Scan, 0x1f}};
    result[0x17] = {"T", "T", WindowsKey{Scan, 0x14}};
    result[0x18] = {"U", "U", WindowsKey{Scan, 0x16}};
    result[0x19] = {"V", "V", WindowsKey{Scan, 0x2f}};
    result[0x1a] = {"W", "W", WindowsKey{Scan, 0x11}};
    result[0x1b] = {"X", "X", WindowsKey{Scan, 0x2d}};
    result[0x1c] = {"Y", "Y", WindowsKey{Scan, 0x15}};
    result[0x1d] = {"Z", "Z", WindowsKey{Scan, 0x2c}};
    result[0x1e] = {"1", "1", WindowsKey{Scan, 0x02}};
    result[0x1f] = {"2", "2", WindowsKey{Scan, 0x03}};
    result[0x20] = {"3", "3", WindowsKey{Scan, 0x04}};
    result[0x21] = {"4", "4", WindowsKey{Scan, 0x05}};
    result[0x22] = {"5", "5", WindowsKey{Scan, 0x06}};
    result[0x23] = {"6", "6", WindowsKey{Scan, 0x07}};
    result[0x24] = {"7", "7", WindowsKey{Scan, 0x08}};
    result[0x25] = {"8", "8", WindowsKey{Scan, 0x09}};
    result[0x26] = {"9", "9", WindowsKey{Scan, 0x0a}};
    result[0x27] = {"0", "0", WindowsKey{Scan, 0x0b}};
    result[0x28] = {"Enter", "Return", WindowsKey{Scan, 0x1c}};
    result[0x29] = {"Esc", "Esc", WindowsKey{Scan, 0x01}};
    result[0x2a] = {"Backspace", "Delete", WindowsKey{Scan, 0x0e}};
    result[0x2b] = {"Tab", "Tab", WindowsKey{Scan, 0x0f}};
    result[0x2c] = {"Space", "Space", WindowsKey{Scan, 0x39}};
    result[0x2d] = {"-", "-", WindowsKey{Scan, 0x0c}};
    result[0x2e] = {"=", "=", WindowsKey{Scan, 0x0d}};
    result[0x2f] = {"[", "[", WindowsKey{Scan, 0x1a}};
    result[0x30] = {"]", "]", WindowsKey{Scan, 0x1b}};
    result[0x31] = {"\\", "\\", WindowsKey{Scan, 0x2b}};
    result[0x32] = {"Non-US #", "Non-US #", WindowsKey{Scan, 0x2b}};
    result[0x33] = {";", ";", WindowsKey{Scan, 0x27}};
    result[0x34] = {"'", "'", WindowsKey{Scan, 0x28}};
    result[0x35] = {"`", "`", WindowsKey{Scan, 0x29}};
    result[0x36] = {",", ",", WindowsKey{Scan, 0x33}};
    result[0x37] = {".", ".", WindowsKey{Scan, 0x34}};
    result[0x38] = {"/", "/", WindowsKey{Scan, 0x35}};
    result[0x39] = {"Caps Lock", "Caps Lock", WindowsKey{Scan, 0x3a}};
    result[0x3a] = {"F1", "F1", WindowsKey{Scan, 0x3b}};
    result[0x3b] = {"F2", "F2", WindowsKey{Scan, 0x3c}};
    result[0x3c] = {"F3", "F3", WindowsKey{Scan, 0x3d}};
    result[0x3d] = {"F4", "F4", WindowsKey{Scan, 0x3e}};
    result[0x3e] = {"F5", "F5", WindowsKey{Scan, 0x3f}};
    result[0x3f] = {"F6", "F6", WindowsKey{Scan, 0x40}};
    result[0x40] = {"F7", "F7", WindowsKey{Scan, 0x41}};
    result[0x41] = {"F8", "F8", WindowsKey{Scan, 0x42}};
    result[0x42] = {"F9", "F9", WindowsKey{Scan, 0x43}};
    result[0x43] = {"F10", "F10", WindowsKey{Scan, 0x44}};
    result[0x44] = {"F11", "F11", WindowsKey{Scan, 0x57}};
    result[0x45] = {"F12", "F12", WindowsKey{Scan, 0x58}};
    result[0x46] = {"Print Screen", "Print Screen", WindowsKey{Extended, 0x37}};
    result[0x47] = {"Scroll Lock", "Scroll Lock", WindowsKey{Scan, 0x46}};
    result[0x48] = {"Pause", "Pause", WindowsKey{Virtual, 0x13}};
    result[0x49] = {"Insert", "Insert", WindowsKey{Extended, 0x52}};
    result[0x4a] = {"Home", "Home", WindowsKey{Extended, 0x47}};
    result[0x4b] = {"Page Up", "Page Up", WindowsKey{Extended, 0x49}};
    result[0x4c] = {"Delete", "Forward Delete", WindowsKey{Extended, 0x53}};
    result[0x4d] = {"End", "End", WindowsKey{Extended, 0x4f}};
    result[0x4e] = {"Page Down", "Page Down", WindowsKey{Extended, 0x51}};
    result[0x4f] = {"Right Arrow", "Right Arrow", WindowsKey{Extended, 0x4d}};
    result[0x50] = {"Left Arrow", "Left Arrow", WindowsKey{Extended, 0x4b}};
    result[0x51] = {"Down Arrow", "Down Arrow", WindowsKey{Extended, 0x50}};
    result[0x52] = {"Up Arrow", "Up Arrow", WindowsKey{Extended, 0x48}};
    result[0x53] = {"Num Lock", "Clear", WindowsKey{Extended, 0x45}};
    result[0x54] = {"Keypad /", "Keypad /", WindowsKey{Extended, 0x35}};
    result[0x55] = {"Keypad *", "Keypad *", WindowsKey{Scan, 0x37}};
    result[0x56] = {"Keypad -", "Keypad -", WindowsKey{Scan, 0x4a}};
    result[0x57] = {"Keypad +", "Keypad +", WindowsKey{Scan, 0x4e}};
    result[0x58] = {"Keypad Enter", "Keypad Enter", WindowsKey{Extended, 0x1c}};
    result[0x59] = {"Keypad 1", "Keypad 1", WindowsKey{Scan, 0x4f}};
    result[0x5a] = {"Keypad 2", "Keypad 2", WindowsKey{Scan, 0x50}};
    result[0x5b] = {"Keypad 3", "Keypad 3", WindowsKey{Scan, 0x51}};
    result[0x5c] = {"Keypad 4", "Keypad 4", WindowsKey{Scan, 0x4b}};
    result[0x5d] = {"Keypad 5", "Keypad 5", WindowsKey{Scan, 0x4c}};
    result[0x5e] = {"Keypad 6", "Keypad 6", WindowsKey{Scan, 0x4d}};
    result[0x5f] = {"Keypad 7", "Keypad 7", WindowsKey{Scan, 0x47}};
    result[0x60] = {"Keypad 8", "Keypad 8", WindowsKey{Scan, 0x48}};
    result[0x61] = {"Keypad 9", "Keypad 9", WindowsKey{Scan, 0x49}};
    result[0x62] = {"Keypad 0", "Keypad 0", WindowsKey{Scan, 0x52}};
    result[0x63] = {"Keypad .", "Keypad .", WindowsKey{Scan, 0x53}};
    result[0x64] = {"Non-US \\", "Non-US \\", WindowsKey{Scan, 0x56}};
    result[0x65] = {"Menu", "Menu", WindowsKey{Extended, 0x5d}};
    result[0x67] = {"Keypad =", "Keypad =", WindowsKey{Scan, 0x59}};
    result[0x68] = {"F13", "F13", WindowsKey{Scan, 0x64}};
    result[0x69] = {"F14", "F14", WindowsKey{Scan, 0x65}};
    result[0x6a] = {"F15", "F15", WindowsKey{Scan, 0x66}};
    result[0x6b] = {"F16", "F16", WindowsKey{Scan, 0x67}};
    result[0x6c] = {"F17", "F17", WindowsKey{Scan, 0x68}};
    result[0x6d] = {"F18", "F18", WindowsKey{Scan, 0x69}};
    result[0x6e] = {"F19", "F19", WindowsKey{Scan, 0x6a}};
    result[0x6f] = {"F20", "F20", WindowsKey{Scan, 0x6b}};
    result[0x70] = {"F21", "F21", WindowsKey{Scan, 0x6c}};
    result[0x71] = {"F22", "F22", WindowsKey{Scan, 0x6d}};
    result[0x72] = {"F23", "F23", WindowsKey{Scan, 0x6e}};
    result[0x73] = {"F24", "F24", WindowsKey{Scan, 0x76}};
    result[0x7f] = {"Mute", "Mute", WindowsKey{Virtual, 0xad}};
    result[0x80] = {"Volume Up", "Volume Up", WindowsKey{Virtual, 0xaf}};
    result[0x81] = {"Volume Down", "Volume Down", WindowsKey{Virtual, 0xae}};
    result[0x87] = {"", "", WindowsKey{Scan, 0x73}};
    result[0x88] = {"", "", WindowsKey{Scan, 0x70}};
    result[0x89] = {"", "", WindowsKey{Scan, 0x7d}};
    result[0x8a] = {"", "", WindowsKey{Scan, 0x79}};
    result[0x8b] = {"", "", WindowsKey{Scan, 0x7b}};
    result[0xe0] = {"Left Ctrl", "Left Control", WindowsKey{Scan, 0x1d}};
    result[0xe1] = {"Left Shift", "Left Shift", WindowsKey{Scan, 0x2a}};
    result[0xe2] = {"Left Alt", "Left Option", WindowsKey{Scan, 0x38}};
    result[0xe3] = {"Left Win", "Left Command", WindowsKey{Extended, 0x5b}};
    result[0xe4] = {"Right Ctrl", "Right Control", WindowsKey{Extended, 0x1d}};
    result[0xe5] = {"Right Shift", "Right Shift", WindowsKey{Scan, 0x36}};
    result[0xe6] = {"Right Alt", "Right Option", WindowsKey{Extended, 0x38}};
    result[0xe7] = {"Right Win", "Right Command", WindowsKey{Extended, 0x5c}};
    return result;
}();
} // namespace

std::optional<Usage> mac_usage(uint16_t code, bool iso) {
    // ISO keyboards exchange the positions of Grave and Section.
    if (iso && (code == 0x32 || code == 0x0a))
        code = code == 0x32 ? 0x0a : 0x32;
    if (code >= mac_codes.size() || !mac_codes[code])
        return {};
    return mac_codes[code];
}
std::optional<WindowsKey> windows_key(Usage key) {
    if (key >= descriptions.size())
        return {};
    return descriptions[key].injection;
}
std::optional<std::string_view> name(Usage key, Platform platform) {
    if (key >= descriptions.size())
        return {};
    auto &d = descriptions[key];
    auto text = platform == Platform::Mac ? d.mac : d.windows;
    if (text.empty())
        return {};
    return text;
}
Keys remap_targets() {
    Keys result;
    for (Usage key = 0; key < descriptions.size(); ++key)
        if (name(key, Platform::Windows))
            result.push_back(key);
    return result;
}
std::span<const Group> menu(Platform host) {
    static const Group mac[] = {
        {"System",
         {
             {"Force Quit (Cmd+Option+Esc)", {0xe3, 0xe2, 0x29}},
             {"Lock Screen (Ctrl+Cmd+Q)", {0xe0, 0xe3, 0x14}},
             {"Spotlight (Cmd+Space)", {0xe3, 0x2c}},
         }},
        {"Apps and windows",
         {
             {"Cmd+Tab", {0xe3, 0x2b}},
             {"Cmd+Q", {0xe3, 0x14}},
             {"Cmd+W", {0xe3, 0x1a}},
             {"Mission Control (Ctrl+Up)", {0xe0, 0x52}},
         }},
        {"Screenshots",
         {
             {"Cmd+Shift+3", {0xe3, 0xe1, 0x20}},
             {"Cmd+Shift+4", {0xe3, 0xe1, 0x21}},
             {"Cmd+Shift+5", {0xe3, 0xe1, 0x22}},
         }},
        {"Keys",
         {
             {"F1", {0x3a}},        {"F2", {0x3b}},  {"F3", {0x3c}},  {"F4", {0x3d}},  {"F5", {0x3e}},
             {"F6", {0x3f}},        {"F7", {0x40}},  {"F8", {0x41}},  {"F9", {0x42}},  {"F10", {0x43}},
             {"F11", {0x44}},       {"F12", {0x45}}, {"F13", {0x68}}, {"F14", {0x69}}, {"F15", {0x6a}},
             {"F16", {0x6b}},       {"F17", {0x6c}}, {"F18", {0x6d}}, {"F19", {0x6e}}, {"F20", {0x6f}},
             {"Caps Lock", {0x39}},
         }},
    };
    static const Group windows[] = {
        {"System",
         {
             {"Ctrl+Alt+Del", {}, true},
             {"Ctrl+Shift+Esc", {0xe0, 0xe1, 0x29}},
             {"Lock (Win+L)", {0xe3, 0x0f}},
         }},
        {"Apps and windows",
         {
             {"Alt+Tab", {0xe2, 0x2b}},
             {"Alt+F4", {0xe2, 0x3d}},
             {"Win", {0xe3}},
             {"Win+R", {0xe3, 0x15}},
             {"Win+D", {0xe3, 0x07}},
             {"Win+E", {0xe3, 0x08}},
             {"Win+Tab", {0xe3, 0x2b}},
         }},
        {"Screenshots",
         {
             {"Print Screen", {0x46}},
             {"Alt+Print Screen", {0xe2, 0x46}},
             {"Win+Shift+S", {0xe3, 0xe1, 0x16}},
         }},
        {"Keys",
         {
             {"F1", {0x3a}},        {"F2", {0x3b}},    {"F3", {0x3c}},          {"F4", {0x3d}},
             {"F5", {0x3e}},        {"F6", {0x3f}},    {"F7", {0x40}},          {"F8", {0x41}},
             {"F9", {0x42}},        {"F10", {0x43}},   {"F11", {0x44}},         {"F12", {0x45}},
             {"F13", {0x68}},       {"F14", {0x69}},   {"F15", {0x6a}},         {"F16", {0x6b}},
             {"F17", {0x6c}},       {"F18", {0x6d}},   {"F19", {0x6e}},         {"F20", {0x6f}},
             {"F21", {0x70}},       {"F22", {0x71}},   {"F23", {0x72}},         {"F24", {0x73}},
             {"Insert", {0x49}},    {"Pause", {0x48}}, {"Scroll Lock", {0x47}}, {"Num Lock", {0x53}},
             {"Caps Lock", {0x39}}, {"Menu", {0x65}},
         }},
    };
    if (host == Platform::Mac)
        return mac;
    return windows;
}
} // namespace arc::keys
