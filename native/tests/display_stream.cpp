// SPDX-License-Identifier: MPL-2.0
#include "display_stream.hpp"
#include "diagnostic.hpp"
#include <algorithm>
#include <deque>
#include <iostream>
#include <string>

// The stream only passes these on.
struct ID3D11Device {};
struct ID3D11DeviceContext {};
struct ID3D11Texture2D {
    int number;
};

namespace {
using namespace arc;
using namespace std::chrono_literals;
using console::DisplayStream;
using encode::FrameKind;
namespace pb = desktoparc::v1;
using Clock = std::chrono::steady_clock;

void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
struct Job {
    std::string encoder;
    int picture;
    FrameKind kind;
    uint64_t captured;
    uint32_t bitrate;
    Clock::time_point time;
};
struct Open {
    std::string encoder;
    encode::Settings settings;
};
// A computer with one display and two encoders. The test draws on the display
// and finishes the pictures in the encoder.
struct Computer {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<ID3D11Texture2D> pictures;
    std::optional<capture::PointerPosition> position;
    std::optional<capture::CursorImage> shape;
    uint32_t width = 1920, height = 1080, refresh = 60'000, scale = 150;
    bool access_lost = false, missing = false, device_lost = false;
    int displays_opened = 0;

    std::string broken;
    std::vector<Open> encoders;
    std::deque<Job> jobs;
    encode::Sink sink;
    uint32_t bitrate = 0;
    std::optional<Job> encoding;

    std::deque<pb::AgentEvent> events;
    std::deque<ipc::Frame> video;
    ipc::WriteResult ring = ipc::WriteResult::Written;

    template <class Change> auto update(Change change) {
        std::lock_guard lock(mutex);
        changed.notify_all();
        return change();
    }
    template <class Condition> void wait(Condition condition, const char *message) {
        std::unique_lock lock(mutex);
        require(changed.wait_for(lock, 5s, condition), message);
    }
    static uint64_t now() {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
    }
    void draw() {
        update([&] { pictures.push_back({int(pictures.size()) + 1}); });
    }
    Job next_job() {
        wait([&] { return !jobs.empty(); }, "a picture for the encoder");
        return update([&] {
            auto job = jobs.front();
            jobs.pop_front();
            return job;
        });
    }
    bool idle(Clock::duration time) {
        std::unique_lock lock(mutex);
        return !changed.wait_for(lock, time, [&] { return !jobs.empty(); });
    }
    // The encoder is done with its picture.
    void finish() {
        const uint8_t data[]{1, 2, 3};
        encode::Encoded result{data, false, 0, 0, 0};
        encode::Sink receiver;
        update([&] {
            result.keyframe = encoding->kind == FrameKind::Keyframe;
            result.captured = encoding->captured;
            result.started = 1000;
            result.finished = 5000;
            receiver = sink;
        });
        receiver.output(result);
        update([&] { encoding.reset(); });
        receiver.ready();
    }
    pb::AgentEvent next_event(pb::AgentEvent::BodyCase kind) {
        auto matches = [&](auto &event) { return event.body_case() == kind; };
        wait([&] { return std::ranges::any_of(events, matches); }, "an event");
        return update([&] {
            const auto found = std::ranges::find_if(events, matches);
            auto event = *found;
            events.erase(found);
            return event;
        });
    }
    ipc::Frame next_video() {
        wait([&] { return !video.empty(); }, "video");
        return update([&] {
            auto frame = video.front();
            video.pop_front();
            return frame;
        });
    }
    std::unique_ptr<DisplayStream> stream(pb::EncoderSettings settings = usual());
    static pb::EncoderSettings usual() {
        pb::EncoderSettings settings;
        settings.set_codec(pb::CODEC_HEVC);
        settings.set_chroma(pb::CHROMA_FORMAT_420);
        settings.set_bit_depth(8);
        settings.set_bitrate_kbps(20'000);
        settings.set_quality(pb::QUALITY_PREFERENCE_SMOOTHNESS);
        return settings;
    }
};
class Display : public capture::Capture {
    Computer &computer;
    size_t shown = 0;
    static inline ID3D11Device gpu;
    static inline ID3D11DeviceContext commands;

  public:
    explicit Display(Computer &computer) : computer(computer) {}
    ID3D11Device &device() const override { return gpu; }
    ID3D11DeviceContext &context() const override { return commands; }
    uint32_t width() const override { return computer.width; }
    uint32_t height() const override { return computer.height; }
    bool hdr() const override { return false; }
    bool device_lost() const override { return computer.device_lost; }
    std::optional<capture::Captured> next_frame(uint32_t timeout_ms) override {
        std::unique_lock lock(computer.mutex);
        if (!computer.changed.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
                return computer.access_lost || computer.position || computer.shape ||
                       computer.pictures.size() > shown;
            }))
            return {};
        if (std::exchange(computer.access_lost, false))
            throw capture::AccessLost("the desktop switched");
        capture::Captured captured{.time = Computer::now()};
        if (computer.pictures.size() > shown) {
            shown = computer.pictures.size();
            captured.picture = &computer.pictures.back();
        }
        captured.position = std::exchange(computer.position, {});
        captured.shape = std::exchange(computer.shape, {});
        return captured;
    }
};
class TestEncoder : public encode::Encoder {
    Computer &computer;
    const std::string name;

  public:
    TestEncoder(Computer &computer, std::string name) : computer(computer), name(std::move(name)) {}
    bool ready() override {
        std::lock_guard lock(computer.mutex);
        if (computer.broken == name)
            throw std::runtime_error("the encoder failed");
        return !computer.encoding;
    }
    void encode(ID3D11Texture2D &picture, uint64_t captured, FrameKind kind) override {
        computer.update([&] {
            computer.encoding = Job{name, picture.number, kind, captured, computer.bitrate, Clock::now()};
            computer.jobs.push_back(*computer.encoding);
        });
    }
    void set_bitrate(uint32_t kbps) override {
        computer.update([&] { computer.bitrate = kbps; });
    }
};
struct TestScreens : console::Screens {
    Computer &computer;
    explicit TestScreens(Computer &computer) : computer(computer) {}
    Opened open(const std::string &device, bool hdr) override {
        require(device == "\\\\.\\DISPLAY1" && !hdr, "the display to open");
        return computer.update([&] {
            if (computer.missing)
                throw capture::NoOutput("no such display");
            ++computer.displays_opened;
            if (std::exchange(computer.device_lost, false))
                computer.broken.clear();
            return Opened{std::make_unique<Display>(computer), computer.refresh, computer.scale};
        });
    }
    std::vector<encode::Candidate> encoders(const capture::Capture &) override {
        std::vector<encode::Candidate> result;
        auto add = [&](pb::Codec codec, const char *name) {
            pb::CodecCapability capability;
            capability.set_codec(codec);
            capability.set_chroma(pb::CHROMA_FORMAT_420);
            capability.set_bit_depth(8);
            capability.set_name(name);
            result.push_back({capability, [this, name](auto &, auto &, auto &settings, encode::Sink sink) {
                                  computer.update([&] {
                                      computer.encoders.push_back({name, settings});
                                      computer.sink = std::move(sink);
                                      computer.bitrate = settings.bitrate_kbps;
                                      computer.encoding.reset();
                                  });
                                  return std::make_unique<TestEncoder>(computer, name);
                              }});
        };
        add(pb::CODEC_AV1, "another codec");
        add(pb::CODEC_HEVC, "first");
        add(pb::CODEC_HEVC, "second");
        return result;
    }
};
std::unique_ptr<DisplayStream> Computer::stream(pb::EncoderSettings settings) {
    pb::StreamTarget target;
    target.set_display(3);
    target.set_device_name("\\\\.\\DISPLAY1");
    return std::make_unique<DisplayStream>(
        42, target, settings, [this] { return std::make_unique<TestScreens>(*this); },
        console::StreamSink{[this](pb::AgentEvent event) { update([&] { events.push_back(std::move(event)); }); },
                            [this](const ipc::Frame &frame) {
                                return update([&] {
                                    if (ring == ipc::WriteResult::Written)
                                        video.push_back(frame);
                                    return ring;
                                });
                            },
                            [] { return console::PointerInput{77, true}; }, now});
}

void first_picture() {
    Computer computer;
    computer.width = 1921;
    computer.draw();
    auto stream = computer.stream();
    const auto job = computer.next_job();
    require(job.encoder == "first" && job.picture == 1 && job.kind == FrameKind::Keyframe, "the first picture");
    const auto &settings = computer.encoders.at(0).settings;
    require(settings.width == 1921 && settings.height == 1080 && settings.frame_rate == 60 &&
                settings.bitrate_kbps == 20'000 && settings.bit_depth == 8 && !settings.hdr,
            "the settings of the encoder");
    const auto event = computer.next_event(pb::AgentEvent::kStreamStarted);
    const auto &started = event.stream_started();
    require(started.stream_id() == 42, "started stream identity");
    require(started.display() == 3 && started.codec() == pb::CODEC_HEVC && started.width_px() == 1920 &&
                started.height_px() == 1080 && started.refresh_mhz() == 60'000 && started.encoder_name() == "first" &&
                started.bit_depth() == 8 && started.chroma() == pb::CHROMA_FORMAT_420,
            "the start of the stream");
    computer.finish();
    const auto video = computer.next_video();
    require(video == ipc::Frame{ipc::Kind::Video, 3, true, uint8_t(pb::CODEC_HEVC), job.captured, 1000, 5000, {1, 2, 3}, 42},
            "the video of the first picture");
    const auto statistics = computer.next_event(pb::AgentEvent::kEncoderStatistics).encoder_statistics();
    require(statistics.stream_id() == 42 && statistics.display() == 3 && statistics.frames() == 1 && statistics.encode_p50_us() == 4000 &&
                statistics.encoder_name() == "first",
            "the statistics");
}
// The encoder gets the newest picture as soon as it is ready.
void newest_picture() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    computer.draw();
    std::this_thread::sleep_for(30ms);
    computer.draw();
    require(computer.idle(30ms), "one picture in the encoder");
    computer.finish();
    const auto job = computer.next_job();
    require(job.picture == 3 && job.kind == FrameKind::Regular, "the newest picture");
    computer.finish();
    // A new picture goes in at once while the encoder waits.
    computer.draw();
    require(computer.next_job().picture == 4, "a new picture");
}
template <class Action> Clock::duration best_delay(Computer &computer, Action action) {
    auto best = Clock::duration::max();
    for (int n = 0; n < 10; ++n) {
        const auto start = action();
        best = std::min(best, computer.next_job().time - start);
        computer.finish();
    }
    return best;
}
void pause_and_resume() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    computer.finish();
    const auto delay = best_delay(computer, [&] {
        stream->pause(true);
        computer.draw();
        require(computer.idle(20ms), "nothing for the encoder while the stream is paused");
        const auto start = Clock::now();
        stream->pause(false);
        return start;
    });
    require(delay < 5ms, "the picture right after a pause");
}
void keyframe_of_a_still_screen() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    computer.finish();
    const auto delay = best_delay(computer, [&] {
        const auto start = Clock::now();
        stream->request_keyframe();
        return start;
    });
    // The capture waits for 15 ms at most.
    require(delay < 40ms, "a keyframe of a still screen");
    stream->request_keyframe();
    const auto job = computer.next_job();
    require(job.picture == 1 && job.kind == FrameKind::Keyframe && job.captured + 1'000'000 > Computer::now(),
            "the picture on the screen as a keyframe");
    computer.finish();
    // Then it gets better once.
    require(computer.next_job().kind == FrameKind::Refinement, "a refinement");
    computer.finish();
    require(computer.idle(400ms), "one refinement");
}
void bitrate_before_the_picture() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    require(computer.next_job().bitrate == 20'000, "the first bitrate");
    computer.finish();
    stream->set_bitrate(5'000);
    computer.draw();
    require(computer.next_job().bitrate == 5'000, "the new bitrate for the next picture");
    // The rate also changes while the encoder works and while the capture waits.
    stream->set_bitrate(4'000);
    computer.finish();
    std::this_thread::sleep_for(5ms);
    stream->set_bitrate(3'000);
    computer.draw();
    require(computer.next_job().bitrate == 3'000, "the newest bitrate");
}
void frame_rate_limit() {
    Computer computer;
    auto settings = Computer::usual();
    settings.set_frame_rate_limit(20);
    computer.draw();
    auto stream = computer.stream(settings);
    computer.next_job();
    computer.finish();
    require(computer.encoders.at(0).settings.frame_rate == 20, "the frame rate of the encoder");
    std::vector<Clock::time_point> times;
    while (times.size() < 6) {
        computer.draw();
        std::unique_lock lock(computer.mutex);
        if (!computer.changed.wait_for(lock, 4ms, [&] { return !computer.jobs.empty(); }))
            continue;
        times.push_back(computer.jobs.front().time);
        computer.jobs.pop_front();
        lock.unlock();
        computer.finish();
    }
    const auto mean = (times.back() - times.front()) / 5;
    require(mean > 45ms && mean < 60ms, "the frame rate limit");
}
void full_ring() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    computer.update([&] { computer.ring = ipc::WriteResult::Full; });
    computer.finish();
    require(computer.next_event(pb::AgentEvent::kFrameDropped).frame_dropped() == 3, "a dropped picture");
    computer.update([&] { computer.ring = ipc::WriteResult::Written; });
    require(computer.next_job().kind == FrameKind::Keyframe, "a keyframe after a dropped picture");
    computer.finish();
    require(computer.next_video().keyframe, "the video of the keyframe");
}
void broken_encoder() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    // It fails on a thread of its own.
    const auto sink = computer.update([&] {
        computer.broken = "first";
        return computer.sink;
    });
    sink.ready();
    auto job = computer.next_job();
    require(job.encoder == "second" && job.picture == 1 && job.kind == FrameKind::Keyframe, "the next encoder");
    require(computer.next_event(pb::AgentEvent::kStreamStarted).stream_started().encoder_name() == "first" &&
                computer.next_event(pb::AgentEvent::kStreamStarted).stream_started().encoder_name() == "second",
            "both encoders");
    computer.finish();
    // The first one stays out after the display opened again.
    computer.update([&] {
        computer.access_lost = true;
        computer.refresh = 120'000;
        computer.scale = 200;
        computer.shape = capture::CursorImage{.hash = 9, .width = 1, .height = 1, .argb = {255, 1, 2, 3}};
    });
    job = computer.next_job();
    require(job.encoder == "second" && computer.displays_opened == 2 && computer.encoders.size() == 3,
            "the encoder after a desktop switch");
    require(computer.encoders.back().settings.frame_rate == 120 &&
                computer.next_event(pb::AgentEvent::kStreamStarted).stream_started().refresh_mhz() == 120'000 &&
                computer.next_event(pb::AgentEvent::kCursor).cursor().scale_percent() == 200,
            "refresh and pointer scale follow the new display mode");
    computer.finish();
    computer.update([&] { computer.broken = "second"; });
    const auto error = computer.next_event(pb::AgentEvent::kError).error();
    require(error.stream_id() == 42 && error.code() == pb::ERROR_CODE_ENCODER_FAILED && error.display() == 3 &&
                error.message() == "second: the encoder failed",
            "the end of the stream");
}
void restarted_driver() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    computer.finish();
    computer.update([&] {
        computer.device_lost = true;
        computer.broken = "first";
    });
    const auto job = computer.next_job();
    require(job.encoder == "first" && job.kind == FrameKind::Keyframe && computer.displays_opened == 2,
            "the same encoder after a restart of the driver");
}
void missing_display() {
    Computer computer;
    computer.missing = true;
    auto stream = computer.stream();
    std::this_thread::sleep_for(50ms);
    computer.draw();
    computer.update([&] { computer.missing = false; });
    require(computer.next_job().picture == 1, "a display that comes back");
}
void pointer() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    // The pointer also moves while the encoder works.
    computer.update([&] {
        computer.position = capture::PointerPosition{960, -5, true};
        computer.shape = capture::CursorImage{.hash = 9, .width = 1, .height = 1, .hotspot_x = 0, .hotspot_y = 0,
                                              .argb = {255, 1, 2, 3}, .inversion_mask = {}};
    });
    const auto position = computer.next_event(pb::AgentEvent::kCursorPosition).cursor_position();
    require(position.display() == 3 && position.x() == 960 * 65535 / 1919 && position.y() == 0 && position.visible() &&
                position.suppressed() && position.last_pointer_sequence() == 77,
            "the position of the pointer");
    const auto shape = computer.next_event(pb::AgentEvent::kCursor).cursor();
    const uint8_t percent[]{150, 0, 0, 0};
    require(shape.hash() == capture::extend_hash(9, percent) && shape.argb() == std::string("\xff\x01\x02\x03") &&
                shape.scale_percent() == 150,
            "the shape of the pointer");
}
void stop() {
    Computer computer;
    computer.draw();
    auto stream = computer.stream();
    computer.next_job();
    computer.finish();
    const auto start = Clock::now();
    stream.reset();
    require(Clock::now() - start < 200ms, "a stream that stops at once");
}
} // namespace

int main() try {
#ifdef _WIN32
    // A localized Windows description can contain non-ASCII characters.
    // The error event must still parse in another process.
    std::system_error driver(int(0xc00d6d76u), std::system_category(), "submit frame");
    pb::AgentEvent failure, parsed;
    failure.mutable_error()->set_message(arc::diagnostic(driver));
    require(parsed.ParseFromString(failure.SerializeAsString()) &&
                parsed.error().message().starts_with("submit frame"),
            "localized D3D error survived agent IPC");
#endif
    first_picture();
    newest_picture();
    pause_and_resume();
    keyframe_of_a_still_screen();
    bitrate_before_the_picture();
    frame_rate_limit();
    full_ring();
    broken_encoder();
    restarted_driver();
    missing_display();
    pointer();
    stop();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
