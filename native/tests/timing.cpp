// SPDX-License-Identifier: MPL-2.0
// Linux-only socket instrumentation. The wrappers are linked only into this test.
#include "pacer.hpp"
#include "audio_sender.hpp"
#include "video_receiver.hpp"
#include "session_wake.hpp"
#include "turn.hpp"
#include <juice/juice.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <csignal>
#include <source_location>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <iostream>
#include <thread>

namespace {
using namespace arc;
using namespace arc::rtp;
using namespace std::chrono;
constexpr unsigned paced = 1000, total = paced + 600;
struct Pressure {
    bool check = false, media = false;
    std::atomic_bool reject_media = false;
    std::vector<binary> received;
    std::vector<int> markings;
    unsigned errors = 0;
    int first_error = 0, queued = -1, capacity = -1;
    enum class Mode { Pass, Block, Permanent };
    Mode mode = Mode::Pass;
    std::mutex lock;
    unsigned attempts = 0, writes = 0, arrivals = 0, feedback = 0;
    bool identical = true;
    bool drop = false, fail_before_arm = false, stale_pair = false;
    std::atomic<bool> full_stream = false;
    std::vector<unsigned char> first;
    std::vector<unsigned> sequence;
} pressure;
struct Trace {
    std::atomic_int64_t release{}, enter{}, leave{}, queued{}, write_start{}, write_end{}, received{};
    std::atomic_int accepted{}, result{};
};
std::array<Trace, total> traces;
int64_t ns(Time time = Clock::now()) {
    return duration_cast<nanoseconds>(time.time_since_epoch()).count();
}
Trace *identify(const void *data, size_t n) {
    Bytes p(static_cast<const byte *>(data), n);
    if (n >= 4 && (unsigned(p[0]) >> 6) == 1)
        p = p.subspan(4);
    else if (n >= 20 && get16(p, 0) == 0x0016) {
        // TURN Send Indication while the first channel bind is pending.
        for (size_t pos = 20; pos + 4 <= n;) {
            auto len = get16(p, pos + 2);
            if (pos + 4 + len > n)
                return nullptr;
            if (get16(p, pos) == 0x13) {
                p = p.subspan(pos + 4, len);
                break;
            }
            pos += 4 + ((len + 3) & ~3u);
        }
    }
    if (p.size() < 20 || p[0] != byte{0x90} || (get32(p, 8) != 81234 && get32(p, 8) != 81235) || get16(p, 12) != 0xbede ||
        p[16] != byte{0x31})
        return nullptr;
    auto id = get16(p, 17);
    return id < total ? &traces[id] : nullptr;
}
template <class F> auto measure(const void *data, size_t n, F write) {
    auto *trace = identify(data, n);
    if (trace)
        trace->write_start = ns();
    auto result = write();
    auto saved = errno;
    if (trace) {
        trace->result = int(result);
        if (result > 0 && size_t(result) == n)
            trace->write_end = ns();
    }
    errno = saved;
    return result;
}
struct QueueTrace : rtc::TurnStream {
    std::shared_ptr<rtc::TurnStream> stream;
    explicit QueueTrace(std::shared_ptr<rtc::TurnStream> transport) : stream(std::move(transport)) {}
    int enqueue(const char *p, size_t n) noexcept override {
        auto *trace = identify(p, n);
        if (trace && pressure.full_stream.exchange(false))
            return rtc::TurnStream::QueueFull;
        auto ret = stream->enqueue(p, n);
        if (trace)
            trace->queued = ret < 0 ? -1 : ns();
        return ret;
    }
    int receive(char *data, size_t size) noexcept override { return stream->receive(data, size); }
};
struct Receiver : rtc::MediaHandler {
    void incoming(rtc::message_vector &messages, const rtc::message_callback &) override {
        auto time = ns();
        if (pressure.media) {
            std::lock_guard guard(pressure.lock);
            for (auto &packet : messages)
                pressure.received.push_back(std::move(*packet));
            messages.clear();
            return;
        }
        for (auto &p : messages)
            if (auto *trace = identify(p->data(), p->size())) {
                trace->received = time;
                if (!pressure.check) continue;
                std::lock_guard guard(pressure.lock);
                ++pressure.arrivals;
                pressure.sequence.push_back(get16(*p, 17));
            } else if (p->size() >= 8 && unsigned((*p)[1]) == 201) {
                std::lock_guard guard(pressure.lock);
                ++pressure.feedback;
            }
        messages.clear();
    }
};
template <class F> void wait_for(F ready, std::source_location at = std::source_location::current()) {
    auto limit = Clock::now() + 12s;
    while (!ready()) {
        if (Clock::now() >= limit)
            throw std::runtime_error("RTC timeout at line " + std::to_string(at.line()));
        std::this_thread::sleep_for(2ms);
    }
}
void run(std::string mode) {
    auto writable = std::make_shared<SessionWake>();
    rtc::Configuration config;
    config.pacedWritable = [writable] { writable->notify(); };
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    auto stats = std::make_shared<StreamStats>();
    if (mode != "direct" && mode != "pressure" && mode != "pressure-ice" && !pressure.media &&
        !mode.starts_with("kernel-")) {
        config.iceTransportPolicy = rtc::TransportPolicy::Relay;
        using Type = rtc::IceServer::RelayType;
        auto tls = mode.ends_with("tls");
        RelayEndpoint endpoint{"127.0.0.1",
                               uint16_t(tls ? 39479 : 39478),
                               "user",
                               "testpw",
                               tls             ? Type::TurnTls
                               : mode.ends_with("udp") ? Type::TurnUdp
                                               : Type::TurnTcp,
                               {},
                               "cert.pem"};
        if (mode.starts_with("proxy-"))
            endpoint.proxy.emplace(rtc::ProxyServer::Type::Http, "127.0.0.1", 39480, "lab", "example");
        auto server = endpoint.configure(stats);
        if (server.openStream)
            server.openStream = [open = server.openStream] { return std::make_shared<QueueTrace>(open()); };
        config.iceServers.push_back(std::move(server));
    }
    rtc::PeerConnection a(config), b(config);
    b.setMediaHandler(std::make_shared<Receiver>());
    auto receiver = std::make_shared<std::shared_ptr<rtc::Track>>();
    auto remote_audio = std::make_shared<std::shared_ptr<rtc::Track>>();
    b.onTrack([receiver, remote_audio](auto track) {
        std::atomic_store(track->description().type() == "audio" ? remote_audio.get() : receiver.get(), track);
    });
    rtc::Description::Video desc("v0", rtc::Description::Direction::SendOnly);
    desc.addH264Codec(127);
    desc.addSSRC(81234, "video", "video", "video");
    if (mode.starts_with("pressure")) {
        desc.addRtxCodec(121, 127, 90000);
        desc.addRtxSSRC(81234, 81235, "video");
    }
    desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
    auto track = a.addTrack(desc);
    std::shared_ptr<rtc::Track> audio;
    if (pressure.media) {
        rtc::Description::Audio sound("sound", rtc::Description::Direction::SendOnly);
        sound.addOpusCodec(111);
        sound.addSSRC(300, "host-sound", "host-sound", "host-sound");
        audio = a.addTrack(sound);
    }
    auto exchange = [](auto &from, auto &to, rtc::Description::Type type) {
        from.setLocalDescription(type);
        wait_for([&] { return from.gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
        to.setRemoteDescription(rtc::Description(std::string(from.localDescription().value()), type));
    };
    exchange(a, b, rtc::Description::Type::Offer);
    wait_for([&] {
        return std::atomic_load(receiver.get()) && (!audio || std::atomic_load(remote_audio.get()));
    });
    exchange(b, a, rtc::Description::Type::Answer);
    wait_for([&] { return track->isOpen() && std::atomic_load(receiver.get())->isOpen(); });
    Pacer pacer;
    pacer.add(81234, 81235, 121);
    // Large enough that repairs never cost more.
    pacer.keyframe(81234, std::array{binary(1 << 20)});
    if (mode.starts_with("kernel-")) {
        const unsigned packets = mode == "kernel-small" ? 400 : total;
        std::cout << "connected" << std::endl;
        std::string start;
        if (!std::getline(std::cin, start) || start != "start")
            throw std::runtime_error("missing filter handshake");
        unsigned accepted = 0, checks = 0;
        for (unsigned i = 0; i < packets; ++i) {
            binary p(1120, byte{0x55});
            p[0] = byte{0x80};
            p[1] = byte{255};
            put16(p, 2, i);
            put32(p, 4, i * 1500);
            put32(p, 8, 81234);
            pacer.enqueue(std::move(p));
            // Force a burst by treating the next pacing deadline as due.
            // This measures queue admission only, never pacing performance.
            auto due = std::max(Clock::now(), pacer.due());
            if (mode == "kernel-retry") {
                auto resolve = [&](uint32_t) -> rtc::Track & { return *track; };
                auto deadline = Clock::now() + 3s;
                while (!pacer.send(due, resolve)) {
                    if (pacer.due() != Time::max() || pacer.feedback_log.next_sequence() != accepted ||
                        !writable->wait(deadline))
                        throw std::runtime_error("blocked packet advanced or missed writable wake");
                    due = Clock::now();
                    pacer.writable(due);
                    ++checks;
                }
            } else if (!track->send(std::move(pacer.take(due).value().second))) {
                break;
            }
            ++accepted;
        }
        std::cout << "admitted " << accepted << " blocked " << pressure.errors << " errno "
                  << pressure.first_error << " queued " << pressure.queued << " capacity "
                  << pressure.capacity << " checks " << checks << std::endl;
        if (!std::getline(std::cin, start) || start != "drained")
            throw std::runtime_error("radio failed to drain");
        wait_for([&] { std::lock_guard guard(pressure.lock); return pressure.arrivals >= accepted; });
        std::lock_guard guard(pressure.lock);
        if (pressure.sequence.size() != accepted)
            throw std::runtime_error("unexpected delivery count");
        for (unsigned i = 0; i < accepted; ++i)
            if (pressure.sequence[i] != i)
                throw std::runtime_error("gap or duplicate");
        if (mode == "kernel-small") {
            if (pressure.errors || accepted != packets)
                throw std::runtime_error("small burst blocked");
        } else {
            if (!pressure.errors || pressure.first_error != EAGAIN ||
                pressure.queued < pressure.capacity || pressure.capacity <= 0)
                throw std::runtime_error("buffer saturation not demonstrated");
            if (mode == "kernel-retry" ? (accepted != packets || !checks) : accepted == packets)
                throw std::runtime_error("unexpected delivery under pressure");
        }
        std::cout << "received " << accepted << std::endl;
        return;
    }
    if (mode.starts_with("pressure")) {
        auto check = [](bool ok, std::source_location at = std::source_location::current()) {
            if (!ok)
                throw std::runtime_error("paced write invariant failed at line " + std::to_string(at.line()));
        };
        auto enqueue = [&](unsigned seq) {
            binary p(1120, byte{0x55});
            p[0] = byte{0x80};
            p[1] = byte{255};
            put16(p, 2, seq);
            put32(p, 4, seq * 1500);
            put32(p, 8, 81234);
            pacer.enqueue(std::move(p));
        };
        auto send = [&] {
            if (pacer.due() == Time::max()) {
                check(writable->wait(Clock::now() + 2s));
                pacer.writable(Clock::now());
            }
            std::this_thread::sleep_until(pacer.due());
            return pacer.send(Clock::now(), [&](uint32_t id) -> rtc::Track & {
                check(id == 81234);
                return *track;
            });
        };
        if (pressure.media) {
            wait_for([&] { return audio->isOpen(); });
            auto start = Clock::now();
            AudioSender sound(300, "host-sound", 111);
            auto add = [&](unsigned i, Time at) {
                sound.enqueue(binary(32, byte(i)), i * 480, at);
            };
            auto ready = [&] { check(writable->wait(Clock::now() + 2s)); };
            auto receive = [&](size_t count, std::source_location at = std::source_location::current()) {
                wait_for([&] {
                    std::lock_guard guard(pressure.lock);
                    return pressure.received.size() >= count;
                }, at);
            };
            add(0, start);
            pressure.reject_media = true;
            check(!sound.flush(*audio, start));
            ready();
            add(1, start + 10ms);
            pressure.reject_media = false;
            check(sound.flush(*audio, start + 75ms) && !sound.dropped());
            receive(2);
            check(pressure.markings == std::vector<int>({46 << 2, 46 << 2, 46 << 2}));
            // Age eviction while the first packet is already protected.
            add(2, start + 80ms);
            pressure.reject_media = true;
            check(!sound.flush(*audio, start + 80ms));
            ready();
            pressure.reject_media = false;
            add(3, start + 175ms);
            check(sound.flush(*audio, start + 180ms) && sound.dropped() == 1);
            // Also bound a burst of frames published on the same tick.
            for (unsigned i = 4; i < 15; ++i)
                add(i, start + 190ms);
            check(sound.flush(*audio, start + 191ms) && sound.dropped() == 2);
            receive(13);
            {
                std::lock_guard guard(pressure.lock);
                auto first = get16(pressure.received.front(), 2);
                for (unsigned i = 0; i < 13; ++i) {
                    unsigned id = i < 2 ? i : i == 2 ? 3 : i + 2;
                    auto &p = pressure.received[i];
                    check(p.size() == 44 && p[1] == byte{239} && get32(p, 8) == 300 && p[12] == byte(id));
                    check(get32(p, 4) == id * 480 && get16(p, 2) == uint16_t(first + id));
                }
            }
            add(15, start + 200ms);
            sound.discard();
            check(!sound.waiting() && sound.dropped() == 3);
            Reports sender(81234), viewer(999);
            sender.sent(90000, 800, start);
            auto reference = viewer.receiver_reference(start);
            check(sender.handle_feedback(reference, start));
            sender.request_report();
            pressure.reject_media = true;
            check(!sender.flush(*track, start));
            ready();
            pressure.reject_media = false;
            check(sender.flush(*track, start + 125ms));
            receive(15);
            {
                std::lock_guard guard(pressure.lock);
                auto &reply = pressure.received[13];
                auto &report = pressure.received[14];
                check(reply.size() == 24 && get32(reply, 16) == get32(reference, 14) &&
                      get32(reply, 20) == 8192);
                check(report.size() == 28 && get32(report, 16) == 101250 && get32(report, 20) == 1);
            }
            // The last report left at 125 ms.
            check(sender.keep_awake(start + 144ms, start) == start + 145ms);
            check(sender.flush(*track, start + 144ms));
            check(sender.keep_awake(start + 145ms, start) == start + 165ms);
            check(sender.flush(*track, start + 145ms) && sender.flush(*track, start + 146ms));
            receive(16);
            ArrivalLog log;
            VideoReceiver video({81234, 127, {}}, VideoCodec::H264, 999, log, start, [](auto) {}, [](auto) {});
            unsigned lost = 0, accepted = 0;
            video.feedback_result = [&](unsigned, bool sent) { ++(sent ? accepted : lost); };
            video.queue_feedback(feedback(1, 206, 81234, 12), start);
            pressure.reject_media = true;
            check(!video.flush_feedback(*track, start) && !lost && !accepted);
            ready();
            pressure.reject_media = false;
            video.queue_feedback(feedback(1, 201, 81234, 32), start + 375ms);
            check(video.flush_feedback(*track, start + 500ms) && lost == 1 && accepted == 1);
            receive(17);
            {
                std::lock_guard guard(pressure.lock);
                auto &empty = pressure.received[15];
                check(empty.size() == 8 && rtcp_kind(empty) == 0x80c9 && get32(empty, 4) == 81234);
                check(get32(pressure.received.at(16), 28) == 8192);
            }
            std::cout << "Audio sequence, expiry, priority markings and delayed reports passed\n";
            return;
        }
        if (mode == "pressure-ice") {
            pressure.mode = Pressure::Mode::Block;
            pressure.fail_before_arm = true;
            enqueue(0);
            check(!send() && !pressure.fail_before_arm && pacer.waiting_for_socket());
            check(writable->wait(Clock::now() + 2s));
            pacer.writable(Clock::now());
            bool failed = false;
            try {
                send();
            } catch (const std::runtime_error &) {
                failed = true;
            }
            check(failed && pacer.empty() && pressure.attempts == 1);
            std::cout << "ICE failure while arming woke the sender without another socket write\n";
            return;
        }
        if (mode == "pressure-tcp" || mode == "pressure-tls") {
            enqueue(0);
            pressure.full_stream = true;
            auto dropped = send();
            check(dropped && dropped->dropped && !pressure.full_stream && !dropped->blocked);
            check(pacer.empty() && !pacer.queued_bytes() && !pacer.feedback_log.next_sequence());
            enqueue(1);
            auto first = send();
            check(first && !first->dropped && !first->blocked && first->original);
            auto nack = feedback(1, 205, 81234, 16);
            pacer.nack(nack, Clock::now(), 100ms);
            auto repair = send();
            check(repair && !repair->dropped && !repair->original && pacer.empty());
            wait_for([] { std::lock_guard guard(pressure.lock); return pressure.arrivals >= 2; });
            std::lock_guard guard(pressure.lock);
            check(pressure.sequence == std::vector<unsigned>{0, 1});
            std::cout << "Full relay queue reported a drop, later media and repair delivered\n";
            return;
        }
        auto inject = [&](Pressure::Mode m) {
            std::lock_guard guard(pressure.lock);
            pressure.mode = m;
            pressure.attempts = 0;
            pressure.first.clear();
            pressure.writes = 0;
            pressure.identical = true;
        };
        inject(Pressure::Mode::Block);
        pressure.stale_pair = true;
        enqueue(0);
        check(!send() && !pressure.stale_pair && pressure.attempts == 1 && pacer.queued_bytes() == 1108);
        check(!pacer.feedback_log.next_sequence() && !pacer.repair_totals().original);
        auto nack = feedback(1, 205, 81234, 16);
        pacer.nack(nack, Clock::now(), 100ms);
        check(!pacer.repair_totals().pending_bytes);
        enqueue(1);
        binary rr(8);
        rr[0] = byte{0x80};
        rr[1] = byte{201};
        put16(rr, 2, 1);
        put32(rr, 4, 81234);
        check(track->send(std::move(rr)));
        wait_for([] { std::lock_guard guard(pressure.lock); return pressure.feedback == 1; });
        check(!send() && !send() && pressure.attempts == 3);
        {
            std::lock_guard guard(pressure.lock);
            pressure.mode = Pressure::Mode::Pass;
        }
        auto first = send();
        check(first && first->blocked == 3 && first->original && first->payload == 1108 &&
              first->accepted > first->attempted && pacer.feedback_log.next_sequence() == 1);
        check(pressure.attempts == 4 && pressure.identical && pacer.repair_totals().original == 1108);
        auto second = send();
        check(second && second->original && pacer.empty());
        wait_for([] { std::lock_guard guard(pressure.lock); return pressure.arrivals >= 2; });
        inject(Pressure::Mode::Block);
        pacer.nack(nack, Clock::now(), 100ms);
        check(!send() && pacer.repair_totals().pending_bytes == 1108 && pacer.queued_bytes() == 1110);
        pacer.nack(nack, Clock::now(), 100ms);
        check(!send() && pacer.feedback_log.next_sequence() == 2 && !pacer.repair_totals().retransmitted);
        {
            std::lock_guard guard(pressure.lock);
            pressure.mode = Pressure::Mode::Pass;
        }
        auto rtx = send();
        check(pressure.attempts == 3 && pressure.identical && pressure.writes == 1);
        wait_for([] { std::lock_guard guard(pressure.lock); return pressure.arrivals >= 3; });
        {
            std::lock_guard guard(pressure.lock);
            check(pressure.sequence == std::vector<unsigned>{0, 1, 2});
        }
        check(rtx && !rtx->original && rtx->blocked == 2 && pacer.empty());
        pacer.nack(nack, rtx->accepted + 99ms, 100ms);
        check(pacer.empty() && pacer.repair_totals().retransmitted == 1108);

        enqueue(2);
        pressure.drop = true;
        auto discarded = send();
        check(discarded && discarded->dropped && pacer.empty() && pacer.queued_bytes() == 0);
        check(pacer.feedback_log.next_sequence() == 3 && pacer.repair_totals().original == 2216);
        auto repair = feedback(1, 205, 81234, 16);
        put16(repair, 12, 2);
        pacer.nack(repair, Clock::now(), 100ms);
        pressure.drop = true;
        auto lost = send();
        check(lost && lost->dropped && pacer.empty() && pacer.repair_totals().discarded_packets == 1);
        pacer.nack(repair, Clock::now(), 100ms);
        auto repaired = send();
        check(repaired && !repaired->original && !repaired->dropped && pacer.empty());
        check(pacer.feedback_log.next_sequence() == 4 && pacer.repair_totals().retransmitted == 2216);

        // A keyframe replaces the pictures that wait. Only the packet that the
        // socket has refused still goes out first.
        inject(Pressure::Mode::Block);
        enqueue(3);
        enqueue(4);
        check(!send() && pacer.keyframe(81234, std::array{binary(1120)}) == 1108);
        enqueue(5);
        inject(Pressure::Mode::Pass);
        auto older = send(), key = send();
        check(older && older->timestamp == 3 * 1500 && key && key->timestamp == 5 * 1500 && pacer.empty());
        put16(repair, 12, 3);
        check(!pacer.nack(repair, Clock::now(), 100ms) && pacer.empty());
        put16(repair, 12, 4);
        check(!pacer.nack(repair, Clock::now(), 100ms) && !pacer.empty());
        auto restored = send();
        check(restored && restored->repaired == 4 && restored->timestamp == 5 * 1500 && pacer.empty());
        check(pacer.feedback_log.next_sequence() == 7);
        inject(Pressure::Mode::Permanent);
        enqueue(6);
        try {
            send();
            check(false);
        } catch (const std::length_error &) {}
        check(pacer.empty() && pacer.feedback_log.next_sequence() == 7);
        inject(Pressure::Mode::Pass);
        enqueue(7);
        auto next = send();
        check(next && next->original && pacer.empty() && pacer.feedback_log.next_sequence() == 8);
        Pacer fixture;
        fixture.add(81234, 81235, 121);
        auto make = [&](unsigned seq) {
            binary p(1120, byte{0x55});
            p[0] = byte{0x80};
            p[1] = byte{255};
            put16(p, 2, seq);
            put32(p, 4, seq * 1500);
            put32(p, 8, 81234);
            fixture.enqueue(std::move(p));
            auto item = fixture.take(std::max(Clock::now(), fixture.due()));
            return rtc::PendingRtp(std::move(item.value().second));
        };
        inject(Pressure::Mode::Block);
        auto stale = make(8);
        check(track->trySendRtp(stale) == rtc::RtpWrite::Blocked);
        track->setDescription(track->description());
        bool changed = false;
        try {
            track->trySendRtp(stale);
        } catch (const std::runtime_error &) {
            changed = true;
        }
        check(changed && pressure.attempts == 1);
        inject(Pressure::Mode::Block);
        enqueue(9);
        check(!send() && pressure.attempts == 1);
        check(pacer.due() == Time::max() && pacer.feedback_log.next_sequence() == 8);
        inject(Pressure::Mode::Block);
        auto pending = make(10);
        check(track->trySendRtp(pending) == rtc::RtpWrite::Blocked && pressure.attempts == 1);
        track->close();
        bool rejected = false;
        try {
            track->trySendRtp(pending);
        } catch (const std::runtime_error &) {
            rejected = true;
        }
        check(rejected && pressure.attempts == 1);
        std::cout << "Identical wire bytes, RTX, feedback, writable wakeup, cancellation and fatal errors passed\n";
        return;
    }
    for (unsigned i = 0; i < total; i++) {
        binary p(1120, byte{0x55});
        p[0] = byte{0x80};
        p[1] = byte{255};
        p[12] = byte{0x65};
        put16(p, 2, i);
        put32(p, 4, i * 1500);
        put32(p, 8, 81234);
        pacer.enqueue(std::move(p));
    }
    for (unsigned i = 0; i < total; i++) {
        // The second phase intentionally exceeds real-time release to expose
        // overload. Advance only the pacer's logical time for this stress case.
        if (i < paced)
            std::this_thread::sleep_until(pacer.due());
        auto now = Clock::now();
        auto [id, data] = pacer.take(std::max(now, pacer.due())).value();
        auto &trace = traces.at(get16(data, 17));
        trace.release = ns(now);
        trace.enter = ns();
        trace.accepted = track->send(std::move(data)) ? 1 : -1;
        trace.leave = ns();
    }
    std::this_thread::sleep_for(500ms);
    // Take counters before DTLS close alerts enter the stream queues.
    wait_for([&] { return stats->enqueued == stats->written; });
    std::cout << "stats " << mode << " " << stats->enqueued << " " << stats->written << " " << stats->dropped
              << " " << stats->failed << "\n";
    a.close();
    b.close();
    for (unsigned i = 0; i < total; i++) {
        auto &t = traces[i];
        std::cout << "timing " << mode << " " << (i < paced ? "paced" : "burst") << " " << i << " "
                  << t.release << " " << t.enter << " " << t.leave << " " << t.accepted << " " << t.queued
                  << " " << t.write_start << " " << t.write_end << " " << t.result << " " << t.received
                  << "\n";
    }
}
} // namespace
extern "C" {
// Fail the selected connection or supply a stale route at the precise
// boundary between a refused write and the poll registration.
void conn_lock(juice_agent_t *);
void conn_unlock(juice_agent_t *);
int agent_conn_fail(juice_agent_t *);
void __real_conn_poll_request_writable(juice_agent_t *, const void *);
void __wrap_conn_poll_request_writable(juice_agent_t *agent, const void *entry) {
    if (std::exchange(pressure.fail_before_arm, false)) {
        conn_lock(agent);
        agent_conn_fail(agent);
        conn_unlock(agent);
    }
    if (std::exchange(pressure.stale_pair, false))
        entry = &pressure;
    __real_conn_poll_request_writable(agent, entry);
}
int __real_juice_send_paced(juice_agent *, const char *, size_t, int);
int __wrap_juice_send_paced(juice_agent *agent, const char *data, size_t size, int ds) {
    if (pressure.media)
        pressure.markings.push_back(ds);
    if (std::exchange(pressure.drop, false))
        return JUICE_ERR_IGNORED;
    return __real_juice_send_paced(agent, data, size, ds);
}
ssize_t __real_sendto(int, const void *, size_t, int, const sockaddr *, socklen_t);
ssize_t __wrap_sendto(int fd, const void *p, size_t n, int flags, const sockaddr *address, socklen_t size) {
    if (pressure.media && n >= 12 && (static_cast<const unsigned char *>(p)[0] >> 6) == 2 &&
        pressure.reject_media) {
        errno = EAGAIN;
        return -1;
    }
    if (pressure.check && identify(p, n)) {
        std::lock_guard guard(pressure.lock);
        ++pressure.attempts;
        auto raw = static_cast<const unsigned char *>(p);
        if (pressure.first.empty())
            pressure.first.assign(raw, raw + n);
        else if (!pressure.writes)
            pressure.identical &= pressure.first.size() == n && std::memcmp(raw, pressure.first.data(), n) == 0;
        if (pressure.mode != Pressure::Mode::Pass) {
            errno = pressure.mode == Pressure::Mode::Block ? EAGAIN : EMSGSIZE;
            return -1;
        }
        ++pressure.writes;
    }
    auto result = measure(p, n, [&] { return __real_sendto(fd, p, n, flags, address, size); });
    if (result < 0 && pressure.check && identify(p, n) && !pressure.errors++) {
        pressure.first_error = errno;
        socklen_t len = sizeof pressure.capacity;
        getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &pressure.capacity, &len);
        ioctl(fd, TIOCOUTQ, &pressure.queued);
        errno = pressure.first_error;
    }
    return result;
}
ssize_t __real_send(int, const void *, size_t, int);
ssize_t __wrap_send(int fd, const void *p, size_t n, int flags) {
    return measure(p, n, [&] { return __real_send(fd, p, n, flags); });
}
int __real_SSL_write(SSL *, const void *, int);
int __wrap_SSL_write(SSL *s, const void *p, int n) {
    return measure(p, n, [&] { return __real_SSL_write(s, p, n); });
}
}
int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    rtc::InitLogger(rtc::LogLevel::Fatal);
    std::string mode = argc > 1 ? argv[1] : "direct";
    pressure.check = mode.starts_with("pressure") || mode.starts_with("kernel-");
    pressure.media = mode == "pressure-media";
    run(mode);
    rtc::Cleanup().get();
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
