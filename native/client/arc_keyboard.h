// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum ArcKeyPlatform { ARC_KEY_MAC, ARC_KEY_WINDOWS } ArcKeyPlatform;
typedef struct ArcKeyboardSettings {
    ArcKeyPlatform layout;
    bool convert_shortcuts, delay_modifiers;
} ArcKeyboardSettings;
typedef struct ArcKeyRemap {
    uint16_t source;
    size_t target_count;
} ArcKeyRemap;
typedef struct ArcKeyList {
    const uint16_t *keys;
    size_t count;
} ArcKeyList;
typedef struct ArcKeyMenuEntry {
    const char *title;
    ArcKeyList usages;
    bool secure_attention;
} ArcKeyMenuEntry;
typedef struct ArcKeyGroup {
    const char *title;
    size_t count;
} ArcKeyGroup;

// Key names, key lists and menu records borrow process-lifetime storage.
// Zero denotes an unmapped Mac key code. Unknown HID usages have no name.
uint16_t arc_mac_key_usage(uint16_t code, bool iso);
const char *arc_key_name(uint16_t usage, ArcKeyPlatform platform);
ArcKeyList arc_remap_targets(void);
ArcKeyboardSettings arc_keyboard_defaults(ArcKeyPlatform client, ArcKeyPlatform host);
size_t arc_key_group_count(ArcKeyPlatform host);
ArcKeyGroup arc_key_group(ArcKeyPlatform host, size_t index);
ArcKeyMenuEntry arc_key_entry(ArcKeyPlatform host, size_t group, size_t index);

#ifdef __cplusplus
}
#endif
