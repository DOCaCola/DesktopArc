// SPDX-License-Identifier: MPL-2.0
#include "pacer.hpp"
#include <iostream>
#include <mutex>
#include <thread>

namespace {
using namespace arc;
using namespace arc::rtp;
using Track = std::shared_ptr<rtc::Track>;
using Type = rtc::Description::Type;

void require(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

template <class Predicate> void until(const char *stage, Predicate ready) {
    auto limit = Clock::now() + 10s;
    while (!ready()) {
        require(Clock::now() < limit, stage);
        std::this_thread::sleep_for(1ms);
    }
}

struct Wire : rtc::MediaHandler {
    std::mutex lock;
    std::deque<std::pair<Time, rtc::message_ptr>> queue;
    std::array<Track, 2> tracks;
    void incoming(rtc::message_vector &data, const rtc::message_callback &) override {
        auto arrival = Clock::now();
        std::lock_guard guard(lock);
        for (auto &packet : data)
            queue.emplace_back(arrival, std::move(packet));
        data.clear();
    }
    auto take() {
        std::lock_guard guard(lock);
        return std::exchange(queue, {});
    }
};

struct Endpoint {
    std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    Pacer pacer;
    ArrivalLog arrivals;
    std::array<Reorder, 2> buffers;
    std::array<unsigned, 2> shown{};
    unsigned local, remote;
    bool acked = false;
    unsigned repairs = 0;
    std::set<unsigned> ids;
    explicit Endpoint(unsigned base, unsigned other) : local(base), remote(other) {
        for (unsigned i = 0; i < 2; ++i) {
            pacer.add(local + i, local + 100 + i, 121);
            buffers[i].nack = [this, i](uint16_t seq) {
                require(seq == 65535 && i == 0, "NACK on wrong display");
                auto message = feedback(1, 205, remote + i, 16);
                put16(message, 12, seq);
                require(wire->tracks[i]->send(std::move(message)), "NACK");
            };
            buffers[i].lost = [] { throw std::runtime_error("unexpected loss"); };
            buffers[i].output = [this, i](Frame frame) {
                binary expected{byte{},     byte{},           byte{},   byte{1},
                                byte{0x65}, byte(remote + i), byte{22}, byte{33}};
                require(frame.key && frame.data == expected && ++shown[i] == 1,
                        "display mix-up or duplicate");
            };
        }
    }
    void enqueue() {
        std::array<std::array<binary, 3>, 2> frames;
        for (unsigned i = 0; i < 2; i++) {
            for (unsigned n = 0; n < 3; n++) {
                // Identical timestamps and sequence numbers on both displays.
                auto &p = frames[i][n];
                p.resize(15);
                p[0] = byte{0x80};
                p[1] = byte(n == 2 ? 255 : 127);
                put16(p, 2, 65534 + n);
                put32(p, 4, 1234);
                put32(p, 8, local + i);
                p[12] = byte{0x7c};
                p[13] = byte(n == 0 ? 0x85 : n == 1 ? 0x05 : 0x45);
                p[14] = byte(n == 0 ? local + i : n == 1 ? 22 : 33);
            }
            pacer.keyframe(local + i, frames[i]);
        }
        for (unsigned n = 0; n < 3; n++)
            for (auto &packets : frames)
                pacer.enqueue(std::move(packets[n]));
    }
    void send() {
        while (pacer.ready(Clock::now())) {
            auto item = pacer.take(Clock::now());
            if (!item)
                continue;
            auto [id, data] = std::move(*item);
            auto packet = Packet::parse(data).value();
            if (packet.pt == 127 && id == local && packet.sequence == 65535)
                continue;
            if (packet.pt == 121) {
                require(id == local && packet.ssrc == local + 100 && get16(packet.payload, 0) == 65535,
                        "repair SSRC");
                require(packet.twcc.value() >= 6, "reused TWCC");
                ++repairs;
            }
            require(wire->tracks.at(id - local)->send(std::move(data)), "media write");
        }
    }
    void service() {
        for (auto &[now, packet] : wire->take()) {
            Bytes p = *packet;
            if (rtcp_kind(p) == 0x81cd) {
                pacer.nack(p, arc::Clock::now(), 100ms);
                pacer.nack(p, arc::Clock::now(), 100ms); // Duplicate before release must not queue a second repair.
            } else if (rtcp_kind(p) == 0x8fcd) {
                auto samples = decode_twcc(p);
                require(samples.size() == 7 && !samples[1].received_ticks && samples[6].received_ticks,
                        "cross-display TWCC");
                pacer.feedback_log.update(p, now);
                auto rate = pacer.feedback_log.kbps;
                pacer.feedback_log.update(p, now);
                require(rate == pacer.feedback_log.kbps, "duplicate feedback affected controller");
                acked = true;
            } else {
                auto parsed = Packet::parse(p).value();
                require(ids.insert(parsed.twcc.value()).second, "duplicate transport ID");
                arrivals.add(*parsed.twcc, now);
                auto index = parsed.ssrc - remote;
                if (parsed.pt == 121) {
                    require(index == 100 && buffers[0].pending() == 2, "repair before marker");
                    index -= 100;
                    parsed.sequence = get16(parsed.payload, 0);
                    parsed.payload = parsed.payload.subspan(2);
                }
                buffers.at(index).insert(parsed.sequence, parsed.timestamp, parsed.marker, parsed.payload,
                                         now);
            }
        }
        for (auto &buffer : buffers)
            buffer.poll(Clock::now(), 100ms);
        if (complete() && arrivals.size())
            require(wire->tracks[0]->send(arrivals.report(remote)), "feedback write");
        send();
    }
    bool complete() const { return shown[0] == 1 && shown[1] == 1; }
};

void run() {
    rtc::Configuration config;
    // A local fixture must not advertise or send checks to external interfaces.
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    Endpoint a(100, 300), b(300, 100);
    rtc::PeerConnection offer(config), answer(config);
    offer.setMediaHandler(a.wire);
    answer.setMediaHandler(b.wire);
    answer.onTrack([wire = b.wire](Track t) {
        std::lock_guard guard(wire->lock);
        wire->tracks.at(t->mid() == "v0" ? 0 : 1) = std::move(t);
    });
    for (unsigned i = 0; i < 2; i++) {
        auto mid = "v" + std::to_string(i);
        rtc::Description::Video desc(mid, rtc::Description::Direction::SendRecv);
        desc.addH264Codec(127);
        desc.addSSRC(100 + i, mid, mid, mid);
        desc.addRtxCodec(121, 127, 90000);
        desc.addRtxSSRC(100 + i, 200 + i, mid);
        desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        desc.rtpMap(127)->addFeedback("transport-cc");
        a.wire->tracks[i] = offer.addTrack(desc);
    }
    auto exchange = [](auto &from, auto &to, Type type) {
        from.setLocalDescription(type);
        until("timeout during gathering",
              [&] { return from.gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
        to.setRemoteDescription(rtc::Description(std::string(from.localDescription().value()), type));
    };
    exchange(offer, answer, Type::Offer);
    until("timeout during remote tracks", [&] {
        std::lock_guard guard(b.wire->lock);
        return b.wire->tracks[0] && b.wire->tracks[1];
    });
    for (unsigned i = 0; i < 2; ++i) {
        auto t = b.wire->tracks[i];
        auto desc = t->description();
        desc.clearSSRCs();
        desc.addSSRC(300 + i, t->mid(), t->mid(), t->mid());
        desc.addRtxSSRC(300 + i, 400 + i, t->mid());
        t->setDescription(desc);
    }
    exchange(answer, offer, Type::Answer);
    until("timeout during track open", [&] {
        for (auto w : {a.wire, b.wire})
            for (auto &t : w->tracks)
                if (!t->isOpen())
                    return false;
        return true;
    });
    a.enqueue();
    b.enqueue();
    a.send();
    b.send();
    until("timeout during TWCC response", [&] {
        a.service();
        b.service();
        return a.acked && b.acked;
    });
    require(a.complete() && b.complete() && a.repairs == 1 && b.repairs == 1, "missing frame or repair");
    offer.close();
    answer.close();
    a.wire->tracks = {};
    b.wire->tracks = {};
}
} // namespace
int main() try {
    rtc::InitLogger(std::getenv("ARC_TEST_TRACE") ? rtc::LogLevel::Verbose : rtc::LogLevel::Warning);
    run();
    rtc::Cleanup().get();
    std::cout << "Two bidirectional displays, interleaved RTP, NACK, RTX and TWCC passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
