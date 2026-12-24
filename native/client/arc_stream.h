// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_client.h"
#include "arc_account.h"
#include "arc_sign_in.h"
#include "arc_keyboard.h"
#include "arc_feedback.h"
#include "arc_stream_events.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArcClientScreen {
    uint32_t width, height, scale_percent, refresh_mhz;
    int32_t x, y;
    uint32_t fullscreen_width, fullscreen_height, hdr_headroom_percent;
} ArcClientScreen;
typedef enum ArcColorFormat { ARC_420_8, ARC_444_8, ARC_420_10, ARC_444_10 } ArcColorFormat;
// Codec numbers match the video sink. Zero selects automatic preference.
typedef struct ArcDecoderFormat {
    uint32_t codec;
    ArcColorFormat format;
} ArcDecoderFormat;
typedef struct ArcStreamProfile {
    const char *device_name;
    uint32_t preferred_codec;
    ArcColorFormat color_format;
    uint32_t audio_channels;
    const ArcDecoderFormat *decoders;
    size_t decoder_count;
    const ArcClientScreen *screens;
    size_t screen_count;
    ArcKeyPlatform client_platform;
    // Null selects automatic paired sign-in with a mandatory pin. Otherwise
    // the callbacks are copied and the user chooses the sign-in method.
    const ArcSignInCallbacks *sign_in;
    // Wait for the UI to choose the first layout after the signed-in event.
    bool choose_displays;
} ArcStreamProfile;
// One authenticated session. Temporary transport loss can resume on the
// same handle. Start a new session after a local stop or a terminal error.
// Install the video sink with arc_client_set_video_sink before running.
// The profile is copied at creation, including both arrays.
// Pass null to omit state events. Otherwise supply all callbacks and
// keep the context alive through the return of the run call.
ArcStream *arc_stream_create(const ArcStreamProfile *profile, const ArcStreamCallbacks *events);
uint64_t arc_stream_id(const ArcStream *session);
ArcFeedbackStats arc_stream_feedback_stats(const ArcStream *session);

// A null direct fingerprint starts first-use comparison in interactive mode.
// Run once on a worker thread. All input strings must remain valid
// for the call. A null result means local cancellation. An error string
// remains valid until destroy. The sink has been detached on return.
const char *arc_stream_run_direct(ArcStream *session, const char *host, uint16_t port,
                                  const char *fingerprint, const char *key_path);
// Keep the account alive for the entire call. Its device key and network
// settings are shared. The confirmed host fingerprint remains mandatory.
const char *arc_stream_run_brokered(ArcStream *session, ArcAccount *account, const char *device_id,
                                    const char *bind_address, const char *fingerprint);
// The session retains these settings across reconnects. Both calls can
// precede run. An empty endpoint selects the host's default audio device.
typedef enum ArcBandwidthMode { ARC_RATE_AUTOMATIC, ARC_RATE_LIMITED, ARC_RATE_FIXED } ArcBandwidthMode;
typedef enum ArcQuality { ARC_BALANCED, ARC_SMOOTHNESS, ARC_SHARPNESS } ArcQuality;
bool arc_stream_video_settings(ArcStream *, ArcBandwidthMode mode, uint32_t kbps, ArcQuality quality,
                               uint32_t frame_rate);
bool arc_stream_audio_settings(ArcStream *, bool enabled, bool high_quality, const char *endpoint,
                               uint32_t sync_ms, bool low_latency);
// Select up to four distinct monitor indexes from the latest offer or
// layout. An empty selection asks for the primary monitor. Input and
// keyframes use the resulting display number, not the monitor index.
bool arc_stream_host_displays(ArcStream *, const uint32_t *indexes, size_t count);
typedef struct ArcVirtualSize {
    uint32_t width, height, refresh_mhz, scale_percent;
} ArcVirtualSize;
typedef struct ArcVirtualDisplay {
    ArcVirtualSize size;
    int32_t x, y;
} ArcVirtualDisplay;
// The first display is primary. A fit request resizes an existing single
// display. A resumed connection starts the latest layout at its full size.
bool arc_stream_virtual_displays(ArcStream *, const ArcVirtualDisplay *, size_t count,
                                 const ArcVirtualSize *anticipated, size_t anticipated_count,
                                 bool keep_after_disconnect, bool fit_running_modes);
// Pause one display while its window is hidden. Resume waits for a new keyframe.
bool arc_stream_video_paused(ArcStream *, uint32_t display, bool paused);
// Call after the user grants capture permission. Recording starts only
// when the session owns input and has negotiated a two-way Opus track.
void arc_stream_microphone(ArcStream *, bool enabled);
// Observation immediately suspends local input and persists over reconnects.
// Asking to control requires a fresh host grant.
void arc_stream_observe(ArcStream *, bool observing);
// The targets for the remaps are concatenated in declaration order.
// All profile fields are copied. The profile persists across reconnects.
bool arc_stream_keyboard(ArcStream *, ArcKeyboardSettings settings, const ArcKeyRemap *remaps, size_t count,
                         ArcKeyList targets);
typedef struct ArcPenSample {
    uint32_t display;
    uint16_t x, y, pressure, rotation;
    int8_t tilt_x, tilt_y;
    bool touching, barrel, inverted;
} ArcPenSample;
typedef struct ArcTouchContact {
    uint32_t display;
    uint16_t x, y;
    uint8_t id;
} ArcTouchContact;
// Connect slots 0 through 3 and store their current state even before sign-in.
// The session sends them only while the host supports controllers and has
// granted control. All pointed-to data is copied during the call.
bool arc_stream_gamepad_connected(ArcStream *, ArcGamepadInfo info);
bool arc_stream_gamepad_disconnected(ArcStream *, uint32_t index);
bool arc_stream_gamepad_input(ArcStream *, const ArcGamepadInput *input);
// Commands are accepted only while the host grants control and the
// session is streaming. Coordinates are normalized to 0...65535.
// False means the event was rejected. Reliable events can be retried.
bool arc_stream_key(ArcStream *, uint16_t usage, bool down);
bool arc_stream_combination(ArcStream *, ArcKeyList usages);
// Host console credentials are scoped to this connection's input grant.
bool arc_stream_console_sign_in(ArcStream *, const char *user, const char *password);
bool arc_stream_secure_attention(ArcStream *);
bool arc_stream_focus_caps_lock(ArcStream *, bool enabled);
bool arc_stream_text(ArcStream *, const uint32_t *scalars, size_t count);
bool arc_stream_move(ArcStream *, uint32_t display, int32_t dx, int32_t dy);
bool arc_stream_wheel(ArcStream *, uint32_t display, uint16_t axis, int32_t delta);
bool arc_stream_pen(ArcStream *, ArcPenSample sample);
bool arc_stream_pen_leave(ArcStream *, uint32_t display);
bool arc_stream_touch(ArcStream *, const ArcTouchContact *contacts, size_t count);
// Only owners can request logs. Each file arrives as one host_log event.
bool arc_stream_request_host_log(ArcStream *);
// Only the authenticated device's own pairing can be removed. Wait for
// ARC_ACCESS_REMOVED before updating the saved computer.
bool arc_stream_remove_my_access(ArcStream *);
// In shared view-only sessions pointer movement is presence. It never
// enters the host input channel. Leaving the video hides that pointer.
bool arc_stream_pointer_left(ArcStream *, uint32_t display);
bool arc_stream_pointer(ArcStream *, uint32_t display, uint16_t x, uint16_t y);
bool arc_stream_button(ArcStream *, uint32_t display, uint16_t x, uint16_t y, uint16_t number, bool down);
bool arc_stream_release_input(ArcStream *);
void arc_stream_request_keyframe(ArcStream *, uint32_t display);
// May be called from another thread or from the video callback.
void arc_stream_stop(ArcStream *session);
// Destroy after run returns and all callers have released the handle.
void arc_stream_destroy(ArcStream *session);

#ifdef __cplusplus
}
#endif
