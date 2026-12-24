// SPDX-License-Identifier: MPL-2.0
#include "keymap.hpp"
#include <algorithm>
#include <array>
#include <utility>
#include <ranges>

namespace arc::keys {
namespace {
using enum Action::Kind;
constexpr Usage ctrl = 0xe0, shift = 0xe1, alt = 0xe2, command = 0xe3;
constexpr Usage q = 0x14, y = 0x1c, z = 0x1d, backspace = 0x2a, forward_delete = 0x4c, f4 = 0x3d;
// C, X, V, A, Z, S, P, F, T.
constexpr Usage shortcuts[] = {0x06, 0x1b, 0x19, 0x04, z, 0x16, 0x13, 0x09, 0x17};
bool side(Usage key, Usage left) {
    return key == left || key == left + 4;
}
bool contains(std::span<const Usage> keys, Usage key) {
    return std::ranges::find(keys, key) != keys.end();
}
bool remove_pending(Keys &keys, Usage key) {
    auto it = std::ranges::find(keys, key);
    if (it == keys.end())
        return false;
    keys.erase(it);
    return true;
}
} // namespace

void Keyboard::configure(Profile updated) {
    profile = std::move(updated);
}
void Keyboard::reset() {
    held.clear();
    delayed.clear();
    commands.clear();
    used = control = false;
}
Keys Keyboard::host_held() const {
    Keys result;
    for (auto &h : held)
        for (auto key : h.sent)
            if (!contains(commands, key) && !contains(delayed, key))
                result.push_back(key);
    if (control)
        result.push_back(ctrl);
    return result;
}
void Keyboard::flush(Actions &out) {
    for (auto k : delayed)
        out.push_back({Down, k});
    delayed.clear();
}
void Keyboard::convert_control(Actions &out, bool active) {
    if (active)
        used = true;
    if (active != control) {
        out.push_back({active ? Down : Up, ctrl});
        control = active;
    }
}
Actions Keyboard::button_down() {
    Actions out;
    flush(out);
    if (!commands.empty())
        convert_control(out, true);
    return out;
}
Actions Keyboard::combination(std::span<const Usage> keys) const {
    Keys mods, lifted, pressed;
    for (auto key : host_held())
        if (modifier(key)) {
            mods.push_back(key);
            if (!contains(keys, key))
                lifted.push_back(key);
        }
    for (auto key : keys)
        if (!contains(mods, key))
            pressed.push_back(key);
    Actions out;
    for (auto k : lifted)
        out.push_back({Up, k});
    for (auto k : pressed)
        out.push_back({Down, k});
    for (auto k : pressed | std::views::reverse)
        out.push_back({Up, k});
    for (auto k : lifted)
        out.push_back({Down, k});
    return out;
}
Actions Keyboard::key(Usage physical, bool down) {
    if (!down)
        return release(physical);
    auto previous = std::ranges::find(held, physical, &Held::physical);
    if (previous != held.end()) {
        if (previous->sent.empty())
            return {};
        return {{Down, previous->sent.back()}};
    }
    Held current{physical, {}, {}};
    Actions out;
    auto remap = std::ranges::find(profile.remaps, physical, &Remap::from);
    if (remap == profile.remaps.end())
        press(physical, current, out);
    else
        for (auto k : remap->to)
            press(k, current, out);
    held.push_back(std::move(current));
    return out;
}
void Keyboard::press(Usage k, Held &entry, Actions &out) {
    // Option and Command exchange physical positions with Win and Alt.
    if (profile.layout != client && (side(k, alt) || side(k, command)))
        k ^= 1;
    bool mac_to_windows = client == Platform::Mac && host == Platform::Windows;
    bool converts = mac_to_windows && profile.convert && profile.layout == client;
    if (profile.delay && (side(k, alt) || (!converts && side(k, command)))) {
        delayed.push_back(k);
        entry.sent.push_back(k);
        return;
    }
    flush(out);
    if (mac_to_windows && (k == backspace || k == forward_delete)) {
        auto modifiers = host_held();
        auto has = [&](Usage left) {
            return std::ranges::any_of(modifiers, [&](auto v) { return side(v, left); });
        };
        if (has(ctrl) && has(alt)) {
            out.push_back({SecureAttention, 0});
            return;
        }
    }
    auto send = [&](Usage target) {
        out.push_back({Down, target});
        entry.sent.push_back(target);
    };
    if (converts && side(k, command)) {
        commands.push_back(k);
        entry.sent.push_back(k);
        return;
    }
    if (!converts || modifier(k) || (commands.empty() && !control)) {
        send(k);
        return;
    }
    if (k == z) {
        for (auto v : host_held())
            if (side(v, shift)) {
                out.push_back({Up, v});
                entry.lifted.push_back(v);
            }
        if (!entry.lifted.empty()) {
            convert_control(out, true);
            send(y);
            return;
        }
    }
    if (k == q) {
        convert_control(out, false);
        used = true;
        send(alt);
        send(f4);
    } else if (contains(shortcuts, k)) {
        convert_control(out, true);
        send(k);
    } else {
        convert_control(out, false);
        for (auto v : commands)
            out.push_back({Down, v});
        commands.clear();
        send(k);
    }
}
Actions Keyboard::release(Usage physical) {
    auto it = std::ranges::find(held, physical, &Held::physical);
    if (it == held.end())
        return {};
    Held entry = std::move(*it);
    held.erase(it);
    Actions out;
    auto tap = [&](Usage k) {
        out.push_back({Down, k});
        out.push_back({Up, k});
    };
    for (auto k : entry.sent | std::views::reverse) {
        if (remove_pending(commands, k)) {
            if (!used)
                tap(k);
            if (commands.empty()) {
                convert_control(out, false);
                used = false;
            }
        } else if (remove_pending(delayed, k))
            tap(k);
        else
            out.push_back({Up, k});
    }
    if (!entry.lifted.empty()) {
        auto remaining = host_held();
        for (auto k : entry.lifted)
            if (contains(remaining, k))
                out.push_back({Down, k});
    }
    return out;
}
} // namespace arc::keys
