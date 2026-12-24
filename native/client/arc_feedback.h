// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdint.h>

// Local RTCP write outcomes across all displays and connection attempts.
// A successful write makes no claim about reception by the peer.
typedef struct ArcFeedbackCount {
    uint64_t accepted, rejected;
} ArcFeedbackCount;
typedef struct ArcFeedbackStats {
    ArcFeedbackCount repair_requests, keyframe_requests, transport_feedback, reports;
} ArcFeedbackStats;
