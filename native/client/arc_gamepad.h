// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum ArcGamepadKind {
    ARC_GAMEPAD_GENERIC,
    ARC_GAMEPAD_XBOX,
    ARC_GAMEPAD_PLAYSTATION,
    ARC_GAMEPAD_NINTENDO
} ArcGamepadKind;
typedef struct ArcGamepadInfo {
    uint32_t index;
    ArcGamepadKind kind;
    const char *name;
    bool motion, touchpad, rumble, trigger_rumble, light;
} ArcGamepadInfo;
typedef struct ArcGamepadMotion {
    float gyro_x, gyro_y, gyro_z;
    float accel_x, accel_y, accel_z;
} ArcGamepadMotion;
typedef struct ArcGamepadTouch {
    uint8_t finger;
    uint16_t x, y;
} ArcGamepadTouch;
typedef struct ArcGamepadInput {
    uint32_t index, buttons;
    int16_t left_x, left_y, right_x, right_y;
    uint16_t left_trigger, right_trigger;
    bool has_motion;
    ArcGamepadMotion motion;
    const ArcGamepadTouch *touches;
    size_t touch_count;
} ArcGamepadInput;
typedef struct ArcGamepadFeedback {
    uint32_t index;
    uint16_t low_frequency, high_frequency, left_trigger, right_trigger;
    bool has_light;
    uint32_t light;
} ArcGamepadFeedback;
