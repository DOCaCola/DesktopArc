// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace arc::keys {
using Usage = uint16_t;
using Keys = std::vector<Usage>;
enum class Platform { Mac, Windows };
enum class LockKey : Usage { CapsLock = 0x39, NumLock = 0x53, ScrollLock = 0x47 };
constexpr bool modifier(Usage key) {
    return key >= 0xe0 && key <= 0xe7;
}
struct WindowsKey {
    enum class Kind { Scan, Extended, Virtual };
    Kind kind;
    uint16_t code;
    auto operator<=>(const WindowsKey &) const = default;
};
std::optional<Usage> mac_usage(uint16_t code, bool iso);
std::optional<WindowsKey> windows_key(Usage key);
std::optional<std::string_view> name(Usage key, Platform platform);
Keys remap_targets();
struct MenuEntry {
    std::string_view title;
    Keys keys;
    bool secure_attention = false;
};
struct Group {
    std::string_view title;
    std::vector<MenuEntry> entries;
};
std::span<const Group> menu(Platform host);

struct Remap {
    Usage from;
    Keys to;
};
struct Profile {
    Platform layout;
    bool convert, delay;
    std::vector<Remap> remaps;
    static Profile defaults(Platform client, Platform host) {
        return {client, client != host, client == Platform::Mac, {}};
    }
};
struct Action {
    enum class Kind { Down, Up, SecureAttention };
    Kind kind;
    Usage key;
    bool operator==(const Action &) const = default;
};
using Actions = std::vector<Action>;

class Keyboard {
    struct Held {
        Usage physical;
        Keys sent, lifted;
    };
    Platform client, host;
    Profile profile;
    std::vector<Held> held;
    Keys commands, delayed;
    bool control = false, used = false;
    Keys host_held() const;
    void flush(Actions &out);
    void convert_control(Actions &out, bool active);
    void press(Usage key, Held &entry, Actions &out);
    Actions release(Usage physical);

  public:
    Keyboard(Platform client, Platform host)
        : client(client), host(host), profile(Profile::defaults(client, host)) {}
    void configure(Profile updated);
    // Reset after the host releases the session's held input.
    void reset();
    Actions key(Usage physical, bool down);
    Actions button_down();
    Actions combination(std::span<const Usage> keys) const;
};
} // namespace arc::keys
