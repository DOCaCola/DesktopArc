// SPDX-License-Identifier: MPL-2.0
#pragma once

namespace arc::encode {
enum class FrameKind {
    // Rate control picks the quality.
    Regular,
    // Starts a stream or repairs it after a loss.
    Keyframe,
    // The unchanged screen again with more bits, so text turns sharp
    Refinement
};
} // namespace arc::encode
