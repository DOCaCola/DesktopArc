// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "audio.hpp"
#include "arc_feedback.h"
#include <atomic>
#include <arc_client.h>
#include <memory>

namespace arc {
class SessionWake;
}
namespace arc::client {
struct AudioPacket {
    uint64_t capture_us;
    audio::Packet data;
};

// The session thread writes each counter. The UI can sample them while
// feedback is in flight, through a reconnect and after disconnect.
class FeedbackDelivery {
    struct Count {
        std::atomic<uint64_t> accepted{0}, rejected{0};
        ArcFeedbackCount read() const {
            return {accepted.load(std::memory_order_relaxed), rejected.load(std::memory_order_relaxed)};
        }
    };
    Count repair, keyframe, transport, reports;
    Count &counter(unsigned kind) {
        switch (kind) {
        case 0x81cd:
            return repair; // Generic NACK
        case 0x81ce:
            return keyframe; // PLI
        case 0x8fcd:
            return transport; // TWCC
        default:
            return reports;
        }
    }

  public:
    void record(unsigned kind, bool accepted) {
        auto &count = counter(kind);
        (accepted ? count.accepted : count.rejected).fetch_add(1, std::memory_order_relaxed);
    }
    ArcFeedbackStats snapshot() const {
        return {repair.read(), keyframe.read(), transport.read(), reports.read()};
    }
};

// A complete encoded access unit, before audio or video decoding.
struct EncodedSink {
    FeedbackDelivery feedback;
    virtual ~EncodedSink() = default;
    virtual bool receive(bool contiguous, std::span<const uint8_t> packet) = 0;
    virtual void loss(uint32_t display) = 0;
    virtual bool video(uint32_t display, uint32_t codec, bool keyframe, uint64_t capture_us,
                       std::span<const uint8_t> bytes) = 0;
};

// Methods and destruction are serialized on the session worker. The three
// public C callbacks may run concurrently on the UI and audio threads.
class Media final : public EncodedSink {
    struct Microphone;
    struct Sink;
    struct Registry;
    static Registry registry;
    audio::Playout playout;
    std::vector<float> decoded;
    audio::Decoder decoder{audio::Layout::stereo()};
    std::unique_ptr<Microphone> mic;
    std::shared_ptr<Sink> sink;
    uint64_t session_id;
    friend void ::arc_client_set_video_sink(uint64_t, ArcVideoCallback, void *);
    friend size_t(::arc_client_read_audio)(uint64_t, float *, size_t, size_t);
    friend size_t(::arc_client_write_microphone)(uint64_t, const float *, size_t);

  public:
    explicit Media(unsigned channels);
    Media(const Media &) = delete;
    Media &operator=(const Media &) = delete;
    ~Media() override;
    uint64_t id() const { return session_id; }
    void interrupted();
    void set_format(const audio::Layout &);
    void set_playout(unsigned sync_ms, bool low_latency);
    bool receive(bool contiguous, std::span<const uint8_t> packet) override;
    // A null target stops capture and discards any incomplete frame.
    void microphone(std::shared_ptr<SessionWake> target);
    std::vector<AudioPacket> drain();
    void loss(uint32_t display) override;
    bool video(uint32_t display, uint32_t codec, bool keyframe, uint64_t capture_us,
               std::span<const uint8_t> bytes) override;
};
} // namespace arc::client
