// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "agent.hpp"
#include "encode_thread.hpp"
#include "yuv444.hpp"
#include <algorithm>
#include <utility>

namespace arc::encode {
// The driver entry points are used by sessions on several display threads.
class Driver {
    HMODULE library;
  public:
    explicit Driver(const wchar_t *path, DWORD search = LOAD_LIBRARY_SEARCH_SYSTEM32)
        : library(LoadLibraryExW(path, nullptr, search)) {
        if (!library)
            throw std::system_error(GetLastError(), std::system_category(), "load video driver");
    }
    Driver(const Driver &) = delete;
    ~Driver() { FreeLibrary(library); }
    template<class T> T get(const char *name) const {
        auto symbol = GetProcAddress(library, name);
        if (!symbol)
            throw std::system_error(GetLastError(), std::system_category(), name);
        return reinterpret_cast<T>(symbol);
    }
};
template<class F> struct OnExit {
    F action;
    ~OnExit() { action(); }
};

struct AccessUnit {
    std::span<const uint8_t> data;
    bool keyframe;
};
// Convert on the capture thread while it owns the picture. Keep one
// converted image in flight until the driver and the sink have finished.
template<class Backend> class HardwareEncoder final : public Encoder {
    Backend backend;
    Sink sink;
    uint32_t kbps;
    EncodeThread thread;

  public:
    HardwareEncoder(ID3D11Device &device, ID3D11DeviceContext &context, const Settings &settings, Sink receiver)
        : backend(device, context, settings), sink(std::move(receiver)), kbps(settings.bitrate_kbps),
          thread(sink.ready) {}
    bool ready() override { return thread.ready(); }
    void set_bitrate(uint32_t value) override {
        backend.rate(value);
        kbps = value;
    }
    void encode(ID3D11Texture2D &picture, uint64_t captured, FrameKind kind) override {
        const auto started = ipc::now_micros();
        auto input = &backend.convert(picture);
        thread.start([this, input, captured, started, kind] {
            if (kind == FrameKind::Refinement)
                backend.rate(uint64_t(kbps) * refinement_factor);
            backend.compress(*input, captured, kind, [&](AccessUnit unit) {
                sink.output({unit.data, unit.keyframe, captured, started, ipc::now_micros()});
            });
            if (kind == FrameKind::Refinement)
                backend.rate(kbps);
        });
    }
};
template<class Backend> Candidate hevc444(std::string name, unsigned depth) {
    desktoparc::v1::CodecCapability cap;
    cap.set_codec(desktoparc::v1::CODEC_HEVC);
    cap.set_chroma(desktoparc::v1::CHROMA_FORMAT_444);
    cap.set_bit_depth(depth);
    cap.set_name(std::move(name));
    return {cap, [](auto &device, auto &context, const Settings &settings, Sink sink) {
        share_context(context);
        return std::make_unique<HardwareEncoder<Backend>>(device, context, settings, std::move(sink));
    }};
}
inline ComPtr<IDXGIAdapter> adapter_of(ID3D11Device &device) {
    ComPtr<IDXGIDevice> graphics;
    check(device.QueryInterface(IID_PPV_ARGS(&graphics)), "query the capture device");
    ComPtr<IDXGIAdapter> adapter;
    check(graphics->GetAdapter(&adapter), "find the capture GPU");
    return adapter;
}
} // namespace arc::encode
