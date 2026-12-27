// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include "stats.hpp"
#include <variant>
#include <deque>
#include <set>

namespace arc::client {
struct Route {
    std::string local, remote, protocol;
    bool relayed;
    std::string server, relay_protocol;
};
struct StreamReport {
    desktoparc::v1::HostStatistics host;
    float received_fps = 0;
    uint32_t received_kbps = 0, requests = 0, median_us = 0, max_us = 0;
    std::optional<Route> route;
};
struct Interruption {
    bool silent;
};
using HostUpdate =
    std::variant<desktoparc::v1::Participants, desktoparc::v1::ParticipantPointer,
                 desktoparc::v1::CursorMessage, desktoparc::v1::CursorPosition, desktoparc::v1::HostLogTail,
                 desktoparc::v1::ConsoleSignInResult, desktoparc::v1::SessionEndWarning,
                 desktoparc::v1::ErrorReport, StreamReport, Interruption>;

// One connection, one host clock. A resumed connection starts over because
// the local monotonic clock can stop while the computer sleeps.
class Reception {
    using Time = Clock::time_point;
    struct Interval {
        std::optional<Time> since;
        uint64_t bytes = 0;
        uint32_t frames = 0, requests = 0;
        std::vector<uint32_t> delays;
    };
    std::array<Interval, max_displays> displays;
    stats::ClockSync clock{16};
    Time origin;
    std::deque<uint64_t> probes;
    ClockEcho echo;
    std::optional<Time> last_probe;
    uint64_t micros(Time at) const;
    Interval &interval(uint32_t display, Time now);

  public:
    explicit Reception(Time start = Clock::now()) : origin(start) {}
    desktoparc::v1::ControlMessage probe(Time now);
    Time next_probe(bool transferring) const;
    // Return the local send time of a matched probe.
    std::optional<Time> reply(const desktoparc::v1::ClockReply &, Time now);
    void picture(uint32_t display, uint32_t stamp, size_t bytes, Time now);
    void keyframe(uint32_t display, Time now);
    StreamReport report(desktoparc::v1::HostStatistics host, Time now);
};

class HostActivity {
    using Time = Clock::time_point;
    Time heard;
    bool silent = false;

  public:
    explicit HostActivity(Time now) : heard(now) {}
    void received(Time when) { heard = std::max(heard, when); }
    std::optional<Interruption> change(Time now);
    bool lost(Time now) const { return now - heard >= std::chrono::seconds(6); }
    Time deadline() const { return heard + std::chrono::seconds(silent ? 6 : 2); }
};

class Participants {
    std::set<uint32_t> partners;

  public:
    void replace(const desktoparc::v1::Participants &list);
    bool shared() const { return !partners.empty(); }
    bool includes(uint32_t participant) const { return partners.contains(participant); }
};

class Presence {
    using Time = Clock::time_point;
    std::optional<desktoparc::v1::PresencePointer> current;
    Time next = Time::min();

  public:
    void point(uint32_t display, uint16_t x, uint16_t y, bool visible);
    Time deadline() const;
    std::optional<std::string> take(Time now);
};

// Validate dimensions before AppKit indexes the shape or inversion mask.
bool valid_shape(const desktoparc::v1::CursorShape &shape);
// An owner request permits at most one tail from each host process.
class LogRequest {
    bool host = false, agent = false;

  public:
    void begin() { host = agent = true; }
    bool accept(const desktoparc::v1::HostLogTail &log);
};
bool valid_log(const desktoparc::v1::HostLogTail &log);
} // namespace arc::client
