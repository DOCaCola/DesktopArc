// SPDX-License-Identifier: MPL-2.0
#include "arc_keyboard.h"
#include "keymap.hpp"

namespace {
using namespace arc::keys;
Platform platform(ArcKeyPlatform value) {
    return value == ARC_KEY_MAC ? Platform::Mac : Platform::Windows;
}
ArcKeyList list(const Keys &keys) {
    return {keys.data(), keys.size()};
}
} // namespace

uint16_t arc_mac_key_usage(uint16_t code, bool iso) {
    return arc::keys::mac_usage(code, iso).value_or(0);
}
const char *arc_key_name(uint16_t usage, ArcKeyPlatform host) {
    auto key = arc::keys::name(usage, platform(host));
    return key ? key->data() : nullptr;
}
ArcKeyList arc_remap_targets() {
    static const auto keys = arc::keys::remap_targets();
    return list(keys);
}
ArcKeyboardSettings arc_keyboard_defaults(ArcKeyPlatform client, ArcKeyPlatform host) {
    auto settings = arc::keys::Profile::defaults(platform(client), platform(host));
    return {settings.layout == arc::keys::Platform::Mac ? ARC_KEY_MAC : ARC_KEY_WINDOWS, settings.convert,
            settings.delay};
}
size_t arc_key_group_count(ArcKeyPlatform host) {
    return arc::keys::menu(platform(host)).size();
}
ArcKeyGroup arc_key_group(ArcKeyPlatform host, size_t index) {
    auto &group = arc::keys::menu(platform(host))[index];
    return {group.title.data(), group.entries.size()};
}
ArcKeyMenuEntry arc_key_entry(ArcKeyPlatform host, size_t group, size_t index) {
    auto &entry = arc::keys::menu(platform(host))[group].entries[index];
    return {entry.title.data(), list(entry.keys), entry.secure_attention};
}
