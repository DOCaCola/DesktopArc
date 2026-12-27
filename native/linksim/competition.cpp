// SPDX-License-Identifier: MPL-2.0
#include "competition.hpp"
#include "files.hpp"
#include <utility>

namespace arc::sim {
namespace {
using namespace desktoparc::v1;
constexpr uint64_t size = 512 * 1024 * 1024;
constexpr int64_t interval = 50000, first = 1000000, stop = 40000000;
constexpr unsigned count = 800;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("invalid competing traffic");
}
Input key(unsigned seq) {
    return {uint8_t(seq % 2 ? 1 : 2), 0, 4, 0, 0, 0, 0, 0, seq};
}
template <typename Message> Message parse(std::string_view bytes) {
    Message m;
    check(m.ParseFromArray(bytes.data(), int(bytes.size())));
    return m;
}
} // namespace

Competition::Competition(bool host, Submit submit) : host(host), submit(std::move(submit)) {
    log.reserve(12500);
}
void Competition::add_event(std::string_view kind, int64_t id, int64_t at) {
    std::lock_guard guard(log_mutex);
    log.push_back({kind, id, at});
}
void Competition::send(std::string_view label, std::string_view data) {
    if (!submit(label, data))
        throw std::runtime_error("interactive traffic blocked by file queue");
}
void Competition::start(int64_t start) {
    check(host && !origin && start > 0);
    origin = start;
    FileMessage message;
    auto offer = message.mutable_offer();
    offer->set_transfer(origin);
    offer->set_total_size(size);
    auto entry = offer->add_entries();
    entry->set_path("stream.bin");
    entry->set_size(size);
    send("files", message.SerializeAsString());
    add_event("offer", origin, origin);
}
void Competition::file(const FileMessage &m, int64_t now) {
    FileMessage reply;
    if (host) {
        if (m.has_accept()) {
            check(origin && !accepted && m.accept().transfer() == uint64_t(origin));
            accepted = true;
        } else {
            check(accepted && m.has_ack() && m.ack().transfer() == uint64_t(origin) &&
                  m.ack().bytes() == acknowledged + files::ack_interval && m.ack().bytes() <= bytes);
            acknowledged = m.ack().bytes();
        }
        return;
    }
    if (m.has_offer()) {
        auto &offer = m.offer();
        check(!origin && offer.transfer() && offer.transfer() <= uint64_t(now) &&
              offer.total_size() == size && offer.entries_size() == 1 && offer.entries(0).size() == size &&
              offer.entries(0).path() == "stream.bin");
        origin = int64_t(offer.transfer());
        reply.mutable_accept()->set_transfer(origin);
        add_event("accept", origin, now);
        send("files", reply.SerializeAsString());
        return;
    }
    check(origin && !cancelled);
    if (m.has_cancel()) {
        check(m.cancel().transfer() == uint64_t(origin) && !m.cancel().by_receiver());
        cancelled = true;
        add_event("end", int64_t(bytes), now);
        return;
    }
    const auto &chunk = m.chunk();
    check(m.has_chunk() && chunk.transfer() == uint64_t(origin) && !chunk.entry() &&
          chunk.offset() == bytes && chunk.data().size() == files::chunk_size &&
          chunk.data().find_first_not_of(char(bytes / files::chunk_size)) == std::string::npos);
    bytes += files::chunk_size;
    add_event("chunk", int64_t(bytes), now);
    if (bytes % files::ack_interval == 0) {
        auto ack = reply.mutable_ack();
        ack->set_transfer(origin);
        ack->set_bytes(bytes);
        send("files", reply.SerializeAsString());
    }
}
void Competition::control(const ControlMessage &m, int64_t now) {
    if (host) {
        check(m.has_clock_probe());
        const auto &probe = m.clock_probe();
        heard(probe.client_send_us());
        if (probe.host_send_us())
            echoed(now - int64_t(probe.host_send_us()), probe.client_receive_us());
        ControlMessage reply;
        auto clock = reply.mutable_clock_reply();
        clock->set_client_send_us(m.clock_probe().client_send_us());
        clock->set_host_receive_us(now);
        clock->set_host_send_us(now);
        send("control", reply.SerializeAsString());
        add_event("reply", int64_t(clock->client_send_us()), now);
    } else {
        const auto &clock = m.clock_reply();
        check(m.has_clock_reply() && clock.host_receive_us() == clock.host_send_us());
        heard(clock.host_send_us());
        echoed(now - int64_t(clock.client_send_us()), clock.host_receive_us());
        echo = {clock.host_send_us(), uint64_t(now)};
        add_event("return", int64_t(clock.client_send_us()), now);
    }
    ++replies;
}
void Competition::receive(std::string_view label, std::string_view data, int64_t now) {
    if (label == "files")
        file(parse<FileMessage>(data), now);
    else if (label == "control")
        control(parse<ControlMessage>(data), now);
    else {
        check(host && label == "input" &&
              Input::decode({reinterpret_cast<const uint8_t *>(data.data()), data.size()}) ==
                  key(inputs + 1));
        add_event("host", ++inputs, now);
    }
}
std::optional<int64_t> Competition::advance(int64_t now) {
    if (!origin)
        return {};
    if (!host) {
        if (inputs == count)
            return {};
        auto due = origin + first + inputs * interval;
        if (now < due)
            return due;
        auto record = key(++inputs).encode();
        send("input", {reinterpret_cast<const char *>(record.data()), record.size()});
        add_event("input", inputs, now);
        // The scene schedules probes on the input clock.
        if (!last_probe || (inputs - last_probe) * interval >= ClockEcho::interval(!cancelled).count() * 1000) {
            last_probe = inputs;
            ++probes;
            auto probe = echo.probe(now);
            send("control", probe.SerializeAsString());
            add_event("probe", inputs, now);
        }
        return due + interval;
    }
    if (!accepted || cancelled)
        return {};
    if (now < refill)
        return refill;
    refill = now + 2000;
    if (now >= origin + stop) {
        FileMessage message;
        message.mutable_cancel()->set_transfer(origin);
        if (submit("files", message.SerializeAsString())) {
            cancelled = true;
            add_event("cancel", int64_t(bytes), now);
            return {};
        }
        return refill;
    }
    // A fixed duration transfer exercises file framing and the full ACK
    // window without making disk bandwidth part of a network measurement.
    while (bytes - acknowledged < files::window) {
        if (pending.empty()) {
            check(bytes < size);
            FileMessage message;
            auto chunk = message.mutable_chunk();
            chunk->set_transfer(origin);
            chunk->set_offset(bytes);
            chunk->mutable_data()->assign(files::chunk_size, char(bytes / files::chunk_size));
            message.SerializeToString(&pending);
        }
        if (!submit("files", pending))
            break;
        pending.clear();
        bytes += files::chunk_size;
    }
    return refill;
}
void Competition::finish(std::ostream &out) {
    std::lock_guard guard(log_mutex);
    for (const auto &event : log)
        out << "load_" << event.kind << ',' << event.id << ',' << event.at << '\n';
    check(origin && cancelled && bytes >= files::window && inputs == count && (host || replies == probes));
}
} // namespace arc::sim
