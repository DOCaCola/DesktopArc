// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <opus/opus_multistream.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace arc::audio {
inline constexpr size_t sample_rate = 48000, frame_samples = 480;
inline constexpr size_t packet_capacity = 1500;
using Packet = std::vector<uint8_t>;
struct Layout {
    unsigned channels, streams, coupled;
    std::vector<uint8_t> mapping;
    static Layout stereo() { return {2, 1, 1, {0, 1}}; }
    static Layout mono() { return {1, 1, 0, {0}}; }
};
constexpr unsigned host_kbps(unsigned channels, bool high) {
    return (channels == 8 ? 448 : channels == 6 ? 320 : 128) + (high ? 128 : 0);
}
std::vector<float> stereo(std::span<const float> samples, unsigned channels);
std::array<int, 8> speaker_order(unsigned source, unsigned speakers);

class Encoder {
    std::unique_ptr<OpusMSEncoder, decltype(&opus_multistream_encoder_destroy)> codec{
        nullptr, opus_multistream_encoder_destroy};
    Layout layout_;
    std::vector<float> pending;

  public:
    // One channel selects the voice profile. Host sound uses 2, 6 or 8.
    Encoder(unsigned channels, unsigned kbps);
    const Layout &layout() const { return layout_; }
    void bitrate(unsigned kbps);
    // Encode exactly one complete frame into reusable packet storage.
    size_t encode(std::span<const float> samples, std::span<uint8_t> packet);
    std::vector<Packet> push(std::span<const float> input);
};
class InvalidPacket : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};
class Decoder {
    std::unique_ptr<OpusMSDecoder, decltype(&opus_multistream_decoder_destroy)> codec{
        nullptr, opus_multistream_decoder_destroy};
    unsigned count;

  public:
    static constexpr size_t max_frame_samples = sample_rate * 120 / 1000;
    explicit Decoder(const Layout &layout);
    unsigned channels() const { return count; }
    std::span<float> decode_into(std::span<const uint8_t> packet, std::span<float> output);
    std::vector<float> decode(std::span<const uint8_t> packet);
};

// Each ring has exactly one producer and one consumer. A producer publishes
// complete interleaved frames. The consumer owns all skipping and underruns.
class Ring {
    std::vector<float> samples;
    alignas(64) std::atomic_uint64_t produced{};
    alignas(64) std::atomic_uint64_t consumed{};

  public:
    explicit Ring(size_t capacity);
    size_t available() const;
    size_t write(std::span<const float> input, bool whole);
    size_t read(std::span<float> output);
    void discard(size_t count);
};
class Playout {
    using Clock = std::chrono::steady_clock;
    Ring ring;
    std::vector<float> mapped;
    unsigned speakers, delay = 20, sync = 0;
    bool low = false, playing = false;
    Clock::time_point steady = Clock::now();

  public:
    explicit Playout(unsigned channels);
    unsigned channels() const { return speakers; }
    void configure(unsigned sync_ms, bool low_latency);
    void reset();
    unsigned delay_ms() const { return delay; }
    bool submit(std::span<const float> input, unsigned source_channels);
    size_t render(std::span<float> output, Clock::time_point now);
};
} // namespace arc::audio
