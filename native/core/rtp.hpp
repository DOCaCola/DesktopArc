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
// The last packets of one source, for repairs. A position counts its packets
// from the start and never wraps.
class History {
  public:
    struct Original {
        binary packet;
        // The transport number of the last copy, and when it was repaired.
        uint64_t copy = 0;
        std::optional<Time> repaired;
    };
    void remember(binary p, uint64_t copy);
    uint64_t next() const { return count; }
    std::optional<uint64_t> position(uint16_t sequence) const;
    Original *find(uint64_t position);
    binary prepare(uint64_t position, uint32_t ssrc, unsigned pt);
    void repaired(uint64_t position, uint64_t copy, Time now);
    // Retire a protected repair sequence even if the transport refused
    // it. Leave the original eligible for another repair request.
    void discard_repair() { ++repair_seq; }

  private:
    std::deque<Original> originals;
    uint64_t count = 0;
    uint16_t repair_seq = 0;
};
struct Frame {
    uint32_t timestamp;
    bool key;
    binary data;
    // A surviving slice can identify an IDR without containing its beginning.
    bool picture_start = false;
    // Of its first packet
    uint16_t sequence = 0;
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
// What one packet shows about a keyframe. The start of its first slice, or
// some other part of it.
enum class KeyPart { None, Other, Start };
KeyPart key_part(VideoCodec, Bytes payload);
// One instance per video SSRC. RTX is normalized before insertion.
class Reorder {
    struct Missing {
        unsigned attempts = 0;
        Time first{}, last{};
        // The first requests follow each other as fast as an answer can come.
        // Later ones back off, because nothing gets through at the moment.
        std::chrono::milliseconds pause(std::chrono::milliseconds rtt) const;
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
    // The packets with the start of a keyframe, and the last packet that
    // arrived from the newest keyframe.
    std::set<int64_t> keys;
    std::optional<int64_t> newest_key;
    std::optional<int64_t> next;
    int64_t highest = 0;
    VideoCodec codec;
    Time wake = Time::max();
    std::optional<uint32_t> closed_timestamp;
    bool started = false, missing_prefix = false;
    size_t bytes = 0;
    int64_t picture_begin(int64_t packet) const;
    void discard(int64_t through);
    bool skip_to_keyframe();
    void flush(Time now, std::chrono::milliseconds rtt);
    void request(Time now, std::chrono::milliseconds rtt);

  public:
    Reorder(VideoCodec codec = VideoCodec::H264) : codec(codec) {}
    std::function<void(Frame)> output;
    std::function<void(uint16_t)> nack;
    std::function<void()> lost;
    // The oldest repair is overdue for so long that a keyframe has to help. It
    // is called on every poll until the repair or a later keyframe arrives.
    std::function<void()> stuck;
    void insert(uint16_t seq, uint32_t timestamp, bool marker, Bytes payload, Time now);
    void poll(Time now, std::chrono::milliseconds rtt);
    Time due() const { return wake; }
    size_t pending() const { return fragments.size(); }
};
} // namespace arc::rtp
