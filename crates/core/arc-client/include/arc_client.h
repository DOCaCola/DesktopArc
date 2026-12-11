// SPDX-License-Identifier: MPL-2.0

// Video sink and sound output of the DesktopArc client core. The rest of the
// API comes from the UniFFI bindings.

#ifndef ARC_CLIENT_H
#define ARC_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Receives one access unit on the session's thread, in Annex B for H.264
// (codec 1) and HEVC (codec 2), and as one temporal unit of OBUs with their
// sizes for AV1 (codec 3). capture_us is the host's capture time in
// microseconds. data is valid only during the call. Frames of a display
// start with a keyframe, and after packet loss the next frame delivered is
// a keyframe again.
typedef void (*ArcVideoCallback)(void *context, uint32_t display, uint32_t codec, bool keyframe,
                                 uint64_t capture_us, const uint8_t *data, size_t len);

// Sets the video sink of the session with this ID (ClientSession.id()), or
// removes it when callback is NULL. After the call returns, the previous sink
// receives no more frames. The session removes its sink before it reports
// the closed state. The callback must not call this function.
void arc_client_set_video_sink(uint64_t session_id, ArcVideoCallback callback, void *context);

// Fills frames frames of out (channels * frames floats, interleaved, 48 kHz)
// with the session's host sound and the rest with silence, and returns the
// number of frames that carry sound. channels is the channel count of the
// session's ClientConfig.speakers, 2, 6, or 8, in the order front left,
// front right, center, LFE, rear left, rear right, side left, side right.
// Call it from the audio output's render
// callback. It takes no locks the session thread holds while decoding and
// allocates nothing. Sound starts after a playout delay of 20 to 80 ms that
// adapts to underruns. Unknown or ended sessions give silence.
size_t arc_client_read_audio(uint64_t session_id, float *out, size_t frames, size_t channels);

// Passes frames mono samples at 48 kHz from the client's microphone to the
// session with this ID and returns the number it took. Call it from the
// audio input's callback while on_microphone_sending reports true. It takes
// no locks the session thread holds while encoding and allocates nothing.
// The session buffers up to 200 ms and takes only what fits. Sessions that
// do not send the microphone take nothing.
size_t arc_client_write_microphone(uint64_t session_id, const float *samples, size_t frames);

#ifdef __cplusplus
}
#endif

#endif
