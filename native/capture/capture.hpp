// SPDX-License-Identifier: MPL-2.0
// The capture of one display. The pictures stay on the GPU.
#pragma once
#include "pointer.hpp"
#include <optional>
#include <stdexcept>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace arc::capture {
// The desktop switched or the display mode changed. Attach to the input
// desktop and open the display again.
struct AccessLost : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct NoOutput : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// Relative to the display, in pixels
struct PointerPosition {
    int32_t x, y;
    bool visible;
};
struct Captured {
    // The new picture, or null if the screen did not change. It stays valid
    // until the second one after it.
    ID3D11Texture2D *picture = nullptr;
    // In microseconds
    uint64_t time = 0;
    std::optional<PointerPosition> position{};
    std::optional<CursorImage> shape{};
};
class Capture {
  public:
    virtual ~Capture() = default;
    virtual ID3D11Device &device() const = 0;
    virtual ID3D11DeviceContext &context() const = 0;
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;
    // The pictures have linear light in 16-bit floats with the primaries of
    // BT.709. Otherwise they are BGRA.
    virtual bool hdr() const = 0;
    // Waits for a picture or a change of the pointer. Empty when the time is up.
    virtual std::optional<Captured> next_frame(uint32_t timeout_ms) = 0;
    // The driver of the GPU restarted. The pictures and the encoders on this
    // device are gone.
    virtual bool device_lost() const = 0;
};
} // namespace arc::capture
