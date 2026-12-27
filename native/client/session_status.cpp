// SPDX-License-Identifier: MPL-2.0
#include "session_status.hpp"
#include <utility>

namespace arc::client {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;

uint64_t Reception::micros(Time at) const {
    return std::chrono::duration_cast<std::chrono::microseconds>(at - origin).count();
}
pb::ControlMessage Reception::probe(Time now) {
    auto sent = micros(now);
    last_probe = now;
    probes.push_back(sent);
    // Keep enough history for a delayed reply at ten probes per second.
    if (probes.size() > 160)
        probes.pop_front();
    return echo.probe(sent);
}
Clock::time_point Reception::next_probe(bool transferring) const {
    return last_probe ? *last_probe + ClockEcho::interval(transferring) : Time::min();
}
std::optional<Clock::time_point> Reception::reply(const pb::ClockReply &reply, Time now) {
    auto it = std::ranges::find(probes, reply.client_send_us());
    if (it == probes.end() || reply.host_send_us() < reply.host_receive_us())
        return {};
    auto sent = origin + std::chrono::microseconds(*it);
    echo = {reply.host_send_us(), micros(now)};
    clock.push({*it, reply.host_receive_us(), echo.host_send_us, echo.client_receive_us});
    probes.erase(it);
    return sent;
}
Reception::Interval &Reception::interval(uint32_t display, Time now) {
    auto &sample = displays.at(display);
    if (!sample.since)
        sample.since = now;
    return sample;
}
void Reception::picture(uint32_t display, uint32_t stamp, size_t bytes, Time now) {
    auto &sample = interval(display, now);
    sample.bytes += bytes;
    ++sample.frames;
    if (auto host = clock.to_host_us(micros(now))) {
        // Take the difference on the wrapping 90 kHz clock before scaling.
        uint32_t ticks = uint32_t(*host / 100 * 9 + *host % 100 * 9 / 100);
        int32_t delta = int32_t(ticks - stamp);
        auto delay = uint64_t(std::max(0, delta)) * 100 / 9;
        sample.delays.push_back(uint32_t(std::min<uint64_t>(delay, UINT32_MAX)));
    }
}
void Reception::keyframe(uint32_t display, Time now) {
    ++interval(display, now).requests;
}
StreamReport Reception::report(pb::HostStatistics host, Time now) {
    auto &sample = displays.at(host.display());
    StreamReport result;
    result.host = std::move(host);
    auto seconds = std::chrono::duration<double>(now - sample.since.value_or(now)).count();
    if (seconds > 0) {
        result.received_fps = float(sample.frames / seconds);
        result.received_kbps = uint32_t(std::min<double>(UINT32_MAX, sample.bytes * .008 / seconds));
    }
    result.requests = sample.requests;
    if (!sample.delays.empty()) {
        auto middle = sample.delays.begin() + sample.delays.size() / 2;
        std::nth_element(sample.delays.begin(), middle, sample.delays.end());
        result.median_us = *middle;
        result.max_us = *std::max_element(middle, sample.delays.end());
    }
    sample.since = now;
    sample.frames = sample.requests = 0;
    sample.bytes = 0;
    sample.delays.clear();
    return result;
}
std::optional<Interruption> HostActivity::change(Time now) {
    bool interrupted = now - heard >= 2s;
    if (silent == interrupted)
        return {};
    silent = interrupted;
    return Interruption{silent};
}
void Participants::replace(const pb::Participants &list) {
    std::set<uint32_t> ids;
    if (list.participants_size() > max_participants)
        throw std::invalid_argument("too many session participants");
    for (auto &participant : list.participants())
        if (!ids.insert(participant.id()).second)
            throw std::invalid_argument("duplicate session participant");
    if (!ids.erase(list.your_id()))
        throw std::invalid_argument("session participant absent");
    partners = std::move(ids);
}
void Presence::point(uint32_t display, uint16_t x, uint16_t y, bool visible) {
    auto &pointer = current.emplace();
    pointer.set_display(display);
    pointer.set_x(x);
    pointer.set_y(y);
    pointer.set_visible(visible);
}
Clock::time_point Presence::deadline() const {
    if (!current)
        return Time::max();
    return current->visible() ? next : Time::min();
}
std::optional<std::string> Presence::take(Time now) {
    if (!current || now < deadline())
        return {};
    auto bytes = current->SerializeAsString();
    current.reset();
    next = now + 33ms;
    return bytes;
}
bool valid_shape(const pb::CursorShape &shape) {
    auto w = uint64_t(shape.width()), h = uint64_t(shape.height());
    if (!w || !h || !shape.scale_percent() || w * h > max_channel_message / 4 ||
        shape.argb().size() != w * h * 4)
        return false;
    return shape.inversion_mask().empty() || shape.inversion_mask().size() == ((w + 7) / 8) * h;
}
bool LogRequest::accept(const pb::HostLogTail &log) {
    if (!valid_log(log))
        return false;
    if (log.name().starts_with("arc-host.log"))
        return std::exchange(host, false);
    if (log.name().starts_with("arc-agent.log"))
        return std::exchange(agent, false);
    return false;
}
bool valid_log(const pb::HostLogTail &log) {
    auto &name = log.name();
    return !name.empty() && name != "." && name != ".." && name.find_first_of("/\\:") == name.npos &&
           name.find('\0') == name.npos && log.text().size() <= 65536 && log.text().size() <= log.size();
}
} // namespace arc::client
