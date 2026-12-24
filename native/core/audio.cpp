// SPDX-License-Identifier: MPL-2.0
#include "audio.hpp"
#include <algorithm>
#include <climits>
#include <stdexcept>

namespace arc::audio {
namespace {
void check(int result) {
    if (result < 0)
        throw std::runtime_error(opus_strerror(result));
}
bool host_layout(unsigned channels) {
    return channels == 2 || channels == 6 || channels == 8;
}
} // namespace
std::vector<float> stereo(std::span<const float> input, unsigned channels) {
    if (!channels)
        throw std::invalid_argument("source channels");
    std::vector<float> out;
    out.reserve(2 * (input.size() / channels));
    for (size_t i = 0; i + channels <= input.size(); i += channels) {
        out.push_back(input[i]);
        out.push_back(input[i + (channels > 1)]);
    }
    return out;
}
std::array<int, 8> speaker_order(unsigned source, unsigned speakers) {
    if (source == 2 && host_layout(speakers))
        return {0, 1, -1, -1, -1, -1, -1, -1};
    if (source == 6 && speakers == 6)
        return {0, 2, 1, 5, 3, 4, -1, -1};
    if (source == 6 && speakers == 8)
        return {0, 2, 1, 5, -1, -1, 3, 4};
    if (source == 8 && speakers == 8)
        return {0, 2, 1, 7, 5, 6, 3, 4};
    throw std::invalid_argument("incompatible speaker layouts");
}
Encoder::Encoder(unsigned channels, unsigned kbps) {
    if (channels != 1 && !host_layout(channels))
        throw std::invalid_argument("encoder layout");
    int error = 0, streams = 0, coupled = 0;
    layout_.channels = channels;
    layout_.mapping.resize(channels);
    codec.reset(opus_multistream_surround_encoder_create(
        sample_rate, channels, 1, &streams, &coupled, layout_.mapping.data(),
        channels == 1 ? OPUS_APPLICATION_VOIP : OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error));
    check(error);
    layout_.streams = streams;
    layout_.coupled = coupled;
    bitrate(kbps);
    if (channels == 1) {
        check(opus_multistream_encoder_ctl(codec.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)));
        check(opus_multistream_encoder_ctl(codec.get(), OPUS_SET_INBAND_FEC(1)));
        check(opus_multistream_encoder_ctl(codec.get(), OPUS_SET_PACKET_LOSS_PERC(10)));
    }
    pending.reserve(frame_samples * channels);
}
void Encoder::bitrate(unsigned kbps) {
    if (kbps > INT_MAX / 1000)
        throw std::invalid_argument("Opus bitrate");
    check(opus_multistream_encoder_ctl(codec.get(), OPUS_SET_BITRATE(int(kbps * 1000))));
}
size_t Encoder::encode(std::span<const float> samples, std::span<uint8_t> packet) {
    if (samples.size() != frame_samples * layout_.channels || packet.size() > INT_MAX)
        throw std::invalid_argument("Opus frame size");
    int count = opus_multistream_encode_float(codec.get(), samples.data(), frame_samples, packet.data(),
                                              int(packet.size()));
    check(count);
    return size_t(count);
}
std::vector<Packet> Encoder::push(std::span<const float> input) {
    std::vector<Packet> packets;
    size_t frame = frame_samples * layout_.channels;
    while (!input.empty()) {
        auto take = std::min(input.size(), frame - pending.size());
        pending.insert(pending.end(), input.begin(), input.begin() + take);
        input = input.subspan(take);
        if (pending.size() == frame) {
            Packet packet(packet_capacity);
            packet.resize(encode(pending, packet));
            pending.clear();
            packets.push_back(std::move(packet));
        }
    }
    return packets;
}
Decoder::Decoder(const Layout &layout) : count(layout.channels) {
    if ((count != 1 && !host_layout(count)) || layout.mapping.size() != count || layout.streams > count ||
        layout.coupled > layout.streams)
        throw std::invalid_argument("decoder layout");
    int error;
    codec.reset(opus_multistream_decoder_create(sample_rate, count, layout.streams, layout.coupled,
                                                layout.mapping.data(), &error));
    check(error);
}
std::span<float> Decoder::decode_into(std::span<const uint8_t> packet, std::span<float> output) {
    if (packet.size() > INT_MAX)
        throw std::length_error("Opus packet");
    // Empty packets request concealment of exactly one missing frame.
    auto frames = packet.empty() ? frame_samples : max_frame_samples;
    if (output.size() < count * frames)
        throw std::length_error("Opus output");
    int decoded = opus_multistream_decode_float(codec.get(), packet.empty() ? nullptr : packet.data(),
                                                int(packet.size()), output.data(), int(frames), 0);
    if (decoded == OPUS_INVALID_PACKET)
        throw InvalidPacket(opus_strerror(decoded));
    check(decoded);
    return output.first(decoded * count);
}
std::vector<float> Decoder::decode(std::span<const uint8_t> packet) {
    std::vector<float> samples(count * (packet.empty() ? frame_samples : max_frame_samples));
    samples.resize(decode_into(packet, samples).size());
    return samples;
}
Ring::Ring(size_t capacity) : samples(capacity) {
    if (!capacity)
        throw std::invalid_argument("ring capacity");
}
size_t Ring::available() const {
    return produced.load(std::memory_order_acquire) - consumed.load(std::memory_order_relaxed);
}
size_t Ring::write(std::span<const float> input, bool whole) {
    auto start = produced.load(std::memory_order_relaxed);
    auto free = samples.size() - (start - consumed.load(std::memory_order_acquire));
    if (whole && free < input.size())
        return 0;
    size_t count = std::min<size_t>(input.size(), free);
    size_t pos = start % samples.size(), first = std::min(count, samples.size() - pos);
    std::copy_n(input.begin(), first, samples.begin() + pos);
    std::copy_n(input.begin() + first, count - first, samples.begin());
    produced.store(start + count, std::memory_order_release);
    return count;
}
size_t Ring::read(std::span<float> out) {
    size_t count = std::min(available(), out.size());
    size_t pos = consumed.load(std::memory_order_relaxed) % samples.size();
    size_t first = std::min(count, samples.size() - pos);
    std::copy_n(samples.begin() + pos, first, out.begin());
    std::copy_n(samples.begin(), count - first, out.begin() + first);
    discard(count);
    return count;
}
void Ring::discard(size_t count) {
    consumed.store(consumed.load(std::memory_order_relaxed) + std::min(count, available()),
                   std::memory_order_release);
}
Playout::Playout(unsigned channels)
    : ring(sample_rate * (host_layout(channels) ? channels : 0)), speakers(channels) {
    mapped.reserve(Decoder::max_frame_samples * speakers);
}
void Playout::reset() {
    ring.discard(ring.available());
    playing = false;
    delay = low ? 10 : 20;
    steady = Clock::now();
}
void Playout::configure(unsigned sync_ms, bool low_latency) {
    sync_ms = std::min(sync_ms, 500u);
    if (sync_ms > sync)
        playing = false;
    sync = sync_ms;
    low = low_latency;
    delay = std::clamp(delay, low ? 10u : 20u, low ? 40u : 80u);
}
bool Playout::submit(std::span<const float> input, unsigned channels) {
    if (!channels || input.size() % channels)
        throw std::invalid_argument("partial playout frame");
    if (channels == 2 && speakers == 2)
        return ring.write(input, true) == input.size();
    auto order = speaker_order(channels, speakers);
    mapped.clear();
    for (size_t pos = 0; pos + channels <= input.size(); pos += channels)
        for (unsigned n = 0; n < speakers; n++)
            mapped.push_back(order[n] < 0 ? 0 : input[pos + order[n]]);
    return ring.write(mapped, true) == mapped.size();
}
size_t Playout::render(std::span<float> out, Clock::time_point now) {
    auto target = (delay + sync) * 48 * speakers;
    auto ready = ring.available();
    if (!playing && ready < target) {
        std::ranges::fill(out, 0);
        return 0;
    }
    playing = true;
    auto limit = target + (low ? 20 : 40) * 48 * speakers;
    if (ready > limit)
        ring.discard(ready - limit);
    auto count = ring.read(out);
    std::fill(out.begin() + count, out.end(), 0);
    if (count < out.size()) {
        playing = false;
        delay = std::min(delay + 10, low ? 40u : 80u);
        steady = now;
    } else if (delay > (low ? 10u : 20u) && now - steady >= std::chrono::seconds(30)) {
        delay -= 10;
        steady = now;
    }
    return count / speakers;
}
} // namespace arc::audio
