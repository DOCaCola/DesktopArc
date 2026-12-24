// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <rtc/rtc.hpp>
#include <deque>
#include <map>
#include <set>
#include <functional>
namespace arc::rtp {
using namespace std::chrono_literals;
using rtc::binary;
using std::byte;
using Time = Clock::time_point;
using Bytes = std::span<const byte>;
inline unsigned get16(Bytes p, size_t i) {
    return (unsigned(p[i]) << 8) | unsigned(p[i + 1]);
}
inline uint32_t get32(Bytes p, size_t i) {
    return (get16(p, i) << 16) | get16(p, i + 2);
}
inline void put16(binary &p, size_t i, unsigned v) {
    p[i] = byte(v >> 8);
    p[i + 1] = byte(v);
}
inline void put32(binary &p, size_t i, uint32_t v) {
    put16(p, i, v >> 16);
    put16(p, i + 2, v);
}
inline int64_t unwrap(uint16_t value, int64_t near) {
    return near + int16_t(value - uint16_t(near));
}
struct Packet {
    uint16_t sequence;
    uint32_t timestamp, ssrc;
    unsigned pt;
    bool marker;
    std::optional<uint16_t> twcc;
    Bytes payload;
    static std::optional<Packet> parse(Bytes data);
};
// RTCP's P bit describes trailing padding, independent of the feedback format.
inline unsigned rtcp_kind(Bytes packet) {
    return get16(packet, 0) & 0xdfff;
}
// Check the wire length before removing padding. The returned view includes
// the common header and excludes bytes that must never be decoded as fields.
Bytes rtcp_content(Bytes packet);
binary feedback(unsigned fmt, unsigned type, uint32_t source, size_t size);
class History {
    struct Original {
        binary packet;
        std::optional<Time> last_repair;
    };
    std::deque<Original> originals;
    Original *find(uint16_t sequence);
    uint16_t repair_seq = 0;

  public:
    void remember(binary p);
    bool contains(uint16_t sequence) { return find(sequence) != nullptr; }
    binary prepare(uint16_t sequence, uint32_t ssrc, unsigned pt);
    void accepted(uint16_t sequence, Time now);
    // Retire a protected repair sequence even if the transport refused
    // it. Leave the original eligible for another repair request.
    void discard_repair() { ++repair_seq; }
    std::optional<size_t> repair_size(uint16_t sequence, Time now, std::chrono::milliseconds rtt);
    binary release(uint16_t sequence, uint32_t ssrc, unsigned pt, Time now);
};
struct Frame {
    uint32_t timestamp;
    bool key;
    binary data;
    // A surviving slice can identify an IDR without containing its beginning.
    bool picture_start = false;
};
struct VideoRoute {
    struct Repair {
        uint32_t ssrc;
        unsigned pt;
    };
    uint32_t primary;
    unsigned pt;
    std::optional<Repair> rtx;
};

enum class VideoCodec { H264, HEVC, AV1 };
std::optional<Frame> assemble(VideoCodec, uint32_t, std::span<const Bytes>);
// One instance per video SSRC. RTX is normalized before insertion.
class Reorder {
    struct Missing {
        unsigned attempts = 0;
        Time last{};
    };
    struct Fragment {
        uint32_t timestamp;
        bool marker;
        binary data;
        Time arrival;
    };
    std::map<int64_t, Fragment> fragments;
    // A marker or the last packet before a different timestamp. A late
    // repair can move the latter boundary when it fills a sequence gap.
    std::set<int64_t> boundaries;
    std::map<int64_t, Missing> holes;
    std::optional<int64_t> next;
    int64_t highest = 0;
    VideoCodec codec;
    Time wake = Time::max();
    std::optional<uint32_t> closed_timestamp;
    bool started = false, missing_prefix = false;
    size_t bytes = 0;
    std::optional<Time> following_frame(int64_t through) const;
    void discard(int64_t through);
    void flush(Time now, std::chrono::milliseconds rtt);

  public:
    Reorder(VideoCodec codec = VideoCodec::H264) : codec(codec) {}
    std::function<void(Frame)> output;
    std::function<void(uint16_t)> nack;
    std::function<void()> lost;
    void insert(uint16_t seq, uint32_t timestamp, bool marker, Bytes payload, Time now);
    void poll(Time now, std::chrono::milliseconds rtt);
    Time due() const { return wake; }
    size_t pending() const { return fragments.size(); }
};
} // namespace arc::rtp
