// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// The file competition uses one H.264 stream and a 42 s, 60 Hz scene.
void arc_sim_enqueue(uint32_t id, uint32_t phase, uint32_t timestamp);
int arc_sim_write_trace(void);
// Match the kernel rejection on this sender thread to one RTP attempt.
void arc_sim_begin_rtp(void);
int64_t arc_sim_rejected_at(void);

#ifdef __cplusplus
}
#endif
