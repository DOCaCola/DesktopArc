// SPDX-License-Identifier: MPL-2.0
#include "sound.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace arc::console {
namespace pb = desktoparc::v1;
CaptureLayout CaptureLayout::choose(uint32_t mix, unsigned maximum) {
    constexpr uint32_t stereo = 0x3, front_lfe = 0xf, rear = 0x30, side = 0x600;
    auto has = [mix](unsigned mask) { return (mix & mask) == mask; };
    if (maximum >= 8 && has(front_lfe | rear | side))
        return {front_lfe | rear | side, 8, {0, 2, 1, 6, 7, 4, 5, 3}};
    if (maximum >= 6 && (has(front_lfe | rear) || has(front_lfe | side)))
        return {front_lfe | (has(front_lfe | rear) ? rear : side), 6, {0, 2, 1, 4, 5, 3}};
    return {stereo, 2, {0, 1}};
}
void CaptureLayout::interleave(std::span<const float> input, std::span<float> output) const {
    if (input.size() != output.size() || input.size() % channels)
        throw std::invalid_argument("invalid loopback frame size");
    if (channels == 2) {
        std::ranges::copy(input, output.begin());
        return;
    }
    for (size_t offset = 0; offset < input.size(); offset += channels)
        for (unsigned i = 0; i < channels; ++i)
            output[offset + i] = input[offset + order[i]];
}
SoundEncoder::SoundEncoder(uint32_t mix, const pb::StartAudio &start, SoundOutput destination)
    : layout(CaptureLayout::choose(mix, start.max_channels())),
      encoder(layout.channels, audio::host_kbps(layout.channels, start.high_quality())),
      output(std::move(destination)) {
    packet.data.reserve(audio::packet_capacity);
    if (start.max_channels()) {
        auto &mapping = encoder.layout();
        pb::AudioFormat message;
        message.set_channels(mapping.channels);
        message.set_streams(mapping.streams);
        message.set_coupled_streams(mapping.coupled);
        message.set_mapping(mapping.mapping.data(), mapping.mapping.size());
        auto bytes = message.SerializeAsString();
        format = ipc::Frame{ipc::Kind::AudioFormat, 0, false, 0, 0, 0, 0, {bytes.begin(), bytes.end()}};
    }
}
bool SoundEncoder::write(const ipc::Frame &frame) {
    auto result = output.push(frame);
    if (result == ipc::WriteResult::TooLarge)
        throw std::length_error("audio record exceeds ring capacity");
    return result == ipc::WriteResult::Written;
}
size_t SoundEncoder::submit(std::span<const float> samples, uint64_t captured) {
    const auto count = layout.channels * audio::frame_samples;
    size_t sent = 0;
    while (!samples.empty()) {
        auto take = std::min(count - used, samples.size());
        layout.interleave(samples.first(take), std::span(pending).subspan(used, take));
        samples = samples.subspan(take);
        used += take;
        if (used != count)
            continue;
        used = 0;
        packet.data.resize(audio::packet_capacity);
        auto length = encoder.encode(std::span(pending).first(count), packet.data);
        packet.data.resize(length);
        if (format) {
            format->capture_us = format->encode_start_us = format->encode_end_us = captured;
            if (!write(*format))
                continue;
            format.reset();
        }
        packet.capture_us = packet.encode_start_us = captured;
        packet.encode_end_us = output.now_micros();
        sent += write(packet);
    }
    return sent;
}

HostSound::HostSound(CaptureSound capture, SoundOutput output, std::function<void(std::exception_ptr)> report)
    : capture(std::move(capture)), output(std::move(output)), report(std::move(report)) {}
void HostSound::endpoints(const pb::AudioEndpoints &devices) {
    std::lock_guard lock(mutex);
    available = devices;
    reconcile();
}
bool HostSound::dispatch(const pb::AgentCommand &command) {
    if (command.has_stop_audio()) {
        stop();
        return true;
    }
    if (!command.has_start_audio())
        return false;
    std::lock_guard lock(mutex);
    requested = command.start_audio();
    reconcile();
    return true;
}
void HostSound::stop() {
    std::lock_guard lock(mutex);
    requested.reset();
    reconcile();
}
void HostSound::reconcile() {
    std::optional<pb::StartAudio> next;
    if (requested) {
        for (auto &device : available.endpoints()) {
            auto &id = requested->endpoint_id();
            if (id.empty() ? device.is_default() : device.id() == id) {
                next = *requested;
                next->set_endpoint_id(device.id());
                break;
            }
        }
    }
    if (active && next && active->endpoint_id() == next->endpoint_id() &&
        active->max_channels() == next->max_channels() && active->high_quality() == next->high_quality())
        return;
    thread = {};
    active = std::move(next);
    if (!active)
        return;
    thread = std::jthread([this, settings = *active](std::stop_token stop) {
        std::mutex guard;
        std::condition_variable_any retry;
        std::unique_lock lock(guard);
        while (!stop.stop_requested()) {
            try {
                capture(stop, settings, output);
                return;
            } catch (const std::system_error &) {
                report(std::current_exception());
                retry.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
            } catch (const std::exception &) {
                report(std::current_exception());
                return;
            }
        }
    });
}
} // namespace arc::console
