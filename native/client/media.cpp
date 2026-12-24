// SPDX-License-Identifier: MPL-2.0
#include "media.hpp"
#include "session_wake.hpp"
#include <algorithm>
#include <map>
#include <mutex>

namespace arc::client {
struct Media::Sink {
    std::mutex mutex;
    ArcVideoCallback callback{};
    void *context{};
    bool closed = false;
    std::map<uint32_t, uint32_t> ready;
};
struct Media::Microphone {
    explicit Microphone(std::shared_ptr<SessionWake> target) : wake(std::move(target)) {}
    std::shared_ptr<SessionWake> wake;
    audio::Ring samples{audio::sample_rate / 5};
    audio::Encoder encoder{1, 32};
    uint64_t capture_us = 0;
};
struct Media::Registry {
    std::mutex mutex;
    std::map<uint64_t, Media *> sessions;
    uint64_t next = 1;
};
Media::Registry Media::registry;

Media::Media(unsigned channels)
    : playout(channels), decoded(channels * audio::Decoder::max_frame_samples), sink(std::make_shared<Sink>()) {
    std::lock_guard lock(registry.mutex);
    session_id = registry.next++;
    registry.sessions.emplace(session_id, this);
}
Media::~Media() {
    {
        std::lock_guard lock(registry.mutex);
        registry.sessions.erase(session_id);
    }
    std::lock_guard lock(sink->mutex);
    sink->closed = true;
    sink->callback = nullptr;
}
void Media::loss(uint32_t display) {
    std::lock_guard lock(sink->mutex);
    sink->ready.erase(display);
}
bool Media::video(uint32_t display, uint32_t codec, bool keyframe, uint64_t capture_us,
                  std::span<const uint8_t> bytes) {
    std::lock_guard lock(sink->mutex);
    if (!sink->callback)
        return false;
    auto &active = sink->ready[display];
    if (keyframe)
        active = codec;
    if (active != codec || !active) {
        active = 0;
        return false;
    }
    sink->callback(sink->context, display, codec, keyframe, capture_us, bytes.data(), bytes.size());
    return true;
}
void Media::interrupted() {
    {
        std::lock_guard lock(sink->mutex);
        sink->ready.clear();
    }
    {
        std::lock_guard lock(registry.mutex);
        playout.reset();
        mic.reset();
    }
    decoder = audio::Decoder(audio::Layout::stereo());
}
void Media::set_format(const audio::Layout &layout) {
    audio::speaker_order(layout.channels, playout.channels());
    decoder = audio::Decoder(layout);
}
void Media::set_playout(unsigned sync_ms, bool low_latency) {
    std::lock_guard lock(registry.mutex);
    playout.configure(sync_ms, low_latency);
}
bool Media::receive(bool contiguous, std::span<const uint8_t> packet) {
    bool delivered = true;
    if (!contiguous)
        delivered = playout.submit(decoder.decode_into({}, decoded), decoder.channels());
    try {
        return playout.submit(decoder.decode_into(packet, decoded), decoder.channels()) && delivered;
    } catch (const audio::InvalidPacket &) {
        // RTP and reliable layout changes can arrive in either order. The
        // next packet can still decode without interrupting video or input.
        return false;
    }
}
void Media::microphone(std::shared_ptr<SessionWake> target) {
    auto next = target ? std::make_unique<Microphone>(std::move(target)) : nullptr;
    std::lock_guard lock(registry.mutex);
    mic.swap(next);
}
std::vector<AudioPacket> Media::drain() {
    std::vector<AudioPacket> out;
    if (!mic)
        return out;
    // Keep partial frames in the ring so the producer can tell when a
    // complete Opus frame is ready, even across unrelated session wakes.
    const auto frames = mic->samples.available() / audio::frame_samples;
    if (!frames)
        return out;
    std::vector<float> input(frames * audio::frame_samples);
    mic->samples.read(input);
    for (auto &packet : mic->encoder.push(input)) {
        out.push_back({mic->capture_us, std::move(packet)});
        mic->capture_us += 1000000 * audio::frame_samples / audio::sample_rate;
    }
    return out;
}
} // namespace arc::client

using arc::client::Media;
extern "C" void arc_client_set_video_sink(uint64_t id, ArcVideoCallback callback, void *context) {
    std::shared_ptr<Media::Sink> sink;
    {
        std::lock_guard lock(Media::registry.mutex);
        auto it = Media::registry.sessions.find(id);
        if (it == Media::registry.sessions.end())
            return;
        sink = it->second->sink;
    }
    // Never block audio while a video callback finishes.
    std::lock_guard lock(sink->mutex);
    if (sink->closed)
        return;
    sink->callback = callback;
    sink->context = context;
    sink->ready.clear();
}
extern "C" size_t arc_client_read_audio(uint64_t id, float *out, size_t frames, size_t channels) {
    if (!frames || !channels || frames > SIZE_MAX / channels)
        return 0;
    std::span<float> output(out, frames * channels);
    std::lock_guard lock(Media::registry.mutex);
    auto it = Media::registry.sessions.find(id);
    if (it != Media::registry.sessions.end() && it->second->playout.channels() == channels)
        return it->second->playout.render(output, std::chrono::steady_clock::now());
    std::ranges::fill(output, 0);
    return 0;
}
extern "C" size_t arc_client_write_microphone(uint64_t id, const float *input, size_t frames) {
    std::shared_ptr<arc::SessionWake> wake;
    size_t written;
    {
        std::lock_guard lock(Media::registry.mutex);
        auto it = Media::registry.sessions.find(id);
        if (it == Media::registry.sessions.end() || !it->second->mic)
            return 0;
        auto &mic = *it->second->mic;
        written = mic.samples.write({input, frames}, false);
        if (written && mic.samples.available() >= arc::audio::frame_samples)
            wake = mic.wake;
    }
    if (wake)
        wake->notify();
    return written;
}
