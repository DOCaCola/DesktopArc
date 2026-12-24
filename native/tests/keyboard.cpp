// SPDX-License-Identifier: MPL-2.0
#include "keymap.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <set>
#include <map>
#include <sstream>
#include <stdexcept>

namespace {
using namespace arc::keys;
void check(bool value, const char *stage) {
    if (!value)
        throw std::runtime_error(stage);
}
Platform platform(std::string s) {
    if (s == "Mac")
        return Platform::Mac;
    if (s == "Windows")
        return Platform::Windows;
    throw std::runtime_error("platform");
}
void tables() {
    auto keys = remap_targets();
    check(std::ranges::is_sorted(keys), "target order");
    std::set<WindowsKey> injected;
    std::set<Usage> mac[2];
    for (unsigned n = 0; n <= 65535; ++n) {
        Usage k = n;
        bool named = name(k, Platform::Windows).has_value();
        check(named == name(k, Platform::Mac).has_value(), "inconsistent targets");
        check(named == std::ranges::binary_search(keys, k), "missing target");
        if (auto v = windows_key(k); v && k != 0x32)
            check(injected.insert(*v).second, "duplicate scan code");
        for (bool iso : {false, true}) {
            if (auto v = mac_usage(k, iso)) {
                check(mac[iso].insert(*v).second, "duplicate Mac usage");
                // JIS keypad comma, Kana and Eisu lack a Windows entry in the reference table.
                bool jis = *v == 0x85 || *v == 0x90 || *v == 0x91;
                check(windows_key(*v).has_value() == !jis, "unexpected Windows mapping");
            }
        }
    }
    check(mac_usage(0x32, true) == 0x64 && mac_usage(0x32, false) == 0x35 && mac_usage(10, true) == 0x35,
          "ISO");
    check(name(0xe3, Platform::Mac) == "Left Command" && name(0xe3, Platform::Windows) == "Left Win",
          "labels");
    check(windows_key(0x48) == WindowsKey{WindowsKey::Kind::Virtual, 0x13}, "Pause");
    check(windows_key(0x58) == WindowsKey{WindowsKey::Kind::Extended, 0x1c}, "keypad enter");
    for (auto host : {Platform::Mac, Platform::Windows}) {
        unsigned attention = 0;
        check(menu(host).size() == 4, "menu groups");
        for (auto &group : menu(host))
            for (auto &entry : group.entries) {
                check(entry.secure_attention == entry.keys.empty(), "menu action");
                attention += entry.secure_attention;
                for (auto k : entry.keys)
                    check(name(k, host).has_value(), "unknown menu usage");
            }
        check(attention == unsigned(host == Platform::Windows), "attention menu");
    }
}
void known_keys() {
    using enum WindowsKey::Kind;
    using enum Platform;
    for (auto [code, usage] : std::map<int, int>{{0, 4},
                                                 {6, 29},
                                                 {0x12, 30},
                                                 {0x1d, 39},
                                                 {0x24, 40},
                                                 {0x35, 41},
                                                 {0x33, 42},
                                                 {0x75, 76},
                                                 {0x7a, 58},
                                                 {0x6f, 69},
                                                 {0x69, 104},
                                                 {0x47, 83},
                                                 {0x37, 227},
                                                 {0x3a, 226},
                                                 {0x3d, 230},
                                                 {0x6e, 101},
                                                 {0x4a, 127},
                                                 {10, 100}})
        check(mac_usage(code, false) == usage, "Mac HID");
    check(!mac_usage(0x3f, false) && windows_key(0x32) == windows_key(0x31), "Fn and non-US backslash");
    for (auto [usage, code] :
         std::map<int, int>{{4, 30}, {29, 44}, {30, 2}, {39, 11}, {58, 59}, {69, 88}, {104, 100}, {115, 118}})
        check(windows_key(usage) == WindowsKey{Scan, uint16_t(code)}, "set 1");
    for (auto [usage, code] : std::map<int, int>{{70, 55}, {83, 69}, {76, 83}, {230, 56}, {227, 91}})
        check(windows_key(usage) == WindowsKey{Extended, uint16_t(code)}, "extended key");
    for (auto [usage, label] : std::map<int, std::string_view>{{4, "A"},
                                                               {29, "Z"},
                                                               {30, "1"},
                                                               {39, "0"},
                                                               {69, "F12"},
                                                               {104, "F13"},
                                                               {115, "F24"},
                                                               {89, "Keypad 1"},
                                                               {98, "Keypad 0"},
                                                               {226, "Left Alt"},
                                                               {231, "Right Win"}})
        check(name(usage, Windows) == label, "Windows labels");
    for (auto [usage, label] : std::map<int, std::string_view>{
             {226, "Left Option"}, {231, "Right Command"}, {42, "Delete"}, {76, "Forward Delete"}})
        check(name(usage, Mac) == label, "Mac labels");
    auto keys = remap_targets();
    for (Usage k : {73, 70, 72, 71, 101, 104, 115, 98, 227, 231})
        check(std::ranges::binary_search(keys, k), "missing remap key");
    check(!std::ranges::binary_search(keys, 1), "invalid remap target");
    auto groups = menu(Windows);
    check(groups.front().entries.front().secure_attention && groups.back().entries.size() == 30,
          "menu order");
    for (unsigned i = 0; i < 24; i++)
        check(groups.back().entries.at(i).keys == Keys{Usage(i < 12 ? 58 + i : 104 + i - 12)}, "F1–F24");
}
void shortcuts() {
    using enum Platform;
    using enum Action::Kind;
    constexpr int cmd = 227, ctrl = 224, shift = 225, alt = 226, del = 76, back = 42, c = 6, v = 25, l = 15,
                  q = 20, f4 = 61, y = 28, z = 29, f = 9;
    constexpr int attention = 1000, click = 1001;
    auto defaults = Profile::defaults(Mac, Windows);
    auto windows = defaults;
    windows.layout = Windows;
    auto expect = [](const Profile &profile, std::initializer_list<int> in,
                     std::initializer_list<int> expected) {
        Keyboard k(Mac, Windows);
        k.configure(profile);
        std::vector<int> got;
        for (int op : in)
            for (auto a : op == click ? k.button_down() : k.key(std::abs(op), op > 0))
                got.push_back(a.kind == SecureAttention ? attention : a.kind == Down ? a.key : -a.key);
        check(std::ranges::equal(got, expected), "shortcut");
    };
    expect(defaults, {cmd, c, -c, v, -v, -cmd}, {ctrl, c, -c, v, -v, -ctrl});
    expect(defaults, {cmd, -cmd}, {cmd, -cmd});
    expect(defaults, {cmd, l, -l, -cmd}, {cmd, l, -l, -cmd});
    expect(defaults, {shift, cmd, z, -z, -cmd, -shift}, {shift, -shift, ctrl, y, -y, shift, -ctrl, -shift});
    expect(defaults, {cmd, q, -q, -cmd}, {alt, f4, -f4, -alt});
    expect(defaults, {ctrl, alt, back, -back}, {ctrl, alt, attention});
    for (auto d : {back, del})
        expect(windows, {ctrl, cmd, d, -d}, {ctrl, alt, attention});
    expect(windows, {ctrl, alt, del}, {ctrl, cmd, del});
    expect(defaults, {cmd, click, -cmd}, {ctrl, -ctrl});
    expect(windows, {cmd, c, -c, -cmd}, {alt, c, -c, -alt});
    Keyboard k(Mac, Windows);
    auto remap = defaults;
    remap.remaps = {{57, {ctrl}}};
    k.configure(remap);
    check(k.key(57, true) == Actions{{Down, ctrl}}, "remap");
    k.configure(defaults);
    check(k.key(57, false) == Actions{{Up, ctrl}}, "release after remap");
    Keyboard same(Windows, Windows);
    for (auto op : {cmd, c, -c, -cmd})
        check(same.key(std::abs(op), op > 0) == Actions{{op > 0 ? Down : Up, Usage(std::abs(op))}},
              "same platform");
    k.key(shift, true);
    k.key(ctrl, true);
    check(k.combination(Keys{cmd, shift, 22}) ==
              Actions{{Up, ctrl}, {Down, cmd}, {Down, 22}, {Up, 22}, {Up, cmd}, {Down, ctrl}},
          "held modifier");
    k.reset();
    k.key(cmd, true);
    check(k.combination(Keys{alt, 43}) == Actions{{Down, alt}, {Down, 43}, {Up, 43}, {Up, alt}} &&
              k.key(cmd, false) == Actions{{Down, cmd}, {Up, cmd}},
          "pending command");
    expect(defaults, {alt, f, -f, -alt}, {alt, f, -f, -alt});
    expect(defaults, {alt, -alt}, {alt, -alt});
    expect(defaults, {alt, click, -alt}, {alt, -alt});
    k.configure(windows);
    check(k.key(cmd, true).empty(), "deferred shortcut");
    k.reset();
    check(k.key(cmd, false).empty(), "focus loss");
    defaults.delay = false;
    k.configure(defaults);
    check(k.key(alt, true) == Actions{{Down, alt}} && k.key(alt, false) == Actions{{Up, alt}}, "no delay");
}
void replay(const char *path) {
    std::ifstream input(path);
    std::optional<Keyboard> keyboard;
    Profile initial{}, profile{};
    unsigned sessions = 0, events = 0;
    for (std::string line; std::getline(input, line);) {
        std::istringstream row(line);
        char tag;
        row >> tag;
        if (tag == 'T') {
            std::string from, to;
            int n;
            row >> from >> to >> n;
            auto client = platform(from), host = platform(to);
            keyboard.emplace(client, host);
            profile = initial = Profile::defaults(client, host);
            if (n == 1)
                profile.layout = host;
            if (n == 2)
                profile.delay = !profile.delay;
            if (n == 3)
                profile.convert = false;
            if (n == 4)
                profile.remaps = {{4, {0xe0, 6}}, {6, {0xe3}}, {25, {}}};
            keyboard->configure(profile);
            ++sessions;
            continue;
        }
        int op;
        check(tag == 'E' && bool(row >> op), "event");
        Actions result;
        constexpr Usage combination[] = {0xe0, 0xe1, 0x29};
        switch (op) {
        case 0:
            keyboard->reset();
            break;
        case 1001:
            result = keyboard->button_down();
            break;
        case 1002:
            result = keyboard->combination(combination);
            break;
        case 1003:
            keyboard->configure(initial);
            break;
        case 1004:
            keyboard->configure(profile);
            break;
        default:
            result = keyboard->key(std::abs(op), op > 0);
            break;
        }
        Actions expected;
        for (int action; row >> action;) {
            using enum Action::Kind;
            if (action == 1000)
                expected.push_back({SecureAttention, 0});
            else
                expected.push_back({action > 0 ? Down : Up, Usage(std::abs(action))});
        }
        if (result != expected)
            throw std::runtime_error("mismatch at event " + std::to_string(events));
        ++events;
    }
    check(events == 10000 && sessions == 20, "incomplete keyboard trace");
}
} // namespace
int main(int argc, char **argv) try {
    check(argc == 2, "keyboard trace path");
    tables();
    known_keys();
    shortcuts();
    replay(argv[1]);
    std::cout << "Keyboard tables and 10000 reference events passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
