// SPDX-License-Identifier: MPL-2.0
#include "console_audio.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <stdexcept>
#include <system_error>

namespace {
using namespace arc::console;
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;
using arc::ipc::Frame;
using arc::ipc::Kind;
using arc::ipc::WriteResult;
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("host sound contract");
}
void wait(const auto &fn) {
    auto deadline = std::chrono::steady_clock::now() + 4s;
    while (!fn()) {
        require(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}
void ordering() {
    require(CaptureLayout::choose(0x63f, 0).mask == 3);
    require(CaptureLayout::choose(0x63f, 2).mask == 3);
    require(CaptureLayout::choose(0x63f, 6).mask == 0x3f);
    require(CaptureLayout::choose(0x60f, 8).mask == 0x60f);
    require(CaptureLayout::choose(0x63d, 8).mask == 3);
    for (unsigned channels : {2, 6, 8}) {
        auto layout = CaptureLayout::choose(0x63f, channels);
        require(layout.channels == channels);
        std::array<float, 8> indices{0, 1, 2, 3, 4, 5, 6, 7}, vorbis{};
        layout.interleave(std::span(indices).first(channels), std::span(vorbis).first(channels));
        auto inverse = arc::audio::speaker_order(channels, channels);
        for (unsigned speaker = 0; speaker < channels; ++speaker)
            require(vorbis[inverse[speaker]] == indices[speaker]);
    }
}
void stream(unsigned channels, bool quality) {
    pb::StartAudio start;
    start.set_high_quality(quality);
    start.set_max_channels(channels);
    std::vector<Frame> delivered;
    uint64_t time = 0;
    bool full = true;
    const uint8_t *storage = nullptr;
    SoundEncoder encoder(0x63f, start, {[&](const Frame &f) {
        if (f.kind == Kind::Audio) {
            if (!storage)
                storage = f.data.data();
            require(f.data.data() == storage);
        }
        if (full)
            return WriteResult::Full;
        delivered.push_back(f);
        return WriteResult::Written;
    }, [&] { return time + 3; }});
    unsigned count = channels ? channels : 2;
    std::vector<float> silence(count * arc::audio::frame_samples * 2);
    auto chunk = std::span(silence).first(silence.size() / 2);
    require(!encoder.submit(chunk, time = 10));
    require(delivered.empty());
    full = false;
    require(!encoder.submit(chunk.first(count * 239), time = 20));
    require(encoder.submit(chunk.subspan(count * 239), time = 30) == 1);
    require(encoder.submit(silence, time = 40) == 2);
    require(delivered.size() == (channels ? 4 : 3));
    auto layout = arc::audio::Layout::stereo();
    if (channels) {
        const auto &f = delivered.front();
        pb::AudioFormat format;
        require(f.kind == Kind::AudioFormat && f.capture_us == 30 && f.encode_end_us == 30 &&
                format.ParseFromArray(f.data.data(), int(f.data.size())) && format.channels() == channels);
        layout = {format.channels(), format.streams(), format.coupled_streams(),
                  {format.mapping().begin(), format.mapping().end()}};
    }
    arc::audio::Decoder decoder(layout);
    for (size_t i = channels ? 1 : 0; i < delivered.size(); ++i) {
        const auto &f = delivered[i];
        require(f.kind == Kind::Audio && f.capture_us == f.encode_start_us && f.encode_end_us == f.capture_us + 3);
        require(decoder.decode(f.data).size() == count * arc::audio::frame_samples);
    }
}
void routes() {
    std::atomic_uint opens{}, closes{}, errors{};
    std::atomic_bool second{};
    HostSound sound([&](std::stop_token stop, const pb::StartAudio &settings, SoundOutput) {
        require(opens == closes);
        second = settings.endpoint_id() == "second";
        ++opens;
        std::mutex mutex;
        std::unique_lock lock(mutex);
        std::condition_variable_any cv;
        cv.wait(lock, stop, [] { return false; });
        ++closes;
    }, {}, [&](std::exception_ptr) { ++errors; });
    pb::AgentCommand command;
    require(!sound.dispatch(command));
    auto request = command.mutable_start_audio();
    request->set_max_channels(8);
    require(sound.dispatch(command));
    pb::AudioEndpoints list;
    list.mutable_microphone_cable()->set_render_id("cable");
    list.add_endpoints()->set_id("first");
    list.add_endpoints()->set_id("second");
    sound.endpoints(list);
    list.mutable_endpoints(0)->set_is_default(true);
    sound.endpoints(list);
    wait([&] { return opens == 1; });
    require(!second);
    require(sound.dispatch(command));
    list.mutable_endpoints(0)->set_is_default(false);
    list.mutable_endpoints(1)->set_is_default(true);
    sound.endpoints(list);
    wait([&] { return opens == 2; });
    require(second && closes == 1);
    request->set_endpoint_id("first");
    require(sound.dispatch(command));
    wait([&] { return opens == 3; });
    require(!second && closes == 2);
    auto removed = list;
    removed.mutable_endpoints()->DeleteSubrange(0, 1);
    sound.endpoints(removed);
    require(opens == 3 && closes == 3);
    sound.endpoints(list);
    wait([&] { return opens == 4; });
    request->set_endpoint_id("cable");
    require(sound.dispatch(command));
    require(closes == 4 && opens == 4);
    request->set_endpoint_id("second");
    require(sound.dispatch(command));
    wait([&] { return opens == 5; });
    command.set_stop_audio(true);
    require(sound.dispatch(command));
    require(errors == 0 && opens == closes);
}
} // namespace

int main() try {
    ordering();
    for (unsigned channels : {0, 2, 6, 8})
        for (bool high : {false, true})
            stream(channels, high);
    routes();
#ifdef _WIN32
    // A request without an advertised endpoint must not open the default device.
    ConsoleAudio sound({}, audio_devices, open_cable, capture_sound, {}, [](pb::AgentEvent) {},
                       [](std::exception_ptr) { std::terminate(); });
    pb::AgentCommand command;
    command.mutable_start_audio()->set_endpoint_id("missing");
    require(sound.dispatch(command));
#endif
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
