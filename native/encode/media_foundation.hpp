// SPDX-License-Identifier: MPL-2.0
// Hardware encoders of the GPU drivers for 4:2:0 video, through Media
// Foundation. They take NV12 for 8 bits and P010 for 10 bits.
#pragma once
#include "encoder.hpp"
#include <windows.h>

namespace arc::encode {
// Media Foundation runs while this exists. Create it before the first encoder.
struct MediaFoundation {
    MediaFoundation();
    ~MediaFoundation();
    MediaFoundation(const MediaFoundation &) = delete;
    MediaFoundation &operator=(const MediaFoundation &) = delete;
};
// In the order of preference, with AV1 first, then HEVC, then H.264
std::vector<Candidate> media_foundation_encoders(LUID adapter);
} // namespace arc::encode
