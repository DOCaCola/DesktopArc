// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <functional>
#include <mutex>
#include <ostream>
#include <string>
#include <vector>

namespace arc::sim {
// Both peers share the emulator's microsecond clock. The offer's transfer
// number is the start of the standard scene on that clock.
class Competition {
  public:
    using Submit = std::function<bool(std::string_view, std::string_view)>;
    explicit Competition(bool host, Submit submit);
    std::function<void(uint64_t)> heard;
    std::function<void(int64_t, uint64_t)> echoed;
    void start(int64_t origin);
    // Input may arrive on another thread than all other calls.
    void receive(std::string_view label, std::string_view data, int64_t now);
    // Return the next scheduled event on the shared clock, or no deadline.
    std::optional<int64_t> advance(int64_t now);
    void finish(std::ostream &out);

  private:
    struct Event {
        std::string_view kind;
        int64_t id, at;
    };
    bool host;
    Submit submit;
    int64_t origin = 0, refill = 0;
    uint64_t bytes = 0, acknowledged = 0;
    unsigned inputs = 0, replies = 0, probes = 0, last_probe = 0;
    ClockEcho echo;
    bool accepted = false, cancelled = false;
    std::string pending;
    std::mutex log_mutex;
    std::vector<Event> log;
    void add_event(std::string_view kind, int64_t id, int64_t at);
    void send(std::string_view label, std::string_view data);
    void file(const desktoparc::v1::FileMessage &message, int64_t now);
    void control(const desktoparc::v1::ControlMessage &message, int64_t now);
};
} // namespace arc::sim
