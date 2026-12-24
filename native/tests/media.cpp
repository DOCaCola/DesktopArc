// SPDX-License-Identifier: MPL-2.0
#include "media.hpp"
#include "session_wake.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <opus/opus.h>
#include <future>
#include <iostream>

using namespace arc::audio;
using arc::client::Media;
using namespace std::chrono_literals;
namespace {
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
void feedback() {
    arc::client::FeedbackDelivery writes;
    writes.record(0x81cd, false);
    writes.record(0x81ce, true);
    writes.record(0x8fcd, true);
    writes.record(0x8fcd, false);
    writes.record(0x80c9, false);
    auto stats = writes.snapshot();
    require(stats.repair_requests.rejected == 1 && !stats.repair_requests.accepted &&
                stats.keyframe_requests.accepted == 1 && !stats.keyframe_requests.rejected &&
                stats.transport_feedback.accepted == 1 && stats.transport_feedback.rejected == 1 &&
                !stats.reports.accepted && stats.reports.rejected == 1,
            "local RTCP admission");
}
void tones() {
    for (unsigned n : {6, 8}) {
        Encoder encoder(n, 448);
        Decoder decoder(encoder.layout());
        std::vector<float> input(n * sample_rate), energy(n);
        for (unsigned i = 0; i < sample_rate; i++)
            for (unsigned c = 0; c < n; c++) {
                double hz = c + 1 == n ? 60 : 200 + c * 150;
                input[i * n + c] = float(0.4 * std::sin(2 * std::numbers::pi * hz * i / sample_rate));
            }
        auto packets = encoder.push(input);
        require(packets.size() == 100, "tone duration");
        for (auto &packet : packets) {
            auto frame = decoder.decode(packet);
            require(frame.size() == frame_samples * n, "tone frame");
            for (size_t i = 0; i < frame.size(); i++)
                energy[i % n] += frame[i] * frame[i];
        }
        require(std::ranges::all_of(energy, [](float e) { return e > 100; }), "silent surround channel");
    }
    int error;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> plain(
        opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error), opus_encoder_destroy);
    require(!error, "plain encoder");
    Packet packet(1500);
    int length = opus_encode_float(plain.get(), std::vector<float>(960, 0.2f).data(), 480, packet.data(),
                                   packet.size());
    require(length > 0, "plain packet");
    packet.resize(length);
    Decoder stereo(Layout::stereo());
    require(stereo.decode(packet).size() == 960 && stereo.decode({}).size() == 960, "plain stereo loss");
    std::array<float, 2 * frame_samples> conceal{};
    require(stereo.decode_into({}, conceal).size() == conceal.size(), "in-place loss");
    try {
        stereo.decode_into({}, std::span(conceal).subspan(1));
        require(false, "short stereo buffer");
    } catch (const std::length_error &) {
    }
}
void audio() {
    require(stereo(std::array{1.f, 2.f}, 1) == std::vector<float>{1, 1, 2, 2}, "mono duplication");
    require(stereo(std::array{1.f, 2.f, 3.f}, 3) == std::vector<float>{1, 2}, "front pair");
    for (unsigned n : {2, 6, 8}) {
        Encoder encoder(n, host_kbps(n, false));
        Decoder decoder(encoder.layout());
        std::vector<float> input(n * frame_samples);
        for (size_t i = 0; i < input.size(); i++)
            input[i] = 0.5f * std::sin(0.06 * i / n);
        require(encoder.push(std::span(input).first(7)).empty(), "partial packet");
        auto packets = encoder.push(std::span(input).subspan(7));
        require(packets.size() == 1, "frame size");
        auto pcm = decoder.decode(packets[0]);
        require(pcm.size() == input.size() && *std::max_element(pcm.begin(), pcm.end()) > 0.1f, "decode");
        require(decoder.decode({}).size() == pcm.size(), "loss duration");
        encoder.bitrate(host_kbps(n, true));
        uint64_t id;
        {
            Media client(n);
            id = client.id();
            client.set_format(encoder.layout());
            client.set_playout(10, false);
            require(client.receive(true, packets[0]), "first packet");
            require(!arc_client_read_audio(id, pcm.data(), frame_samples, n) &&
                        std::ranges::all_of(pcm, [](float s) { return s == 0; }),
                    "prebuffer");
            require(client.receive(false, packets[0]), "loss concealment");
            for (int i = 0; i < 3; i++)
                require(arc_client_read_audio(id, pcm.data(), frame_samples, n) == frame_samples, "filled");
            require(arc_client_read_audio(id, pcm.data(), frame_samples, n) == 0, "empty");
        }
        std::ranges::fill(pcm, 1);
        require(!arc_client_read_audio(id, pcm.data(), frame_samples, n) &&
                    std::ranges::all_of(pcm, [](float s) { return s == 0; }),
                "closed");
    }
    bool rejected = false;
    try {
        Decoder bad({6, 4, 2, {0, 1}});
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "mapping length");
    Media stereo_client(2);
    require(!stereo_client.receive(true, std::array<uint8_t, 1>{0xff}), "invalid audio packet");
    auto sound = Encoder(2, 128).push(std::vector<float>(frame_samples * 2)).front();
    require(stereo_client.receive(true, sound), "decoder recovery");
    rejected = false;
    try {
        stereo_client.set_format(Encoder(6, 320).layout());
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "speaker layout");
}
void buffering() {
    Ring ring(4);
    std::array<float, 3> data{1, 2, 3}, out{};
    require(ring.write(data, true) == 3 && !ring.write(data, true) && ring.write(data, false) == 1,
            "capacity");
    require(ring.read(out) == 3 && data == out, "order");
    ring.write(data, true);
    require(ring.read(out) == 3 && out == std::array{1.f, 1.f, 2.f}, "wrap");
    Playout player(8);
    auto now = std::chrono::steady_clock::now();
    std::vector<float> samples(6 * 480 * 2);
    for (size_t i = 0; i < samples.size(); i++)
        samples[i] = float(i % 6 + 1);
    player.submit(samples, 6);
    std::array<float, 8> frame{};
    require(player.render(frame, now) == 1 && frame == std::array{1.f, 3.f, 2.f, 6.f, 0.f, 0.f, 4.f, 5.f},
            "speaker order");
    std::vector<float> output(8 * 480 * 2);
    require(player.render(output, now) == 959 && player.delay_ms() == 30, "underrun");
    player.configure(0, true);
    player.submit(samples, 6);
    require(!player.render(frame, now), "wait after underrun");
    player.submit(samples, 6);
    require(player.render(frame, now + 31s) == 1 && player.delay_ms() == 20, "relax");
    player.configure(1000, false);
    require(!player.render(frame, now + 32s), "sync grows");
    player.submit(std::vector<float>(48000 * 2, 1), 2);
    require(!player.render(frame, now + 32s), "full buffer drops whole packet");
    player.submit(std::vector<float>(48000 * 2 * 6 / 10, 1), 2);
    require(player.render(frame, now + 32s) == 1 && frame[0] == 1 && frame[1] == 1 && frame[2] == 0,
            "skip stale audio");
}
void microphone() {
    std::vector<float> in(10000, 0.2f);
    Media client(2);
    auto write = [&](size_t n) { return arc_client_write_microphone(client.id(), in.data(), n); };
    require(!write(10), "mic off");
    auto wake = std::make_shared<arc::SessionWake>();
    client.microphone(wake);
    require(write(479) == 479 && client.drain().empty(), "partial voice");
    require(!wake->wait(arc::Clock::now()), "incomplete frame must not wake");
    require(write(in.size()) == 9600 - 479, "mic capacity includes partial frame");
    require(wake->wait(arc::Clock::now()), "completed frame wakes session before sleep");
    require(!write(1) && !wake->wait(arc::Clock::now()), "full ring cannot signal new input");
    auto packets = client.drain();
    require(packets.size() == 20 && packets.back().capture_us == 190000, "voice time");
    Decoder decoder(Layout::mono());
    for (const auto &p : packets)
        require(decoder.decode(p.data).size() == 480, "voice decode");
    require(write(959) == 959 && wake->wait(arc::Clock::now()), "frame plus partial");
    auto next = client.drain();
    require(next.size() == 1 && next.front().capture_us == 200000, "leave trailing samples queued");
    client.microphone(nullptr);
    require(!write(100), "stop");
    auto resumed = std::make_shared<arc::SessionWake>();
    client.microphone(resumed);
    require(write(1) == 1 && client.drain().empty(), "discard on stop");
    auto worker = std::async(std::launch::async, [&] {
        require(resumed->wait(arc::Clock::now() + 2s), "capture did not wake new session");
        return client.drain();
    });
    require(write(479) == 479, "finish frame after reconnect");
    next = worker.get();
    require(next.size() == 1 && next.front().capture_us == 0 && !wake->wait(arc::Clock::now()),
            "fresh capture clock and wake target");
    client.interrupted();
    require(!write(480), "interruption stops capture");
}
struct Target {
    std::promise<void> entered, release;
    static void block(void *ctx, uint32_t, uint32_t, bool, uint64_t, const uint8_t *, size_t) {
        auto &self = *static_cast<Target *>(ctx);
        self.entered.set_value();
        self.release.get_future().wait();
    }
};
void video() {
    Media client(2);
    std::array<uint8_t, 1> bytes{7};
    auto frame = [&](unsigned display, bool key, unsigned codec = 1) {
        return client.video(display, codec, key, 123, bytes);
    };
    int calls = 0;
    arc_client_set_video_sink(
        client.id(),
        [](void *ctx, uint32_t, uint32_t, bool, uint64_t time, const uint8_t *data, size_t n) {
            if (time == 123 && n == 1 && *data == 7)
                ++*static_cast<int *>(ctx);
        },
        &calls);
    require(!frame(1, false) && frame(1, true) && frame(2, true), "start at key");
    client.loss(1);
    require(!frame(1, false) && frame(2, false) && frame(1, true) && !frame(2, false, 2) && calls == 4,
            "resync per display");
    Target target;
    arc_client_set_video_sink(client.id(), Target::block, &target);
    require(!frame(1, false), "replacement requires key");
    auto delivery = std::async(std::launch::async, [&] { return frame(1, true); });
    target.entered.get_future().wait();
    std::promise<void> removing;
    auto remove = std::async(std::launch::async, [&] {
        removing.set_value();
        arc_client_set_video_sink(client.id(), nullptr, nullptr);
    });
    removing.get_future().wait();
    bool blocked = remove.wait_for(20ms) == std::future_status::timeout;
    target.release.set_value();
    remove.get();
    require(delivery.get() && blocked && !frame(1, true), "detach barrier");
}
} // namespace
int main() try {
    feedback();
    tones();
    audio();
    buffering();
    microphone();
    video();
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
