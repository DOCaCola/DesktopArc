// SPDX-License-Identifier: MPL-2.0
#include "signals.hpp"
#include "video_receiver.hpp"
#include "video_source.hpp"
#include "keyframe.hpp"
#include "reports.hpp"
#include <fstream>
#include <iostream>
#include <numeric>

namespace {
using namespace arc;
using namespace arc::rtp;
using wire::Json;
using wire::Link;

void require(bool ok, const char *stage) {
    if (!ok)
        throw std::runtime_error(stage);
}
template <class F> void reject(F attempt) {
    try {
        attempt();
    } catch (const std::invalid_argument &) {
        return;
    } catch (const std::length_error &) {
        return;
    } catch (const Json::exception &) {
        return;
    }
    throw std::runtime_error("invalid message accepted");
}
void contracts(const char *path) {
    std::ifstream in(path);
    auto fixture = Json::parse(in);
    auto raw = fixture.at("pipe").get<std::vector<uint8_t>>();
    std::string bytes(raw.begin(), raw.end());
    using Control = desktoparc::v1::ControlMessage;
    auto msg = unframe<Control>(bytes);
    require(msg.hello().protocol_major() == 1 && msg.hello().device_name() == "fixture", "Hello");
    require(frame(msg) == bytes, "protobuf round trip");
    auto error = check_version(0, 3).value();
    require(!check_version(1, 99) && error.update_side() == "client" &&
                check_version(2, 1)->update_side() == "host" &&
                error.code() == desktoparc::v1::ERROR_CODE_VERSION_MISMATCH &&
                error.message() == "protocol 0.3 does not match the host's 1.0",
            "protocol versions");
    auto extra = bytes + std::string("\xf8\x7f\x01", 3);
    extra[0] += 3;
    require(frame(unframe<Control>(extra)) == extra, "preserve unknown fields");
    require(frame_size(std::string_view("\x00\x00\x40\x00", 4)) == max_frame, "4 MiB inclusive");
    reject([] { frame_size(std::string_view("\x01\x00\x40\x00", 4)); });
    reject([] { unframe<Control>(std::string_view("\x01\x00\x00\x00\xff", 5)); });
    for (size_t n = 0; n < bytes.size(); ++n)
        reject([&] { unframe<Control>(std::string_view(bytes).substr(0, n)); });
    auto input = fixture.at("input").get<std::array<uint8_t, 20>>();
    auto record = Input::decode(input);
    require(record == Input{6, 2, 1, -120, 0xabcd, 3, 5, 1, 0x01020304} && record.encode() == input,
            "input round trip");
    reject([&] { Input::decode(std::span(input).first(19)); });
    input[0] = 14;
    reject([&] { Input::decode(input); });
    for (auto [name, link] : {std::pair{"direct", Link::Direct},
                              {"to_broker", Link::ToBroker},
                              {"from_broker", Link::FromBroker}}) {
        for (auto item : fixture.at(name)) {
            item["extra"] = "future";
            require(wire::parse(link, item.dump()) == item, "signal round trip");
            item.erase("type");
            reject([&] { wire::parse(link, item.dump()); });
        }
    }
    const std::string forwarded =
        R"({"type":"signal","session_id":"s1","signal":{"candidate":null,"type":"candidate"}})";
    auto signal = wire::parse(Link::FromBroker, forwarded);
    require(wire::broker_signal(signal.at("session_id").get<std::string>(), signal.at("signal")) == forwarded,
            "opaque signal");
    require(wire::connection_failed(7, wire::ConnectFailure::Offline) ==
                R"({"type":"connect_failed","request_id":7,"reason":"offline"})",
            "absent failure details");
    auto limited =
        wire::parse(Link::FromBroker, wire::connection_failed(8, wire::ConnectFailure::RateLimited, 15));
    require(limited.at("retry_after") == 15 && !limited.contains("update_side"), "retry delay");
    auto version = wire::parse(Link::FromBroker, wire::connection_failed(9, wire::ConnectFailure::Version, {},
                                                                         wire::DeviceRole::Client));
    require(version.at("update_side") == "client" && !version.contains("retry_after"), "upgrade side");
    reject([] { wire::parse(Link::Direct, R"({"type":"candidate","candidate":3})"); });
    reject(
        [] { wire::parse(Link::ToBroker, R"({"type":"connect","mode":"none","request_id":4,"host":"x"})"); });
    reject([] {
        wire::parse(Link::FromBroker, R"({"type":"connect_failed","request_id":-2,"reason":"offline"})");
    });
    reject([] { wire::parse(Link::Direct, std::string(48, '[') + std::string(48, ']')); });
}
void budget_test() {
    Time t{};
    SendBudget b(8000, t);
    b.spend(50000, t);
    require(!b.poll(t), "exact threshold");
    b.spend(1, t);
    require(b.poll(t), "pause");
    b.set_rate(4000, t + 30ms);
    require(b.poll(t + 30ms) && b.resume_at() >= t + 70ms && b.resume_at() < t + 71ms,
            "credit at previous rate");
    require(!b.poll(t + 71ms), "resume");
    b.spend(151000, t + 2s);
    require(b.poll(t + 2s), "cap idle burst");
    b.set_rate(8000, t + 3s);
    require(b.resume_at() == t + 3s && !b.poll(t + 3s), "recovered before rate change");
    SendBudget held(8000, t);
    held.set_blocked(true, t + 20ms);
    held.spend(70000, t + 25ms);
    require(!held.poll(t + 200ms), "spend available credit up to the exact pause threshold");
    held.spend(1, t + 200ms);
    require(held.poll(t + 201ms) && !held.resume_at(), "local pressure prevents timed recovery");
    held.set_rate(4000, t + 300ms);
    held.set_blocked(true, t + 400ms);
    require(held.poll(t + 1s), "neither rate changes nor duplicate refusals grant credit");
    held.set_blocked(false, t + 1s);
    require(held.resume_at() > t + 1100ms && held.resume_at() < t + 1101ms,
            "resume at the latest rate only after a successful write");
    require(held.poll(t + 1100ms) && !held.poll(t + 1101ms), "repay the entire blocked capture debt");
    SendBudget local(8000, t);
    local.spend(51000, t);
    local.set_blocked(true, t);
    require(local.poll(t + 70ms), "a blocked report grants no capture credit");
    Pacer::Transmission packet{};
    packet.payload = 1000;
    packet.original = true;
    require(!packet.refund_bytes(), "sent bytes are charged");
    packet.dropped = true;
    local.set_blocked(false, t + 70ms);
    local.refund(packet.refund_bytes(), t + 70ms);
    packet.original = false;
    require(!packet.refund_bytes(), "unsent repairs cannot refund capture");
    require(local.poll(t + 119ms) && !local.poll(t + 120ms), "only a dropped original is refunded");
    SendBudget returned(8000, t);
    returned.spend(90000, t);
    returned.refund(89999, t);
    require(returned.poll(t), "only sent bytes count");
    returned.refund(1, t);
    require(!returned.poll(t), "resume once nothing is owed");
    returned.refund(500000, t);
    returned.spend(150001, t);
    require(returned.poll(t), "a refund cannot exceed the idle burst");
    desktoparc::v1::StreamSettings s;
    require(session_target(s, 5000, .1) == 4500 && session_target(s, 5000, .12) == 4400 &&
                session_target(s, 100, .1) == 300, "automatic");
    s.set_bandwidth_mode(desktoparc::v1::BANDWIDTH_MODE_FIXED);
    require(session_target(s, 5000, .1) == 1000, "minimum fixed");
    s.set_bandwidth_mode(desktoparc::v1::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT);
    s.set_bandwidth_kbps(2500);
    require(session_target(s, 5000, .1) == 2500, "limit");
    Capture monitors(8000, t);
    monitors.configure(s, 200, 2);
    require(monitors.target() == 1150 && monitors.desired() == 2500, "limited dual display");
    monitors.spend(40000, t);
    require(!monitors.paused(t), "first display");
    monitors.spend(20000, t);
    require(monitors.paused(t), "second display shares debt");
    monitors.set_rate(4000, .1, t + 30ms);
    require(monitors.paused(t + 30ms) && monitors.resume_at() == t + 90ms, "refill at old rate");
    monitors.set_rate(1000, .1, t + 100ms);
    require(monitors.resume_at() == t + 100ms && !monitors.paused(t + 100ms) && monitors.target() == 350,
            "new estimate and immediate resume");
    monitors.set_rate(1000, .2, t + 100ms);
    require(monitors.target() == 300, "video leaves the reserve free");
    require(display_target(5200, 200, 2) == 2500 && display_target(50, 100, 0) == 150, "display shares");
}
void report_test() {
    Reports sender(100), receiver(999);
    Time t{};
    sender.sent(90, 1100, t);
    receiver.arrival(65534, 90, t + 4ms);
    receiver.arrival(0, 90, t + 6ms);
    auto sr = sender.sender_report(t + 100ms);
    auto rr = receiver.process(sr, t + 104ms, 100);
    require(rr.size() == 32 && get32(rr, 16) == 65536 && get32(rr, 12) == 0x55000001,
            "SR packet loss and sequence wrap");
    sender.process(rr, t + 111ms, 100);
    require(sender.rtt == 11ms, "sender RTT");
    auto xr = receiver.receiver_reference(t);
    auto reply = sender.process(xr, t + 6ms, 100);
    for (size_t n = 0; n < reply.size(); n++)
        receiver.process(Bytes(reply).first(n), t + 7ms, 100);
    require(!receiver.rtt, "truncated XR");
    put32(reply, 20, 32768);
    receiver.process(reply, t + 510ms, 100);
    receiver.process(reply, t + 600ms, 100);
    require(receiver.rtt == 10ms, "receiver RTT and duplicate");
    require(sender.keep_awake(t + 1s, t + 990ms) == t + 1010ms &&
                sender.keep_awake(t + 1010ms, t + 990ms) == t + 1030ms, "an empty report after 20 ms");
}
void pacing_test() {
    Pacer pacer;
    pacer.add(11, 12, 121);
    pacer.add(21, 22, 122);
    pacer.keyframe(11, std::array{binary(100012)});
    auto start = pacer.due() + 1s;
    auto pace = pacer.feedback_log.pacing();
    auto threshold = std::min(double(pace.burst_bytes), pace.bps * .04 / 8.);
    size_t count = 0;
    do {
        binary data(1012);
        data[0] = byte(0x80);
        data[1] = byte(127);
        put32(data, 8, (count & 1) ? 21 : 11);
        pacer.enqueue(std::move(data));
        require(pacer.due() <= start, "burst closed too soon");
        auto packet = pacer.take(start).value();
        require(packet.second.size() == 1020, "transport header accounting");
        ++count;
    } while (count * 1000 < threshold);
    auto drained = pacer.due();
    auto expected = std::chrono::duration<double>(count * 8000. / pace.bps);
    require(drained == start + std::chrono::ceil<Clock::duration>(expected),
            "full train drains before next burst");
    binary p(1012);
    p[0] = byte(0x80);
    p[1] = byte(127);
    put32(p, 8, 11);
    pacer.enqueue(p);
    // Feedback or a data channel can wake the sender before that timer.
    const auto room = start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(
                                  (count * 1000. - threshold) * 8 / pace.bps));
    require(!pacer.ready(start) && !pacer.ready(room - 1us) && pacer.ready(room + 1us) &&
                pacer.due() == drained, "drained credit counts before the timer");
    require(pacer.take(room + 1us).has_value(), "release after an early wake");
    drained = pacer.due();
    expected = std::chrono::duration<double>((count + 1) * 8000. / pace.bps);
    require(std::chrono::abs(drained - start - expected) < 1us, "early packet is charged in full");
    pacer.enqueue(std::move(p));
    require(pacer.take(drained).has_value(), "release original packet");
    require(pacer.due() == drained, "full burst available after drain");
    auto nack = feedback(1, 205, 11, 16);
    pacer.nack(nack, drained, 100ms);
    pacer.nack(nack, drained + 150ms, 100ms);
    require(pacer.queued_bytes() == 1002, "pending RTX counted once through a stall");
    auto released = drained + 200ms;
    require(pacer.take(released).has_value(), "release queued repair");
    require(!pacer.queued_bytes() && pacer.empty(), "pending RTX released");
    pacer.nack(nack, released + 99ms, 100ms);
    require(pacer.empty(), "ignore repeat while previous repair is in flight");
    pacer.nack(nack, released + 100ms, 100ms);
    require(pacer.queued_bytes() == 1002, "retry at one round trip from actual release");
    require(pacer.take(released + 101ms).has_value(), "release retry after one round trip");
    pacer.nack(nack, released + 130ms, 30ms);
    require(pacer.empty(), "time each repair separately");
    pacer.nack(nack, released + 131ms, 30ms);
    require(!pacer.empty(), "retry uses updated RTT");
}
void reserve_test() {
    Pacer pacer{Time{}};
    pacer.add(11, 12, 121);
    auto &log = pacer.feedback_log;
    auto now = Time{} + 1s;
    auto run = [&](Clock::duration delay) {
        ArrivalLog arrivals;
        now += 1s;
        // Every packet takes this long for five seconds, with a report every 50 ms.
        for (int n = 0; n < 500; ++n, now += 10ms) {
            binary packet(1012);
            packet[0] = byte{0x80};
            put32(packet, 8, 11);
            pacer.enqueue(std::move(packet));
            arrivals.add(log.next_sequence(), now + delay);
            pacer.take(now);
            if (n % 5 == 4)
                log.update(arrivals.report(11), now + delay);
        }
        return log.reserve();
    };
    const auto sent = [&] { return now - 10ms; };
    require(run(10ms) == .1 && pacer.quiet_since() == sent(), "no queue");
    require(std::abs(run(20ms) - .11) < 1e-3 && pacer.quiet_since() == sent() + 10ms, "a queue of 10 ms");
    require(std::abs(run(40ms) - .12) < 1e-9 && pacer.quiet_since() == sent() + 30ms, "a queue of 30 ms");
    require(run(10ms) == .1 && pacer.quiet_since() == sent(), "the queue has drained");
}
binary media_packet(uint32_t source, unsigned sequence, size_t bytes) {
    binary packet(12 + bytes);
    packet[0] = byte{0x80};
    packet[1] = byte{127};
    put16(packet, 2, sequence);
    put32(packet, 8, source);
    return packet;
}
// Drives a pacer and tells it which packets the reports show as arrived.
struct Replacement {
    Pacer pacer{Time{}};
    Time now{};
    ArrivalLog arrivals;
    Replacement() {
        pacer.add(11, 12, 121);
        pacer.add(21, 22, 122);
    }
    size_t keyframe(uint32_t source, unsigned sequence, std::initializer_list<size_t> sizes) {
        std::vector<binary> packets;
        for (auto bytes : sizes)
            packets.push_back(media_packet(source, sequence++, bytes));
        const auto dropped = pacer.keyframe(source, packets);
        for (auto &packet : packets)
            pacer.enqueue(std::move(packet));
        return dropped;
    }
    // Returns the transport number.
    uint16_t send(uint32_t ssrc, unsigned sequence, size_t bytes) {
        now = std::max(now, pacer.due());
        const auto id = pacer.feedback_log.next_sequence();
        auto packet = pacer.take(now).value().second;
        require(get32(packet, 8) == ssrc && get16(packet, 2) == sequence && packet.size() == 20 + bytes,
                "released packet");
        return id;
    }
    auto request(uint32_t source, unsigned sequence, unsigned following = 0) {
        auto message = feedback(1, 205, source, 16);
        put16(message, 12, sequence);
        put16(message, 14, following);
        return pacer.nack(message, now, 100ms);
    }
    // Everything between the two that did not arrive before counts as lost.
    void arrived(uint16_t first, uint16_t last) {
        arrivals.add(first, now);
        arrivals.add(last, now);
        pacer.feedback_log.update(arrivals.report(11), now);
    }
};
void hidden_source_test() {
    Replacement run;
    auto &pacer = run.pacer;
    run.keyframe(11, 3, {100});
    run.send(11, 3, 100);
    run.keyframe(21, 7, {200, 300});
    run.send(21, 7, 200);
    run.request(21, 7);
    require(pacer.suspend(21, run.now) == 300 && pacer.empty() && pacer.queued_bytes() == 0,
            "refund originals and cancel repairs");
    run.request(21, 7);
    require(pacer.empty(), "ignore a delayed NACK of the hidden source");
    run.now += 2s;
    require(pacer.stalled(run.now), "outstanding transport feedback survives suspension");
    pacer.probe(run.now);
    auto probe = pacer.take(run.now);
    require(probe && probe->first == 11 && get32(probe->second, 8) == 12, "probe the surviving screen");
    run.keyframe(21, 9, {60});
    run.send(21, 8, 60);
}
void replacement_test() {
    Replacement run;
    auto &pacer = run.pacer;
    // Both displays start with a keyframe. The first one crosses the wrap and
    // has 900 bytes.
    require(!run.keyframe(11, 65534, {300, 300, 300}) && !run.keyframe(21, 7, {90}), "nothing to replace");
    run.send(21, 7, 90);
    for (unsigned n = 0; n < 3; ++n)
        run.send(11, uint16_t(65534 + n), 300);
    for (unsigned n = 1; n < 5; ++n) {
        pacer.enqueue(media_packet(11, 900 + n, 250));
        run.send(11, n, 250);
    }
    pacer.enqueue(media_packet(11, 905, 120));
    pacer.enqueue(media_packet(21, 908, 60));
    pacer.enqueue(media_packet(11, 906, 80));

    // Repairs are worth sending until they cost more than another keyframe.
    require(!run.request(21, 7) && !run.request(11, 1, 3) && !pacer.replacing(11), "repairs up to a keyframe");
    require(pacer.queued_bytes() == 260 + 92 + 3 * 252 && pacer.repair_totals().pending_bytes == 840,
            "only the queue counts the two bytes that a repair adds");
    auto refresh = run.request(11, 4);
    require(refresh && refresh->primary == 11 && refresh->dropped == 200 && pacer.replacing(11) &&
                !pacer.replacing(21), "a keyframe costs less than the repairs");
    auto totals = pacer.repair_totals();
    require(totals.discarded_packets == 4 && totals.discarded_bytes == 1000 && totals.pending_bytes == 90 &&
                pacer.queued_bytes() == 60 + 92, "drop everything that waits for one display");
    require(!run.request(11, 1) && !pacer.keyframe_requested(11), "one refresh at a time");
    run.send(22, 0, 92);
    run.send(21, 8, 60);
    require(pacer.empty() && !pacer.queued_bytes(), "the other display continues");

    // The dropped packets leave no gap in the sequence.
    require(!run.keyframe(11, 40, {400, 400}) && !pacer.replacing(11), "keyframe queued");
    const auto first = run.send(11, 5, 400);
    require(!pacer.keyframe_requested(11), "the rest of the keyframe still waits");
    run.send(11, 6, 400);
    require(!pacer.keyframe_requested(11), "the keyframe is on its way");
    for (unsigned n = 1; n < 5; ++n)
        require(!run.request(11, n), "nothing before the keyframe is needed");
    require(pacer.empty(), "no repairs before the keyframe");

    // Reports show that its end is lost and its start has arrived.
    pacer.enqueue(media_packet(11, 0, 100));
    const auto after = run.send(11, 7, 100);
    run.arrived(first, after);
    require(!run.request(11, 5, 3) && pacer.queued_bytes() == 402, "repair only what is lost");
    refresh = pacer.keyframe_requested(11);
    require(refresh && !refresh->dropped && pacer.empty(), "the last keyframe did not arrive");

    // A keyframe replaces older pictures that still wait, and nothing else.
    run.keyframe(11, 0, {50, 50});
    run.send(11, 8, 50);
    pacer.enqueue(media_packet(11, 0, 70));
    pacer.enqueue(media_packet(21, 0, 30));
    require(run.keyframe(11, 0, {60}) == 120, "waiting pictures are dropped");
    run.send(21, 9, 30);
    const auto key = run.send(11, 9, 60);

    // A repair that is lost as well can be repeated at once.
    pacer.enqueue(media_packet(11, 0, 10));
    run.arrived(key - 1, run.send(11, 10, 10));
    pacer.enqueue(media_packet(11, 0, 10));
    run.send(11, 11, 10);
    require(!run.request(11, 9) && !pacer.empty(), "first repair");
    const auto repair = run.send(12, 0, 62);
    require(!run.request(11, 9) && pacer.empty(), "the repair is on its way");
    pacer.enqueue(media_packet(11, 0, 10));
    run.arrived(repair - 1, run.send(11, 12, 10));
    require(!run.request(11, 9) && !pacer.empty(), "the repair is lost");
    const auto again = run.send(12, 1, 62);
    run.arrived(again, again);
    run.now += 1s;
    require(!run.request(11, 9) && pacer.empty(), "the repair has arrived");

    // The sender keeps 4000 packets. Only a keyframe helps after that.
    run.keyframe(21, 0, {500});
    run.send(21, 10, 500);
    for (unsigned n = 0; n < 4000; ++n) {
        pacer.enqueue(media_packet(21, 0, 1));
        run.send(21, 11 + n, 1);
    }
    refresh = run.request(21, 10);
    require(refresh && refresh->primary == 21, "packet no longer kept");
}
void display_order_test() {
    Replacement run;
    run.keyframe(11, 0, {500, 500, 500, 500});
    run.send(11, 0, 500);
    // A small picture passes the rest of a large one.
    run.keyframe(21, 0, {400, 300});
    run.send(21, 0, 400);
    run.send(21, 1, 300);
    run.send(11, 1, 500);
    // A picture that is larger than the rest waits.
    run.pacer.enqueue(media_packet(21, 0, 600));
    run.pacer.enqueue(media_packet(21, 0, 500));
    run.send(11, 2, 500);
    run.send(11, 3, 500);
    run.send(21, 2, 600);
    run.send(21, 3, 500);
    require(run.pacer.empty() && !run.pacer.queued_bytes(), "both pictures have left");
}
void stall_test() {
    Pacer pacer{Time{}};
    pacer.add(11, 12, 121);
    pacer.keyframe(11, std::array{binary(10012)});
    pacer.feedback_log.round_trip(40ms, Time{});
    require(!pacer.stalled(Time{} + 1h) && pacer.probe(Time{} + 1h) == Time::max() && pacer.empty(),
            "nothing is on its way");
    const auto start = Time{} + 10s;
    ArrivalLog arrivals;
    auto send = [&](Time at) {
        pacer.enqueue(media_packet(11, 0, 100));
        require(pacer.probe(at) == Time::max() && get32(pacer.take(at).value().second, 8) == 11, "media first");
    };
    // Reports that take 700 ms still come, so the path is only slow.
    for (int tick = 0; tick < 34; ++tick) {
        const auto at = start + tick * 50ms;
        if (tick >= 14) {
            arrivals.add(uint16_t(tick - 14), at - 20ms);
            pacer.feedback_log.update(arrivals.report(11), at);
            require(!pacer.stalled(at + 49ms), "reports keep coming");
        }
        if (tick < 20)
            send(at);
    }
    require(!pacer.stalled(start + 1h), "every packet is covered");

    // Nothing is covered from here on. The deadline is half a second and the
    // least round trip after the packet.
    const auto last = start + 5s;
    send(last);
    require(!pacer.stalled(last + 540ms) && pacer.stalled(last + 540001us), "reports are overdue");
    require(pacer.probe(last) == last + 540ms && pacer.probe(last + 540ms) == last + 540ms && pacer.empty(),
            "no probe before the deadline");
    std::vector<Time> probes;
    auto now = last + 540001us;
    for (; now < last + 10s; now = pacer.probe(now) + 1us) {
        require(pacer.probe(now) == Time::max(), "a probe is due");
        auto packet = pacer.take(now).value().second;
        require(get32(packet, 8) == 12 && get16(packet, 20) == 20 && pacer.empty(), "repeat the last packet");
        probes.push_back(now);
    }
    require(probes.size() > 25 && probes.size() < 45 && probes[1] - probes[0] == 50001us &&
                probes.end()[-1] - probes.end()[-2] > 700ms, "a longer stall gets fewer probes");
    // The report about a probe covers everything before it.
    arrivals.add(uint16_t(pacer.feedback_log.next_sequence() - 1), now);
    pacer.feedback_log.update(arrivals.report(11), now + 20ms);
    require(!pacer.stalled(now + 1h) && pacer.probe(now + 1h) == Time::max() && pacer.empty(),
            "the stall is over");
}
// Sends queued packets on a simulated clock whose timer wakes late by a fixed
// time. Every original carries 1000 bytes that count toward the pacing rate.
struct LateSender {
    Pacer pacer{Time{}};
    Time now = pacer.due() + 1s;
    std::chrono::microseconds late{};
    // Requests a repair for one original in this many. Zero requests none.
    unsigned loss = 0;
    size_t originals = 0, repairs = 0;
    double credited = 0;
    uint16_t sequence = 0;
    std::vector<size_t> trains;
    std::vector<Time> starts;
    std::vector<Clock::duration> waits;
    // Starts at the default 5 Mb/s.
    LateSender() {
        pacer.add(11, 12, 121);
        // Large enough that repairs never cost more.
        pacer.keyframe(11, std::array{binary(1 << 20)});
    }
    // A round trip under 15 ms before any feedback starts at 18 Mb/s. Two long
    // ones in a row shorten the bursts.
    explicit LateSender(std::chrono::milliseconds rtt) : LateSender() {
        pacer.feedback_log.round_trip(10ms, now);
        pacer.feedback_log.round_trip(rtt, now);
        pacer.feedback_log.round_trip(rtt, now);
    }
    void queue(size_t packets) {
        for (size_t n = 0; n < packets; n++) {
            binary data(1012);
            data[0] = byte(0x80);
            data[1] = byte(127);
            put16(data, 2, sequence++);
            put32(data, 8, 11);
            pacer.enqueue(std::move(data));
        }
    }
    Time wake() const { return now < pacer.due() ? pacer.due() + late : now; }
    void train(ArrivalLog *arrivals = nullptr) {
        now = wake();
        trains.push_back(0);
        starts.push_back(now);
        do {
            auto id = pacer.feedback_log.next_sequence();
            Pacer::Credit credit;
            auto packet = pacer.take(now, &credit).value().second;
            require(credit.payload >= 0 && credit.payload <= packet.size() - 20 && credit.discount >= 0,
                    "late wake credit is bounded by the payload");
            credited += credit.payload + credit.discount;
            trains.back() += packet.size() - 20;
            if (arrivals && id % 5)
                arrivals->add(id, now + 20ms);
            if (get32(packet, 8) == 12) {
                repairs++;
                continue;
            }
            originals++;
            if (loss && originals % loss == 0) {
                auto request = feedback(1, 205, 11, 16);
                put16(request, 12, get16(packet, 2));
                pacer.nack(request, now, 100ms);
            }
        } while (!pacer.empty() && now >= pacer.due());
        if (now < pacer.due())
            waits.push_back(pacer.due() - now);
    }
    void send(size_t packets, ArrivalLog *arrivals = nullptr) {
        credited = 0;
        trains.clear();
        starts.clear();
        waits.clear();
        queue(packets);
        while (!pacer.empty())
            train(arrivals);
    }
    // Sends packets through a link with the given bits per second and applies
    // the feedback once all of them have arrived.
    void deliver(size_t packets, double link) {
        ArrivalLog arrivals;
        auto arrival = now;
        queue(packets);
        while (!pacer.empty()) {
            now = wake();
            auto id = pacer.feedback_log.next_sequence();
            auto packet = pacer.take(now).value().second;
            arrival = std::max(arrival, now) + std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(
                                                   double(packet.size()) * 8 / link));
            arrivals.add(id, arrival);
        }
        now = arrival + 5ms;
        while (arrivals.size())
            pacer.feedback_log.update(arrivals.report(11), now);
    }
    // Queues 90 kB frames for ten seconds when the send budget allows them,
    // starting with full idle credit. Returns the milliseconds of media at the
    // estimate that were still waiting before each frame.
    std::vector<double> capture() {
        SendBudget budget(pacer.feedback_log.kbps, now);
        const auto start = now + 1s;
        std::vector<double> backlog;
        for (int tick = 0; tick < 600; tick++) {
            const auto at = start + tick * 16667us;
            while (!pacer.empty() && wake() <= at)
                train();
            if (pacer.empty())
                now = std::max(now, at);
            if (budget.poll(at))
                continue;
            backlog.push_back(1000. * pacer.queued_bytes() / estimate());
            queue(90);
            budget.spend(90000, at);
        }
        return backlog;
    }
    // Bytes per second.
    double estimate() const { return pacer.feedback_log.kbps * 125.; }
    size_t largest() const { return *std::ranges::max_element(trains); }
    auto shortest_wait() const { return *std::ranges::min_element(waits); }
    // Bytes per second from the first train to the start of the last one.
    double rate() const {
        auto bytes = std::accumulate(trains.begin(), trains.end() - 1, size_t(0));
        return double(bytes) / std::chrono::duration<double>(starts.back() - starts.front()).count();
    }
};
void late_wake_test() {
    LateSender first, second;
    require(first.pacer.due() == Time{} && second.pacer.due() == Time{}, "synthetic origin");
    for (auto *run : {&first, &second}) {
        run->late = 2ms;
        run->deliver(400, 4e6);
        run->send(200);
    }
    require(first.estimate() == second.estimate() && first.starts == second.starts &&
                first.trains == second.trains, "repeatable pacing with feedback");
    LateSender wan(240ms);
    auto pace = wan.pacer.feedback_log.pacing();
    const double allowance = pace.bps / 8 * .005;
    require(double(pace.burst_bytes) < allowance, "long path burst is shorter than a late wake");
    wan.send(600);
    require(wan.credited == 0, "punctual trains have no credit");
    const auto punctual = wan.trains;
    const auto train = wan.largest();
    const auto wait = wan.shortest_wait();
    require(train < pace.burst_bytes + 1000, "punctual train");
    // These wakes slow the pacer but leave it faster than the estimate.
    wan.late = 2ms;
    wan.now += 1s;
    wan.send(600);
    require(wan.trains == punctual && wan.rate() > wan.estimate(), "no credit while on schedule");
    // Without credit, these would hold media to about 80% of the estimate.
    wan.late = 5ms;
    wan.now += 1s;
    wan.send(600);
    require(wan.credited > 0, "late wake credit recorded");
    require(wan.trains.front() == train, "idle time adds no credit");
    require(wan.rate() > wan.estimate() && wan.rate() < 1.06 * wan.estimate(),
            "late wakes keep up with the estimate");
    wan.late = 20ms;
    wan.now += 1s;
    wan.send(600);
    require(wan.largest() > train && double(wan.largest()) < allowance + 1000,
            "credit after a stall is bounded");
    require(2 * wan.shortest_wait() + 1us >= wait, "trains stay apart after a stall");

    LateSender lan(10ms);
    lan.send(700);
    const auto usual = lan.trains;
    lan.late = 2ms;
    lan.now += 1s;
    lan.send(700);
    require(usual.size() > 2 && lan.trains == usual, "long bursts already allow for late wakes");

    // Loss without a deep queue limits bursts. Late wakes must not extend them.
    LateSender shallow(240ms);
    ArrivalLog arrivals;
    shallow.send(200, &arrivals);
    shallow.now += 50ms;
    shallow.pacer.feedback_log.update(arrivals.report(11), shallow.now);
    require(shallow.pacer.feedback_log.cuts().loss == 1, "loss cut");
    pace = shallow.pacer.feedback_log.pacing();
    shallow.now += 1s;
    shallow.send(1500);
    const auto limited = shallow.trains;
    const auto spacing = shallow.shortest_wait();
    shallow.late = 2ms;
    shallow.now += 1s;
    shallow.send(1500);
    require(limited.size() > 2 && shallow.trains == limited && shallow.largest() < pace.burst_bytes + 1000,
            "shallow queue trains stay the same");
    require(shallow.rate() > shallow.estimate() && shallow.rate() < 1.06 * shallow.estimate(),
            "shorter waits keep up with the estimate");
    shallow.late = 20ms;
    shallow.now += 1s;
    shallow.send(1500);
    require(shallow.trains == limited && shallow.shortest_wait() < spacing &&
                2 * shallow.shortest_wait() + 1us >= spacing,
            "at least half the wait remains");

    // A late train ends with a single packet. A new frame can arrive before
    // that packet's debt clears. It cannot inherit the previous frame's credit.
    shallow.now += 1s;
    const auto packets = limited.front() / 1000;
    shallow.send(packets + 1);
    shallow.send(packets - 1);
    require(shallow.waits.size() == 1 && shallow.shortest_wait() == spacing,
            "empty queue discards unused credit even across short gaps");

    // Idle credit and repairs must not leave a lasting backlog.
    shallow.late = 2ms;
    shallow.loss = 33;
    const auto backlog = shallow.capture();
    require(shallow.repairs > 500, "repairs share the pacer");
    require(*std::max_element(backlog.begin() + backlog.size() / 2, backlog.end()) < 50,
            "late wakes and repairs leave no lasting backlog");
}
void lan_start_test() {
    // These keyframes need three trains. Each must give the estimator a receive
    // rate, so that the next small frame raises the estimate.
    for (size_t packets : {270, 290, 370})
        for (double link : {250e6, 500e6, 1e9})
            for (auto late : {0us, 2000us}) {
                LateSender sender(10ms);
                sender.late = late;
                sender.deliver(packets, link);
                sender.now += 500ms;
                sender.deliver(1, link);
                require(sender.estimate() * 8 > 20e6, "first keyframe measures the receive rate");
            }

    // Between the two limits, trains stay at 63 kB as the rate rises.
    LateSender slow;
    slow.deliver(130, 1e9);
    slow.now += 500ms;
    slow.deliver(1, 1e9);
    const auto pace = slow.pacer.feedback_log.pacing().bps / 8;
    require(pace * .040 > 64000 && pace * .022 < 62000, "rate between the train limits");
    slow.now += 1s;
    slow.send(200);
    require(slow.trains.front() == 63000 && slow.largest() == 63000, "smaller trains keep their size");
}
void late_rate_change_test() {
    LateSender sender(240ms);
    ArrivalLog arrivals;
    sender.send(200, &arrivals);
    sender.now += 100ms;
    sender.queue(200);
    sender.train();
    // At the old estimate the next packet is late. At the new one it is early.
    const auto before = sender.estimate();
    sender.now += std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>((sender.trains.back() + 1000) / (1.03 * .95 * before)));
    sender.pacer.feedback_log.update(arrivals.report(11), sender.now);
    require(sender.estimate() < .92 * before, "estimate falls by a tenth");
    sender.train();
    require(sender.trains.back() > sender.pacer.feedback_log.pacing().burst_bytes + 1000,
            "time before a cut counts at the old estimate");
}
void compound_feedback() {
    using namespace arc::rtp;
    FeedbackInbox inbox;
    auto rr = feedback(0, 201, 0, 12);
    auto nack = feedback(1, 205, 200, 16);
    auto pli = feedback(1, 206, 300, 12);
    binary compound = rr;
    compound.insert(compound.end(), nack.begin(), nack.end());
    compound.insert(compound.end(), pli.begin(), pli.end());
    auto control = [&] { return rtc::make_message(compound.begin(), compound.end(), rtc::Message::Control); };
    rtc::message_vector datagrams{control(), rtc::make_message(pli.begin(), pli.end())};
    inbox.incoming(datagrams, {});
    auto parts = inbox.take();
    require(parts.size() == 2 && parts[0].packet == nack && parts[1].packet == pli,
            "compound feedback order");
    require(datagrams.size() == 2 && *datagrams[0] == rr && *datagrams[1] == pli, "RTP and report preserved");
    auto padded = pli;
    padded.resize(16);
    padded[0] |= byte{0x20};
    padded.back() = byte{4};
    put16(padded, 2, 3);
    require(KeyframeRequests(300).accept(padded), "padded picture loss indication");
    compound.insert(compound.end(), padded.begin(), padded.end());
    datagrams = {control()};
    inbox.incoming(datagrams, {});
    require(inbox.take().size() == 3 && datagrams.size() == 1 && *datagrams[0] == rr,
            "compound with padded final feedback");
    compound.back() = byte{0};
    datagrams = {control()};
    inbox.incoming(datagrams, {});
    require(inbox.take().empty() && datagrams.empty(), "invalid padding rejects entire compound");
    compound.pop_back();
    datagrams = {control()};
    inbox.incoming(datagrams, {});
    require(inbox.take().empty() && datagrams.empty(), "partial compound feedback");
}
void padded_feedback() {
    // A run of small deltas with RTCP padding, as emitted by the reference receiver.
    for (unsigned count : {1u, 3u, 4u}) {
        auto n = 22 + count;
        auto length = (n + 3) & ~3u;
        auto report = feedback(15, 205, 100, length);
        report[0] |= byte{0x20};
        put16(report, 12, 65535);
        put16(report, 14, count);
        put16(report, 20, 0x2000 | count);
        std::fill_n(report.begin() + 22, count, byte{4});
        report.back() = byte(length - n);
        require(rtcp_kind(report) == 0x8fcd, "dispatch padded transport feedback");
        auto samples = decode_twcc(report);
        require(samples.size() == count && samples.back().received_ticks == 4 * count &&
                    samples.back().sequence == uint16_t(65535 + count - 1),
                "padded transport feedback across wrap");
        report.back() = byte(length - n + 1);
        require(decode_twcc(report).empty(), "padding cannot supply a missing delta");
        report.back() = byte{0};
        require(decode_twcc(report).empty(), "zero padding count");
        report.back() = byte{255};
        require(decode_twcc(report).empty(), "padding outside the packet");
    }
}
void feedback_test() {
    Time t = Time{} + 120s;
    ArrivalLog log;
    log.add(65534, t);
    log.add(0, t + 100ms);
    log.add(1, t + 90ms);
    log.add(0, t + 150ms);
    auto report = log.report(100);
    auto samples = decode_twcc(report);
    require(samples.size() == 4 && samples[1].sequence == 65535 && !samples[1].received_ticks &&
                samples[2].sequence == 0,
            "TWCC wrap and gap");
    require(*samples[2].received_ticks - *samples[0].received_ticks == 400 &&
                *samples[3].received_ticks - *samples[2].received_ticks == -40,
            "arrival deltas");
    for (size_t i = 0; i < report.size(); i++)
        require(decode_twcc(Bytes(report).first(i)).empty(), "truncated feedback");
    put16(report, 20, 0);
    require(decode_twcc(report).empty(), "invalid status chunk");
    log.add(0, t + 1s);
    require(log.size() == 0, "old feedback");
    log.add(65535, t + 110ms);
    auto correction = decode_twcc(log.report(100));
    require(correction.size() == 3 && correction.front().sequence == 65535 &&
                correction.front().received_ticks && correction.back().sequence == 1 && !log.size(),
            "late acknowledgment");
    History history;
    binary packet(13);
    packet[0] = byte{0x80};
    packet[1] = byte{127};
    packet[12] = byte{0x65};
    for (int n = 0; n < 4001; n++) {
        put16(packet, 2, 61536 + n);
        history.remember(packet, 9000 + n);
    }
    require(history.next() == 4001 && !history.position(61535) && !history.position(1), "never sent");
    require(history.position(61536) == 0 && !history.find(0) && history.find(1), "history bound");
    const auto position = history.position(65535).value();
    require(position == 3999 && history.find(position)->copy == 12999, "position across wrap");
    auto repair = history.prepare(position, 200, 121);
    require(get16(repair, 2) == 0 && get16(repair, 12) == 65535 && get32(repair, 8) == 200 &&
                repair.back() == byte{0x65}, "RTX across wrap");
    history.repaired(position, 20000, t);
    require(history.find(position)->copy == 20000 && history.find(position)->repaired == t &&
                get16(history.prepare(position, 200, 121), 2) == 1, "newest copy of a packet");
    packet[0] = byte{0x90};
    require(!Packet::parse(packet), "truncated extension");
    packet[0] = byte{0xa0};
    require(!Packet::parse(packet), "invalid padding");
}
void malformed_media() {
    unsigned losses = 0;
    Reorder r;
    r.output = [](Frame) { throw std::runtime_error("invalid H.264 accepted"); };
    r.lost = [&] { ++losses; };
    r.nack = [](uint16_t) { throw std::runtime_error("unexpected hole"); };
    Time t{};
    r.insert(0, 0, false, binary{byte{0x7c}, byte{0x85}, byte{1}}, t);
    r.insert(1, 0, true, binary{byte{0x7c}, byte{0x41}, byte{1}}, t);
    r.insert(2, 1, true, binary{byte{0x78}, byte{0}, byte{1}, byte{0x7c}}, t);
    r.insert(3, 2, true, binary{byte{0xe5}, byte{1}}, t);
    r.poll(t + 1s, 10ms);
    require(losses == 3, "fragment header, nested STAP and forbidden bit");
}
void video_recovery() {
    KeyframeRequests requests(100);
    auto pli = feedback(1, 206, 100, 12);
    require(requests.accept(pli) && !requests.accept(feedback(1, 206, 101, 12)), "PLI source");
    auto fir = feedback(4, 206, 0, 28);
    put32(fir, 12, 101);
    put32(fir, 20, 100);
    fir[24] = byte{255};
    require(requests.accept(fir) && !requests.accept(fir), "FIR source and repeat");
    put32(fir, 8, 101);
    fir[24] = byte{0};
    require(requests.accept(fir), "FIR sequence wrap");
    fir.pop_back();
    require(!requests.accept(fir), "FIR truncation");

    auto bytes = [](std::initializer_list<unsigned> list) {
        binary out;
        for (auto n : list)
            out.push_back(byte(n));
        return out;
    };
    auto hevc = VideoCodec::HEVC, av1 = VideoCodec::AV1;
    auto decode = [](VideoCodec codec, std::initializer_list<Bytes> payloads) {
        return assemble(codec, 42, {payloads.begin(), payloads.size()});
    };
    auto aggregated = bytes({96, 1, 0, 3, 64, 1, 1, 0, 3, 66, 1, 2});
    auto a = bytes({98, 1, 0x93, 3}), b = bytes({98, 1, 19, 4}), c = bytes({98, 1, 0x53, 5});
    auto multi = decode(hevc, {aggregated, a, b, c});
    require(multi && multi->key && multi->data == bytes({0, 0, 0, 1, 64, 1, 1,  0, 0, 0, 1, 66,
                                                         1, 2, 0, 0, 0,  1, 38, 1, 3, 4, 5}),
            "HEVC AP and FU");
    require(!decode(hevc, {a, aggregated}) && !decode(hevc, {a, bytes({98, 2, 0x53, 1})}) &&
                !decode(hevc, {bytes({96, 1, 0, 10, 1})}) && !decode(hevc, {b, c}),
            "HEVC incomplete unit");
    auto first = bytes({0x68, 2, 8, 7, 48, 1}), middle = bytes({0xd0, 2}), last = bytes({0x90, 3});
    auto sequence = decode(av1, {first, middle, last});
    require(sequence && sequence->key && sequence->data == bytes({10, 1, 7, 50, 3, 1, 2, 3}),
            "AV1 fragmented aggregation");
    auto lengths = decode(av1, {bytes({0, 2, 8, 7, 3, 52, 32, 1})});
    require(lengths && lengths->data == bytes({10, 1, 7, 54, 32, 1, 1}),
            "AV1 explicit lengths and extension");
    require(!decode(av1, {first, middle}) && !decode(av1, {last}) && !decode(av1, {bytes({0x20, 1, 8})}) &&
                !decode(av1, {bytes({0, 0x80})}) && !decode(av1, {bytes({0x10, 50, 2, 1})}),
            "AV1 missing or malformed elements");
    for (auto codec : {hevc, av1}) {
        auto parts = codec == hevc ? std::array{a, b, c} : std::array{first, middle, last};
        Reorder stream(codec);
        unsigned nacks = 0, frames = 0, losses = 0;
        stream.nack = [&](uint16_t seq) {
            require(seq == 0, "missing packet at wrap");
            ++nacks;
        };
        stream.lost = [&] { ++losses; };
        stream.output = [&](Frame frame) {
            require(frame.timestamp == 42 && frame.key, "recovered frame");
            ++frames;
        };
        Time t{};
        stream.insert(65535, 42, false, parts[0], t);
        stream.insert(1, 42, true, parts[2], t);
        stream.poll(t, 10ms);
        require(!frames && nacks == 1, "hold fragment gap");
        require(stream.due() == t + 15ms, "wake for first retry");
        stream.insert(0, 42, false, parts[1], t + 2ms);
        stream.poll(t + 3ms, 10ms);
        require(frames == 1 && !losses, "repair video");
        require(stream.due() == Time::max(), "cancel retry on repair");
        stream.insert(2, 43, false, parts[0], t + 4ms);
        stream.poll(t + 40ms, 10ms);
        require(frames == 1 && !losses && stream.pending() == 1, "silence alone cannot expire a frame");
        stream.insert(3, 43, true, codec == hevc ? aggregated : bytes({0x10, 48, 9}), t + 41ms);
        stream.poll(t + 42ms, 10ms);
        require(frames == 1 && losses == 1 && stream.pending() == 0, "no trailing partial frame");
    }
}
void reorder_boundaries() {
    Reorder queue;
    std::vector<uint32_t> shown;
    unsigned losses = 0;
    std::vector<uint16_t> holes;
    queue.nack = [&](uint16_t seq) { holes.push_back(seq); };
    unsigned stuck = 0;
    queue.lost = [&] { ++losses; };
    queue.stuck = [&] { ++stuck; };
    queue.output = [&](Frame frame) { shown.push_back(frame.timestamp); };
    Time now{};
    const binary first{byte{0x7c}, byte{0x85}, byte{0x80}}, last{byte{0x7c}, byte{0x45}, byte{2}};
    const binary start{byte{0x7c}, byte{0x81}, byte{0x80}}, end{byte{0x7c}, byte{0x41}, byte{2}};
    const binary single{byte{0x61}, byte{3}};

    // Two frame ends are missing at the wrap. Repair the later one first.
    queue.insert(65534, 10, false, first, now);
    queue.insert(0, 20, false, start, now);
    queue.insert(2, 30, true, single, now);
    queue.poll(now, 10ms);
    require(holes == std::vector<uint16_t>{65535, 1} && shown.empty(), "marker gaps across wrap");
    queue.insert(1, 20, true, end, now + 1ms);
    queue.poll(now + 1ms, 10ms);
    require(shown.empty() && queue.pending() == 4, "hold repaired frame behind earlier gap");
    queue.insert(65535, 10, true, last, now + 2ms);
    queue.poll(now + 2ms, 10ms);
    require(!losses && shown == std::vector<uint32_t>{10, 20, 30} && !queue.pending(),
            "release repaired frames in timestamp order");

    // On LAN a perfectly valid train can pause for more than three RTTs.
    queue.insert(3, 60, false, start, now + 40ms);
    queue.poll(now + 55ms, 1ms);
    queue.insert(4, 60, true, end, now + 56ms);
    queue.poll(now + 56ms, 1ms);
    require(!losses && shown.size() == 4 && shown.back() == 60, "slow LAN frame tail");

    // A missing marker can be a sequence gap between two timestamps.
    queue.insert(5, 70, false, start, now + 60ms);
    queue.insert(7, 80, true, single, now + 70ms);
    queue.poll(now + 70ms, 1ms);
    queue.poll(now + 74ms, 1ms);
    require(!losses && holes.back() == 6 && shown.size() == 4, "tail repair still outstanding");
    queue.insert(6, 70, true, end, now + 75ms);
    queue.poll(now + 75ms, 1ms);
    require(!losses && shown.size() == 6 && shown[4] == 70 && shown[5] == 80, "recovered tail");

    // A picture after a missing one waits, however long the repair takes.
    queue.insert(9, 90, true, single, now + 100ms);
    queue.poll(now + 100ms, 10ms);
    queue.poll(now + 1099ms, 10ms);
    require(!stuck && queue.due() == now + 1100ms, "a repair has a second");
    queue.poll(now + 3s, 10ms);
    require(stuck == 1 && holes.back() == 8 && shown.size() == 6 && queue.pending() == 1, "hold the next frame");
    queue.insert(8, 85, true, single, now + 3001ms);
    queue.poll(now + 3001ms, 10ms);
    require(!losses && shown.size() == 8 && shown[6] == 85 && shown[7] == 90, "a late repair still helps");

    // A complete keyframe needs nothing before it. Pictures follow it as usual.
    holes.clear();
    queue.insert(11, 100, true, single, now + 4s);
    queue.insert(13, 110, false, first, now + 4s);
    queue.insert(15, 120, true, single, now + 4s);
    queue.poll(now + 4s, 10ms);
    require(holes == std::vector<uint16_t>{12, 14} && shown.size() == 8,
            "request the keyframe and what may be its beginning");
    queue.insert(14, 110, true, last, now + 4001ms);
    queue.poll(now + 4001ms, 10ms);
    require(!losses && shown.size() == 10 && shown[8] == 110 && shown[9] == 120 && !queue.pending() &&
                queue.due() == Time::max(), "continue at the keyframe");

    // The sender replaced the rest of a picture. No packet is missing.
    queue.insert(16, 130, false, start, now + 5s);
    queue.insert(17, 140, false, first, now + 5s);
    queue.poll(now + 5s, 10ms);
    require(queue.pending() == 2 && queue.due() == Time::max(), "nothing to repair");
    queue.insert(18, 140, true, last, now + 5001ms);
    queue.poll(now + 5001ms, 10ms);
    require(!losses && holes.size() == 2 && shown.size() == 11 && shown.back() == 140 && !queue.pending(),
            "drop the unfinished picture");

    // The first of two complete keyframes keeps the pictures between them.
    queue.insert(20, 150, false, first, now + 6s);
    queue.insert(21, 150, true, last, now + 6s);
    queue.insert(22, 160, true, single, now + 6s);
    queue.insert(23, 170, false, first, now + 6s);
    queue.insert(24, 170, true, last, now + 6s);
    queue.poll(now + 6s, 10ms);
    require(!losses && shown.size() == 14 && shown[11] == 150 && shown[12] == 160 && shown[13] == 170,
            "drop no more than needed");
}
void slice_recovery() {
    // Drop a complete leading slice. The next NAL still has an intra type
    // and a valid RTP marker. Only its slice header reveals the damage.
    for (auto codec : {VideoCodec::H264, VideoCodec::HEVC}) {
        bool hevc = codec == VideoCodec::HEVC;
        binary first = hevc ? binary{byte{0x26}, byte{1}, byte{0x80}}
                            : binary{byte{0x65}, byte{0x88}};
        auto later = first;
        later.back() = byte{7};
        require(key_part(codec, first) == KeyPart::Start && key_part(codec, later) == KeyPart::Other &&
                    key_part(codec, Bytes(first).first(first.size() - 1)) == KeyPart::None,
                "slices of a keyframe");
        for (bool unmarked : {false, true}) {
            for (bool repair : {false, true}) {
                Reorder queue(codec);
                std::vector<uint32_t> shown;
                queue.nack = [](uint16_t seq) { require(seq == 0, "missing leading slice at wrap"); };
                queue.lost = [] { throw std::runtime_error("no damaged picture"); };
                queue.output = [&](Frame frame) { shown.push_back(frame.timestamp); };
                queue.insert(65535, 10, !unmarked, first, Time{});
                queue.insert(1, 20, true, later, Time{});
                queue.poll(Time{}, 10ms);
                if (repair)
                    queue.insert(0, 20, false, first, Time{} + 1ms);
                for (int tick : {15, 30, 45, 60, 90, 130})
                    queue.poll(Time{} + std::chrono::milliseconds(tick), 10ms);
                bool delivered = !shown.empty() && shown.back() == 20;
                require(delivered == repair && queue.pending() == (repair ? 0u : 1u + unmarked),
                        "leading slice required after loss");
                queue.insert(2, 30, false, first, Time{} + 140ms);
                queue.insert(3, 30, true, later, Time{} + 140ms);
                queue.poll(Time{} + 140ms, 10ms);
                require(shown.back() == 30 && !queue.pending(), "resume on complete multi-slice keyframe");
            }
        }
        // Aggregated and fragmented slices carry the same header bit.
        for (bool complete : {false, true}) {
            auto &slice = complete ? first : later;
            const auto part = complete ? KeyPart::Start : KeyPart::Other;
            binary aggregate = hevc ? binary{byte{96}, byte{1}} : binary{byte{24}};
            for (auto &unit : {slice, later}) {
                aggregate.push_back(byte{});
                aggregate.push_back(byte(unit.size()));
                aggregate.insert(aggregate.end(), unit.begin(), unit.end());
            }
            std::array<Bytes, 1> one{aggregate};
            auto key = assemble(codec, 42, one);
            require(key && key->key && key->picture_start == complete && key_part(codec, aggregate) == part,
                    "aggregated intra slices");
            auto start = hevc ? binary{byte{98}, byte{1}, byte{0x93}, slice.back()}
                              : binary{byte{0x7c}, byte{0x85}, slice.back()};
            auto end = hevc ? binary{byte{98}, byte{1}, byte{0x53}, byte{0x80}}
                            : binary{byte{0x7c}, byte{0x45}, byte{0x80}};
            std::array<Bytes, 2> parts{start, end};
            key = assemble(codec, 42, parts);
            require(key && key->key && key->picture_start == complete && key_part(codec, start) == part &&
                        key_part(codec, end) == KeyPart::Other, "fragmented intra slice");
        }
        const binary delta = hevc ? binary{byte{2}, byte{1}, byte{0x80}} : binary{byte{0x41}, byte{0x80}};
        const binary middle = hevc ? binary{byte{98}, byte{1}, byte{0x81}, byte{0x80}}
                                   : binary{byte{0x7c}, byte{0x81}, byte{0x80}};
        const binary parameters = hevc ? binary{byte{0x42}, byte{1}, byte{0x80}} : binary{byte{0x67}, byte{0x80}};
        for (auto &other : {delta, middle, parameters})
            require(key_part(codec, other) == KeyPart::None, "no part of a keyframe");
    }
    require(key_part(VideoCodec::AV1, binary{byte{0x68}, byte{2}}) == KeyPart::Start &&
                key_part(VideoCodec::AV1, binary{byte{0xd0}, byte{2}}) == KeyPart::None,
            "start of an AV1 sequence");
}
void video_receiver() {
    const Time t{};
    ArrivalLog arrivals;
    std::vector<binary> control;
    std::vector<uint32_t> shown;
    unsigned skipped = 0, losses = 0;
    VideoRoute route{10, 96, VideoRoute::Repair{11, 97}};
    auto send = [&](binary message) { control.push_back(std::move(message)); };
    auto output = [&](Frame frame) { shown.push_back(frame.timestamp); };
    VideoReceiver receiver(route, VideoCodec::H264, 42, arrivals, t, send, output);
    receiver.skipped = [&](const Frame &) { ++skipped; };
    receiver.lost = [&] { ++losses; };
    binary key{byte{0x65}, byte{1}}, delta{byte{0x41}, byte{2}};
    auto put = [&](uint16_t seq, uint32_t stamp, Bytes payload, Time time) {
        receiver.receive({seq, stamp, 10, 96, true, seq, payload}, time);
    };
    receiver.receive({1, 0, 10, 97, true, 1, key}, t);
    receiver.receive({2, 0, 11, 96, true, 2, key}, t);
    receiver.receive({3, 0, 12, 96, true, 3, key}, t);
    require(!arrivals.size() && !receiver.pending(), "reject cross-track RTP");
    receiver.receive({4, 0, 11, 97, false, 4, {}}, t);
    require(arrivals.size() == 1 && !receiver.pending(), "acknowledge transport padding");
    put(65531, 1, delta, t);
    receiver.poll(t);
    require(shown.empty() && skipped == 1 && control.size() == 1 && rtcp_kind(control[0]) == 0x81ce &&
                get32(control[0], 4) == 42 && get32(control[0], 8) == 10, "initial keyframe request");
    put(65532, 2, delta, t + 10ms);
    receiver.poll(t + 499ms);
    require(skipped == 2 && control.size() == 1, "throttle repeated PLI");
    receiver.poll(t + 500ms);
    require(control.size() == 2 && control.front() == control.back(), "retry PLI during silence");
    put(65533, 3, key, t + 510ms);
    put(1, 7, delta, t + 511ms);
    receiver.poll(t + 512ms);
    auto &nack = control.back();
    require(shown == std::vector<uint32_t>{3} && control.size() == 3 && nack.size() == 16 &&
                rtcp_kind(nack) == 0x81cd && get32(nack, 4) == 42 && get32(nack, 8) == 10 &&
                get16(nack, 12) == 65534 && get16(nack, 14) == 3, "one wrapped NACK bitmask");
    binary repair{byte{0xff}, byte{0xff}, byte{0x41}, byte{3}};
    receiver.receive({500, 5, 11, 97, true, 8, repair}, t + 520ms);
    receiver.poll(t + 617ms);
    require(receiver.repairs() == 1 && get16(control.back(), 14) == 2, "exclude repaired packet from retry");
    put(0, 6, delta, t + 620ms);
    put(65534, 4, delta, t + 621ms);
    receiver.poll(t + 622ms);
    require(shown == std::vector<uint32_t>({3, 4, 5, 6, 7}) && !receiver.pending(), "ordered RTX delivery");
    control.clear();
    receiver.poll(t + 1s);
    require(control.size() == 1 && rtcp_kind(control.front()) == 0x80cf, "keyframe cancels PLI retry");

    binary invalid{byte{0x80}, byte{1}};
    put(2, 8, invalid, t + 1100ms);
    put(3, 9, delta, t + 1101ms);
    put(4, 10, key, t + 1102ms);
    receiver.poll(t + 1103ms);
    require(losses == 1 && skipped == 3 && shown.size() == 6 && shown.back() == 10 &&
                control.size() == 2 && rtcp_kind(control.back()) == 0x81ce, "resume only on keyframe");
    receiver.request_keyframe(t + 1200ms);
    put(5, 11, delta, t + 1201ms);
    receiver.poll(t + 1202ms);
    require(skipped == 4 && shown.size() == 6 && control.size() == 3, "decoder refresh request");

    // Replacing a track starts a new sequence space and drops the old repair mapping.
    VideoReceiver replacement({10, 96, {}}, VideoCodec::H264, 43, arrivals, t, send, output);
    replacement.receive({501, 5, 11, 97, true, 9, repair}, t);
    replacement.receive({1, 100, 10, 96, true, {}, key}, t);
    replacement.poll(t);
    require(!replacement.repairs() && shown.back() == 100, "fresh track without RTX or TWCC");
    control.clear();
    replacement.receive({4001, 200, 10, 96, true, {}, delta}, t);
    replacement.poll(t);
    require(control.size() == 1 && control[0].size() == 12 + 236 * 4 &&
                rtcp_content(control[0]).size() == control[0].size() &&
                get16(control[0], 12) == 2 && get16(control[0], 14) == 65535 &&
                get16(control[0], control[0].size() - 2) == 7, "bounded feedback for 3999 missing packets");

    // A sender may have dropped a packet without saying so. After a second the
    // receiver asks for a keyframe and still accepts the repair.
    VideoReceiver patient(route, VideoCodec::H264, 44, arrivals, t, send, output);
    auto pictures = [&] {
        return std::ranges::count_if(control, [](const binary &message) { return rtcp_kind(message) == 0x81ce; });
    };
    patient.receive({1, 300, 10, 96, true, {}, key}, t);
    patient.receive({3, 302, 10, 96, true, {}, delta}, t);
    for (auto time = t; time < t + 1s; time = patient.due())
        patient.poll(time);
    require(shown.back() == 300 && !pictures(), "repairs have a second");
    for (auto time = t + 1s; time < t + 2s; time += 10ms)
        patient.poll(time);
    require(pictures() == 2 && patient.pending() == 1, "ask for a keyframe twice a second");
    patient.receive({2, 301, 10, 96, true, {}, delta}, t + 2s);
    patient.poll(t + 2s);
    require(pictures() == 2 && shown.back() == 302 && !patient.pending(), "no keyframe needed any more");
    patient.poll(t + 3s);
    require(pictures() == 2, "a picture cancels the request");
}

// The repair arrives after two requests, or only after a long outage.
void recovery(bool outage) {
    int frames = 0;
    std::vector<int64_t> requests;
    std::optional<int64_t> stuck;
    Time t{}, now = t + 2ms;
    binary first{byte{0x7c}, byte{0x85}, byte{1}}, middle{byte{0x7c}, byte{0x05}, byte{2}},
        last{byte{0x7c}, byte{0x45}, byte{3}};
    Reorder r;
    r.nack = [&](uint16_t seq) {
        require(seq == 65535, "wrong NACK");
        requests.push_back((now - t) / 1ms);
    };
    r.lost = [] { throw std::runtime_error("nothing is given up"); };
    r.stuck = [&] { stuck = stuck.value_or((now - t) / 1ms); };
    r.output = [&](Frame f) {
        frames++;
        require(f.key, "expected keyframe");
        if (f.timestamp == 100)
            require(f.data == binary{byte{}, byte{}, byte{}, byte{1}, byte{0x65}, byte{1}, byte{2}, byte{3}},
                    "reassembled payload");
    };
    r.insert(65534, 100, false, first, t);
    r.insert(0, 100, true, last, now);
    r.poll(now, 10ms);
    now = t + 16ms;
    r.poll(now, 10ms);
    require(requests.size() == 1 && !frames, "wait for repair");
    for (; r.due() < t + (outage ? 1900ms : 30ms); r.poll(now, 10ms))
        now = r.due();
    require(requests == (outage ? std::vector<int64_t>{2, 17, 32, 47, 77, 137, 257, 497, 977, 1477}
                                : std::vector<int64_t>{2, 17}),
            "requests follow each other quickly and then back off");
    require(outage ? stuck == 1002 : !stuck, "the repair is stuck after a second");
    require(!frames && r.pending() == 2, "keep what arrived");
    now += 1ms;
    r.insert(65535, 100, false, middle, now);
    r.poll(now, 10ms);
    require(frames == 1 && !r.pending() && r.due() == Time::max(), "repaired keyframe");
    r.insert(65535, 100, false, middle, now);
    r.insert(0, 100, true, last, now + 1ms);
    r.poll(now + 1ms, 10ms);
    require(frames == 1 && !r.pending(), "duplicate repair");
    r.insert(1, 200, false, first, now + 10ms);
    for (int n = 2; n < 10; n++) {
        r.insert(n, 200, false, middle, now + n * 10ms);
        r.poll(now + n * 10ms, 10ms);
    }
    r.insert(10, 200, true, last, now + 100ms);
    r.poll(now + 101ms, 10ms);
    require(frames == 2, "long progressing keyframe");
}
} // namespace
int main(int argc, char **argv) try {
    require(argc == 2, "fixture path");
    contracts(argv[1]);
    budget_test();
    report_test();
    pacing_test();
    reserve_test();
    replacement_test();
    hidden_source_test();
    display_order_test();
    stall_test();
    late_wake_test();
    lan_start_test();
    late_rate_change_test();
    reorder_boundaries();
    compound_feedback();
    padded_feedback();
    feedback_test();
    malformed_media();
    video_recovery();
    slice_recovery();
    video_receiver();
    recovery(false);
    recovery(true);
    std::cout << "Protocol, budget, TWCC, history, repair and keyframe replacement passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
