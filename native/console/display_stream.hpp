// SPDX-License-Identifier: MPL-2.0
// The video of one display. A thread takes its pictures to the encoder and
// reports the pointer. It keeps the newest picture until the encoder, the
// frame rate limit and the send budget have room for it.
#pragma once
#include "capture.hpp"
#include "encoder.hpp"
#include "frame_schedule.hpp"
#include "ring.hpp"
#include "stats.hpp"
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>

namespace arc::encode {
class Catalog;
}

namespace arc::console {
// The screens and encoders of the computer
struct Screens {
    virtual ~Screens() = default;
    // Throws capture::NoOutput without a display of this name, and another
    // error while the display is not available.
    struct Opened {
        std::unique_ptr<capture::Capture> capture;
        uint32_t refresh_mhz, scale_percent;
    };
    virtual Opened open(const std::string &device, bool hdr) = 0;
    // In the order of preference
    virtual std::vector<encode::Candidate> encoders(const capture::Capture &) = 0;
};
// Runs on the thread of the stream.
using OpenScreens = std::function<std::unique_ptr<Screens>()>;
#ifdef _WIN32
std::unique_ptr<Screens> open_screens(const encode::Catalog &catalog);
#endif

struct PointerInput {
    // The last pointer record of a client that went in
    uint32_t sequence;
    // Windows stopped to draw the pointer because of touch or pen input.
    bool suppressed;
};
// The stream calls these on several threads.
struct StreamSink {
    std::function<void(desktoparc::v1::AgentEvent)> event;
    std::function<ipc::WriteResult(const ipc::Frame &)> video;
    std::function<PointerInput()> pointer;
    // The clock of the capture, in microseconds
    std::function<uint64_t()> now;
};

class DisplayStream {
    using Clock = FrameSchedule::Clock;
    const uint64_t stream_id;
    const desktoparc::v1::StreamTarget target;
    const desktoparc::v1::EncoderSettings settings;
    uint32_t refresh_mhz = 0, scale_percent = 0;
    const StreamSink sink;

    std::mutex mutex;
    std::condition_variable changed;
    FrameSchedule schedule;
    // Something happened that can end a wait.
    bool signal = false, stopped = false;
    stats::RollingWindow encode_times;
    uint32_t pictures = 0;
    Clock::time_point reported = Clock::now();
    std::thread thread;

    template <class Change> void update(Change change) {
        {
            std::lock_guard lock(mutex);
            change();
            signal = true;
        }
        changed.notify_one();
    }
    void run(const OpenScreens &);
    std::unique_ptr<capture::Capture> open(Screens &);
    bool stream(capture::Capture &, const std::vector<encode::Candidate> &, size_t &choice);
    std::unique_ptr<encode::Encoder> open_encoder(capture::Capture &, const encode::Candidate &, unsigned &bitrate);
    std::optional<uint32_t> wait(bool ready);
    void deliver(const encode::Encoded &);
    void show_pointer(const capture::Captured &, const capture::Capture &) const;
    void report(const std::string &encoder);
    void fail(desktoparc::v1::ErrorCode, const std::string &message) const;

  public:
    DisplayStream(uint64_t stream_id, desktoparc::v1::StreamTarget target, desktoparc::v1::EncoderSettings settings,
                  OpenScreens screens, StreamSink sink);
    ~DisplayStream();
    void set_bitrate(uint32_t kbps) {
        update([&] { schedule.set_bitrate(kbps); });
    }
    void set_frame_rate_limit(uint32_t limit) {
        update([&] { schedule.set_limit(limit); });
    }
    void set_quality(desktoparc::v1::QualityPreference quality) {
        update([&] { schedule.set_quality(quality); });
    }
    void pause(bool paused) {
        update([&] { schedule.pause(paused); });
    }
    void request_keyframe() {
        update([&] { schedule.request_keyframe(); });
    }
};
} // namespace arc::console
