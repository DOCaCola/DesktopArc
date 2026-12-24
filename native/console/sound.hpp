// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "audio.hpp"
#include "desktoparc.pb.h"
#include "ring.hpp"
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>

namespace arc::console {
// WASAPI masks use ascending bit order for interleaved speakers.
struct CaptureLayout {
    uint32_t mask;
    unsigned channels;
    std::array<unsigned, 8> order;
    static CaptureLayout choose(uint32_t mix, unsigned maximum);
    void interleave(std::span<const float> input, std::span<float> output) const;
};
struct SoundOutput {
    std::function<ipc::WriteResult(const ipc::Frame &)> push;
    std::function<uint64_t()> now_micros;
};
class SoundEncoder {
    CaptureLayout layout;
    audio::Encoder encoder;
    SoundOutput output;
    std::optional<ipc::Frame> format;
    ipc::Frame packet{ipc::Kind::Audio, 0, false, 0, 0, 0, 0, {}};
    std::array<float, 8 * audio::frame_samples> pending;
    size_t used = 0;
    bool write(const ipc::Frame &);

  public:
    SoundEncoder(uint32_t mix, const desktoparc::v1::StartAudio &, SoundOutput);
    const CaptureLayout &capture_layout() const { return layout; }
    // Chunks are whole interleaved frames in WASAPI speaker order.
    size_t submit(std::span<const float> samples, uint64_t captured);
};

using CaptureSound = std::function<void(std::stop_token, const desktoparc::v1::StartAudio &, SoundOutput)>;
#ifdef _WIN32
void capture_sound(std::stop_token, const desktoparc::v1::StartAudio &, SoundOutput);
#endif

// The device monitor and command reader can update the selection concurrently.
// The output writer serializes ring access with video producers.
class HostSound {
    CaptureSound capture;
    SoundOutput output;
    std::function<void(std::exception_ptr)> report;
    std::mutex mutex;
    desktoparc::v1::AudioEndpoints available;
    std::optional<desktoparc::v1::StartAudio> requested, active;
    std::jthread thread;
    void reconcile();

  public:
    HostSound(CaptureSound, SoundOutput, std::function<void(std::exception_ptr)>);
    void endpoints(const desktoparc::v1::AudioEndpoints &);
    bool dispatch(const desktoparc::v1::AgentCommand &);
    void stop();
};
} // namespace arc::console
