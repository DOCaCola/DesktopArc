// SPDX-License-Identifier: MPL-2.0
#include "microphone.hpp"
#include "audio.hpp"
#include "wasapi.hpp"
#include <audioclient.h>
#include <cstring>

namespace arc::console {
namespace {
using namespace wasapi;
class WasapiCable final : public Cable {
    Apartment apartment;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> output;
    UINT32 frames;
    bool started = false;

  public:
    explicit WasapiCable(const std::string &id) {
        client = render_endpoint(id);
        WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, 1, audio::sample_rate,
                            audio::sample_rate * sizeof(float), sizeof(float), 32, 0};
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        constexpr REFERENCE_TIME duration = 1000000; // 100 ms in 100 ns units.
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, duration, 0, &format, nullptr),
              "initialize microphone renderer");
        check(client->GetBufferSize(&frames), "query microphone render buffer");
        check(client->GetService(IID_PPV_ARGS(&output)), "open microphone renderer");
    }
    size_t capacity() const override { return frames; }
    size_t queued() const override {
        UINT32 padding;
        check(client->GetCurrentPadding(&padding), "query microphone render padding");
        return padding;
    }
    void write(std::span<const float> mono) override {
        BYTE *buffer;
        auto count = UINT32(mono.size());
        check(output->GetBuffer(count, &buffer), "acquire microphone buffer");
        std::memcpy(buffer, mono.data(), mono.size_bytes());
        check(output->ReleaseBuffer(count, 0), "release microphone buffer");
    }
    void start() override {
        check(client->Start(), "start microphone playback");
        started = true;
    }
    ~WasapiCable() override {
        if (started)
            client->Stop();
    }
};
} // namespace

std::unique_ptr<Cable> open_cable(const std::string &endpoint) {
    return std::make_unique<WasapiCable>(endpoint);
}
} // namespace arc::console
