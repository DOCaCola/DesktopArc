// SPDX-License-Identifier: MPL-2.0
// Video encoders of a Windows host. They take pictures of the capture device
// and deliver access units in Annex B format.
#pragma once
#include "desktoparc.pb.h"
#include "frame_kind.hpp"
#include <functional>
#include <memory>
#include <span>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace arc::encode {
struct Settings {
    // Of the captured pictures
    uint32_t width, height;
    uint32_t frame_rate, bitrate_kbps;
    // 8 or 10
    uint32_t bit_depth;
    desktoparc::v1::ChromaFormat chroma;
    // The pictures are linear light in 16-bit floats, from a display in HDR
    // mode, and the video has PQ and BT.2020. Otherwise the pictures are BGRA
    // and the video has BT.709.
    bool hdr;
    // A video leaves out an odd last row or column, because one color value
    // covers two by two pixels. 4:4:4 does the same, so a display keeps its
    // size in every format.
    uint32_t coded_width() const { return width & ~1u; }
    uint32_t coded_height() const { return height & ~1u; }
};
// Keyframes come on request. This only limits how long the video stays broken
// after a lost request.
inline constexpr uint32_t group_seconds = 600;
// Hardware encoders at a constant bitrate ignore the quality of a single
// picture. A refinement gets more bits, and its size follows the speed of the
// network.
inline constexpr uint32_t refinement_factor = 16;

struct Encoded {
    // Valid during the call
    std::span<const uint8_t> data;
    bool keyframe;
    // In microseconds
    uint64_t captured, started, finished;
};
// An encoder can call both on another thread.
struct Sink {
    std::function<void(const Encoded &)> output;
    // The encoder can take the next picture, or it failed.
    std::function<void()> ready;
};
class Encoder {
  public:
    virtual ~Encoder() = default;
    // False while it works on a picture. Throws if it failed.
    virtual bool ready() = 0;
    // Call these only when it is ready.
    virtual void encode(ID3D11Texture2D &picture, uint64_t captured, FrameKind kind) = 0;
    virtual void set_bitrate(uint32_t kbps) = 0;
};
struct Candidate {
    desktoparc::v1::CodecCapability capability;
    std::function<std::unique_ptr<Encoder>(ID3D11Device &, ID3D11DeviceContext &, const Settings &, Sink)> open;
};
} // namespace arc::encode
