// SPDX-License-Identifier: MPL-2.0
#include "sound.hpp"
#include "wasapi.hpp"
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <algorithm>
#include <cstring>

namespace arc::console {
namespace {
using namespace wasapi;
struct Signal {
    HANDLE value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Signal() {
        if (!value)
            throw std::system_error(GetLastError(), std::system_category(), "create loopback event");
    }
    ~Signal() { CloseHandle(value); }
};
uint32_t mix_mask(IAudioClient &client) {
    WAVEFORMATEX *mix;
    check(client.GetMixFormat(&mix), "query loopback mix format");
    auto mask = mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE
                    ? reinterpret_cast<WAVEFORMATEXTENSIBLE *>(mix)->dwChannelMask
                    : 0;
    CoTaskMemFree(mix);
    return mask;
}
WAVEFORMATEXTENSIBLE capture_format(const CaptureLayout &layout) {
    WAVEFORMATEXTENSIBLE format{};
    auto &wave = format.Format;
    wave.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wave.nChannels = WORD(layout.channels);
    wave.nSamplesPerSec = audio::sample_rate;
    wave.nBlockAlign = WORD(layout.channels * sizeof(float));
    wave.nAvgBytesPerSec = wave.nSamplesPerSec * wave.nBlockAlign;
    wave.wBitsPerSample = 32;
    wave.cbSize = sizeof(format) - sizeof(wave);
    format.Samples.wValidBitsPerSample = 32;
    format.dwChannelMask = layout.mask;
    format.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return format;
}
struct Running {
    IAudioClient &client;
    explicit Running(IAudioClient &device) : client(device) { check(client.Start(), "start loopback"); }
    ~Running() { client.Stop(); }
};
} // namespace

void capture_sound(std::stop_token stop, const desktoparc::v1::StartAudio &settings, SoundOutput output) {
    wasapi::Apartment apartment;
    Signal signal;
    auto client = wasapi::render_endpoint(settings.endpoint_id());
    SoundEncoder encoder(mix_mask(*client.Get()), settings, output);
    auto format = capture_format(encoder.capture_layout());
    constexpr DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    constexpr REFERENCE_TIME duration = 200000; // 20 ms in 100 ns units.
    wasapi::check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, duration, 0, &format.Format, nullptr),
                  "initialize loopback");
    wasapi::check(client->SetEventHandle(signal.value), "register loopback event");
    wasapi::ComPtr<IAudioCaptureClient> input;
    wasapi::check(client->GetService(IID_PPV_ARGS(&input)), "open loopback capture");
    UINT32 capacity;
    wasapi::check(client->GetBufferSize(&capacity), "query loopback capacity");
    std::vector<float> samples(size_t(capacity) * format.Format.nChannels);
    std::stop_callback wake(stop, [&] { SetEvent(signal.value); });
    Running running(*client.Get());
    while (!stop.stop_requested()) {
        if (WaitForSingleObject(signal.value, INFINITE) != WAIT_OBJECT_0)
            throw std::system_error(GetLastError(), std::system_category(), "wait for loopback samples");
        while (!stop.stop_requested()) {
            UINT32 frames;
            DWORD status;
            BYTE *data;
            auto result = input->GetBuffer(&data, &frames, &status, nullptr, nullptr);
            if (result == AUDCLNT_S_BUFFER_EMPTY)
                break;
            wasapi::check(result, "acquire loopback samples");
            auto captured = output.now_micros();
            auto chunk = std::span(samples).first(size_t(frames) * format.Format.nChannels);
            if (status & AUDCLNT_BUFFERFLAGS_SILENT)
                std::ranges::fill(chunk, 0.f);
            else
                std::memcpy(chunk.data(), data, chunk.size_bytes());
            wasapi::check(input->ReleaseBuffer(frames), "release loopback samples");
            encoder.submit(chunk, captured);
        }
    }
}
} // namespace arc::console
