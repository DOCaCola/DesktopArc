// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// One endpoint per process. Track order is H.264, HEVC, AV1, sound, microphone.
// All timestamps are CLOCK_MONOTONIC nanoseconds on the same machine.
struct arc_media_event {
    int64_t due;
    uint64_t capture_us;
    const uint8_t *data;
    uint32_t size, track, id;
};
int64_t arc_media_now(void);
int arc_media_open(const char *file, int host);
int64_t arc_media_start(int64_t origin);
int arc_media_next(struct arc_media_event *event);
void arc_media_submit(uint32_t track, uint32_t id);
int arc_media_receive(uint32_t track, uint64_t capture_us, const uint8_t *data, uint32_t size);
int arc_media_finish(const char *file);

#ifdef __cplusplus
}
#endif
