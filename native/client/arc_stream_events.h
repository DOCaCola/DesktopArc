// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_gamepad.h"
#include "arc_sign_in.h"
#include "arc_sharing.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Event values and all nested strings and arrays are borrowed for the
// synchronous call. The same worker delivers the events in session order.
typedef enum ArcAccessRole { ARC_OWNER, ARC_CONTROLLER, ARC_VIEWER } ArcAccessRole;
typedef enum ArcVirtualAbsence {
    ARC_VIRTUAL_UNSPECIFIED,
    ARC_VIRTUAL_NOT_INSTALLED,
    ARC_VIRTUAL_TURNED_OFF,
    ARC_VIRTUAL_DRIVER_FAILED
} ArcVirtualAbsence;
typedef struct ArcHostMonitor {
    uint32_t index;
    const char *name;
    uint32_t width, height, refresh_mhz, scale_percent;
    int32_t x, y;
    bool primary, is_virtual;
} ArcHostMonitor;
typedef struct ArcLogin {
    const char *account;
    ArcAccessRole role;
    const ArcHostMonitor *monitors;
    size_t monitor_count;
    const char *const *adapters;
    size_t adapter_count;
    uint32_t max_virtual_displays, max_width, max_height, default_scale_percent;
    bool keeps_after_disconnect;
    ArcVirtualAbsence absence;
    bool pen_input, touch_input, gamepad_input, host_chooses_codec, console_sign_in;
    // A replacement inventory before the first layout keeps the same login.
    bool renewed_offer;
} ArcLogin;
typedef struct ArcStreamedDisplay {
    uint32_t display, monitor_index, codec, width, height, refresh_mhz;
    bool is_virtual;
    const char *encoder;
    bool chroma_444, ten_bit, hdr, resolution_set_by_app;
    const char *resolution_app_name;
} ArcStreamedDisplay;
typedef struct ArcLayout {
    const ArcStreamedDisplay *displays;
    size_t display_count;
    const ArcHostMonitor *monitors;
    size_t monitor_count;
    bool virtual_displays;
    const char *notice;
} ArcLayout;

typedef struct ArcAudioEndpoint {
    const char *id, *name;
    bool is_default;
} ArcAudioEndpoint;
typedef struct ArcMicrophoneCable {
    const char *render_name, *capture_name;
} ArcMicrophoneCable;

typedef struct ArcParticipant {
    uint32_t id;
    const char *name, *device_name;
    ArcAccessRole role;
    bool owns_input, is_you;
} ArcParticipant;
typedef struct ArcCursorShape {
    uint32_t width, height;
    int32_t hotspot_x, hotspot_y;
    uint32_t scale_percent;
    const uint8_t *argb, *mask;
    size_t mask_size;
} ArcCursorShape;
typedef struct ArcMediaRoute {
    const char *local_address, *remote_address, *protocol;
    bool relayed;
    // Empty when ICE cannot identify the selected server.
    const char *server, *relay_protocol;
} ArcMediaRoute;
typedef struct ArcStreamReport {
    uint32_t display;
    const char *encoder;
    uint32_t target_kbps, estimate_kbps, sent_kbps, encoded_frames, encode_p50_us, encode_p95_us;
    float received_fps;
    uint32_t received_kbps, keyframe_requests, arrival_p50_us, arrival_max_us, round_trip_us;
    float loss_fraction;
    const ArcMediaRoute *route;
} ArcStreamReport;
typedef enum ArcEndReason { ARC_IDLE_TIMEOUT, ARC_TIME_LIMIT } ArcEndReason;

typedef enum ArcSessionEnd {
    ARC_DISCONNECTED,
    ARC_ENDED_BY_HOST,
    ARC_HOST_BUSY,
    ARC_REPLACED,
    ARC_HOST_SHUTDOWN,
    ARC_HOST_UNREACHABLE,
    ARC_HOST_KEY_CHANGED,
    ARC_CONNECTION_LOST,
    ARC_CLIENT_OUTDATED,
    ARC_HOST_OUTDATED,
    ARC_HOST_RESTARTED,
    ARC_ACCESS_REMOVED,
    ARC_SESSION_IDLE_TIMEOUT,
    ARC_SESSION_TIME_LIMIT,
    ARC_SESSION_FAILED
} ArcSessionEnd;
typedef struct ArcStreamCallbacks {
    void *context;
    void (*connecting)(void *);
    void (*signed_in)(void *, const ArcLogin *);
    void (*streaming)(void *, const ArcLayout *);
    void (*audio_endpoints)(void *, const ArcAudioEndpoint *, size_t count, const ArcMicrophoneCable *);
    void (*input_ownership)(void *, bool granted);
    void (*lock_keys)(void *, bool caps_lock, bool num_lock, bool scroll_lock);
    void (*capture_hint)(void *, bool capture, bool cursor_confined, bool cursor_hidden,
                         bool fullscreen_window);
    void (*gamepad_status)(void *, uint32_t index, bool attached, ArcGamepadKind emulated,
                           const char *message);
    void (*gamepad_feedback)(void *, const ArcGamepadFeedback *feedback);
    void (*microphone_sending)(void *, bool sending);
    void (*microphone_unavailable)(void *, const char *reason);
    void (*reconnecting)(void *, uint32_t attempt, const char *reason);
    // Only ARC_HOST_KEY_CHANGED carries both keys. Compare before saving any replacement.
    void (*closed)(void *, ArcSessionEnd, const char *error, const ArcHostKey *pinned,
                   const ArcHostKey *presented);
    void (*sharing)(void *, const ArcSharingEvent *event);
    void (*participants)(void *, const ArcParticipant *, size_t count);
    void (*partner_pointer)(void *, uint32_t participant, uint32_t display, uint32_t x, uint32_t y,
                            bool visible);
    // A null shape selects a previously sent cursor by hash.
    void (*cursor)(void *, uint64_t hash, const ArcCursorShape *);
    void (*cursor_position)(void *, uint32_t display, uint32_t x, uint32_t y, bool visible);
    void (*host_log)(void *, const char *name, uint64_t size, const uint8_t *bytes, size_t count);
    void (*end_warning)(void *, ArcEndReason, uint32_t seconds_left, bool withdrawn);
    void (*statistics)(void *, const ArcStreamReport *);
    void (*interrupted)(void *, bool silent);
    // A command failed while the stream remains active.
    void (*host_error)(void *, const char *message);
    void (*console_result)(void *, bool signed_in, const char *message);
} ArcStreamCallbacks;
