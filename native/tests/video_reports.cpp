// SPDX-License-Identifier: MPL-2.0
#include "../transport/video.hpp"
#include "reports.hpp"
#include "session_wake.hpp"
#include "video_source.hpp"
#include <iostream>
#include <thread>

namespace {
using namespace arc;
using namespace arc::rtp;
void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
void compound() {
    unsigned wakes = 0;
    FeedbackInbox inbox(100, 999, [&] { ++wakes; });
    auto video = feedback(1, 201, 100, 32);
    auto audio = feedback(1, 201, 200, 32);
    auto reference = Reports(999).receiver_reference(Clock::now());
    binary packet = video;
    packet.insert(packet.end(), audio.begin(), audio.end());
    packet.insert(packet.end(), reference.begin(), reference.end());
    auto control = rtc::make_message(packet.begin(), packet.end(), rtc::Message::Control);
    rtc::message_vector datagrams{control};
    inbox.incoming(datagrams, {});
    check(datagrams.size() == 1 && *datagrams.front() == audio, "audio report stayed on its track");
    auto mixed = video;
    mixed.insert(mixed.end(), audio.begin() + 8, audio.end());
    mixed[0] = byte{0x82};
    put16(mixed, 2, 13);
    datagrams = {rtc::make_message(mixed.begin(), mixed.end(), rtc::Message::Control)};
    inbox.incoming(datagrams, {});
    check(datagrams.size() == 1 && *datagrams.front() == audio, "preserve audio block in shared report");
    auto parts = inbox.take();
    check(parts.size() == 3 && parts.back().packet == mixed, "video in shared report");
    parts.pop_back();
    check(wakes == 1 && parts.size() == 2 && parts[0].packet == video && parts[1].packet == reference &&
              parts[0].arrival == parts[1].arrival, "ordered compound with one arrival time");
}

template <class Ready> void until(Ready ready, const char *why) {
    auto limit = Clock::now() + 5s;
    while (!ready()) {
        check(Clock::now() < limit, why);
        std::this_thread::sleep_for(2ms);
    }
}
void loopback() {
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    config.pacedWritable = [] {};
    rtc::PeerConnection host(config), client(config);
    auto wake = std::make_shared<SessionWake>();
    auto inbox = std::make_shared<FeedbackInbox>(100, 999, [wake] { wake->notify(); });
    host.setMediaHandler(inbox);
    auto screen = std::make_shared<std::shared_ptr<rtc::Track>>();
    auto sound = std::make_shared<std::shared_ptr<rtc::Track>>();
    client.onTrack([screen, sound](auto track) {
        std::atomic_store(track->description().type() == "audio" ? sound.get() : screen.get(), track);
    });
    rtc::Description::Video video("screen", rtc::Description::Direction::SendOnly);
    video.addAV1Codec(96);
    video.addSSRC(100, "screen", "screen", "screen");
    auto track = host.addTrack(video);
    rtc::Description::Audio audio("sound", rtc::Description::Direction::SendRecv);
    audio.addOpusCodec(111);
    audio.addSSRC(200, "sound", "sound", "sound");
    auto speaker = host.addTrack(audio);
    auto exchange = [](auto &a, auto &b, rtc::Description::Type type) {
        a.setLocalDescription(type);
        until([&] { return a.gatheringState() == rtc::PeerConnection::GatheringState::Complete; }, "ICE");
        b.setRemoteDescription(rtc::Description(std::string(a.localDescription().value()), type));
    };
    exchange(host, client, rtc::Description::Type::Offer);
    until([&] { return std::atomic_load(screen.get()) && std::atomic_load(sound.get()); }, "remote tracks");
    exchange(client, host, rtc::Description::Type::Answer);
    auto peer = std::atomic_load(screen.get());
    until([&] { return track->isOpen() && peer->isOpen() && speaker->isOpen(); }, "tracks open");
    auto feedback_packet = [&](binary bytes) {
        rtc::PendingRtp pending(bytes);
        check(peer->trySendRtp(pending) == rtc::RtpWrite::Accepted, "feedback sent");
        check(wake->wait(Clock::now() + 2s), "feedback wake");
        auto received = inbox->take();
        check(received.size() == 1 && received.front().packet == bytes, "feedback before track dispatch");
        return received.front().arrival;
    };
    feedback_packet(feedback(1, 205, 100, 16));
    feedback_packet(feedback(1, 206, 100, 12));
    auto receive = [&] {
        std::optional<rtc::message_variant> message;
        until([&] { return (message = peer->receive()).has_value(); }, "client RTCP");
        return std::get<binary>(std::move(*message));
    };
    Reports sender(100), viewer(999);
    auto start = Clock::now();
    sender.sent(9000, 1000, start);
    viewer.arrival(1, 9000, start);
    sender.request_report();
    check(sender.flush(*track, start), "sender report");
    auto report = receive();
    auto rr = viewer.process(report, Clock::now(), 100);
    check(!rr.empty(), "receiver report");
    sender.handle_feedback(rr, feedback_packet(rr));
    check(sender.rtt.has_value(), "host RTT with audio");
    auto xr = viewer.receiver_reference(Clock::now());
    check(sender.handle_feedback(xr, feedback_packet(xr)), "standalone receiver reference");
    check(sender.flush(*track, Clock::now()), "reference reply");
    auto reply = receive();
    viewer.process(reply, Clock::now(), 100);
    check(viewer.rtt.has_value(), "client RTT with audio");

    // A replacement console only has H.264. Retire the AV1 MID and
    // negotiate its replacement on the same connection with sound.
    auto retired = track->description();
    retired.markRemoved();
    track->setDescription(std::move(retired));
    track->close();
    inbox = std::make_shared<FeedbackInbox>(1024, 999, [wake] { wake->notify(); });
    host.setMediaHandler(inbox);
    rtc::Description::Video replacement("screen-2", rtc::Description::Direction::SendOnly);
    replacement.addH264Codec(96);
    replacement.addSSRC(1024, "screen-2", "screen-2", "screen-2");
    track = host.addTrack(replacement);
    exchange(host, client, rtc::Description::Type::Offer);
    until([&] { return std::atomic_load(screen.get())->mid() == "screen-2"; }, "replacement remote track");
    exchange(client, host, rtc::Description::Type::Answer);
    peer = std::atomic_load(screen.get());
    until([&] { return track->isOpen() && peer->isOpen() && speaker->isOpen(); }, "replacement with sound");
    feedback_packet(feedback(1, 206, 1024, 12));
}
void multiple_displays() {
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    config.pacedWritable = [] {};
    rtc::PeerConnection host(config), client(config);
    auto peers = std::make_shared<std::array<std::shared_ptr<rtc::Track>, 2>>();
    client.onTrack([peers](auto track) {
        auto slot = track->mid() == "screen-1" ? 0 : 1;
        std::atomic_store(&peers->at(slot), track);
    });
    desktoparc::v1::DisplayStatus layout;
    for (auto number : {1, 3}) {
        auto display = layout.add_displays();
        display->set_display(number);
        display->set_codec(desktoparc::v1::CODEC_H264);
        display->set_mid("screen-" + std::to_string(number));
    }
    direct::Video video(host);
    desktoparc::v1::StreamSettings preferences;
    preferences.set_bandwidth_mode(desktoparc::v1::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT);
    preferences.set_bandwidth_kbps(1800);
    video.configure(preferences);
    check(video.estimate().kbps <= 1800, "apply desired bandwidth to path estimator");
    preferences.set_bandwidth_kbps(500);
    video.configure(preferences);
    check(video.estimate().kbps == 1000, "apply minimum desired bandwidth after settings change");
    video.update(host, layout, [] {});
    auto exchange = [](auto &a, auto &b, rtc::Description::Type type) {
        a.setLocalDescription(type);
        until([&] { return a.gatheringState() == rtc::PeerConnection::GatheringState::Complete; }, "ICE");
        b.setRemoteDescription(rtc::Description(std::string(a.localDescription().value()), type));
    };
    exchange(host, client, rtc::Description::Type::Offer);
    until([&] { return std::atomic_load(&peers->at(0)) && std::atomic_load(&peers->at(1)); }, "two tracks");
    exchange(client, host, rtc::Description::Type::Answer);
    auto first = std::atomic_load(&peers->at(0)), second = std::atomic_load(&peers->at(1));
    until([&] { return video.open() && first->isOpen() && second->isOpen(); }, "both tracks open");

    rtc::PendingRtp request(feedback(1, 206, 1026, 12));
    check(second->trySendRtp(request) == rtc::RtpWrite::Accepted, "request second keyframe");
    std::set<unsigned> keys, reported;
    until([&] {
        video.feedback([&](uint8_t number, bool key, auto...) {
            reported.insert(number);
            if (key)
                keys.insert(number);
        });
        return !keys.empty();
    }, "keyframe feedback");
    check(keys == std::set<unsigned>{3} && reported == std::set<unsigned>{1, 3}, "per-screen feedback");

    const uint8_t sample[] = {0, 0, 0, 1, 0x65, 0x81, 0x23};
    video.enqueue(1, sample, 100000, true, 0);
    video.enqueue(3, sample, 200000, true, 0);
    std::map<uint32_t, uint16_t> sequences;
    auto read = [&](auto &track, uint32_t source, uint32_t timestamp) {
        while (auto message = track->receive()) {
            auto packet = Packet::parse(std::get<binary>(*message));
            if (!packet || packet->pt != 96)
                continue;
            check(packet->ssrc == source && packet->timestamp == timestamp && packet->twcc.has_value(),
                  "display delivered to its negotiated track");
            sequences[source] = *packet->twcc;
        }
    };
    until([&] {
        video.send(true);
        read(first, 1024, 9000);
        read(second, 1026, 18000);
        return sequences.size() == 2;
    }, "two pictures");
    const auto distance = uint16_t(sequences.at(1024) - sequences.at(1026));
    check(distance == 1 || distance == 65535, "one transport sequence space for both tracks");
    ArrivalLog arrivals;
    for (uint16_t seq : {uint16_t(0), uint16_t(1)})
        arrivals.add(seq, Clock::now());
    auto acknowledge = [&](auto &track, unsigned source, unsigned serial) {
        auto bytes = arrivals.report(source);
        check(!bytes.empty(), "receiver accepted transport numbers");
        rtc::PendingRtp ack(std::move(bytes));
        check(track->trySendRtp(ack) == rtc::RtpWrite::Accepted, "transport report sent");
        until([&] {
            video.feedback([](auto...) {});
            return video.estimate().fate(serial) == Feedback::Fate::Arrived;
        }, "sender acknowledged newest packet");
    };
    acknowledge(first, 1024, 1);
    auto deliver = [&](auto &track, unsigned source, unsigned serial, unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            video.enqueue(3, sample, 300000 + (serial + i) * 1000, i == 0, 0);
        unsigned received = 0;
        until([&] {
            while (video.estimate().next_sequence() < serial + count) {
                auto before = video.estimate().next_sequence();
                video.send(true);
                if (before == video.estimate().next_sequence())
                    break;
            }
            while (auto message = track->receive()) {
                auto packet = Packet::parse(std::get<binary>(*message));
                if (!packet || packet->pt != 96)
                    continue;
                check(packet->ssrc == source && packet->twcc == serial + received, "continuous transport sequence");
                arrivals.add(*packet->twcc, Clock::now());
                ++received;
            }
            return received == count;
        }, "pictures before and after renegotiation");
        acknowledge(track, source, serial + count - 1);
    };
    for (unsigned i = 0; i < 20; ++i)
        deliver(second, 1026, 2 + i * 50, 50);
    video.enqueue(3, sample, 1600000, true, 0); // Retire this unsent packet.
    const auto estimate = video.estimate().kbps;
    layout.mutable_displays(1)->set_mid("replacement");
    video.update(host, layout, [] {});
    check(estimate == video.estimate().kbps && video.estimate().next_sequence() == 1002, "keep path estimate");
    exchange(host, client, rtc::Description::Type::Offer);
    until([&] { return std::atomic_load(&peers->at(1))->mid() == "replacement"; }, "new screen");
    exchange(client, host, rtc::Description::Type::Answer);
    second = std::atomic_load(&peers->at(1));
    until([&] { return video.open() && second->isOpen(); }, "replacement opened");
    check(first == std::atomic_load(&peers->at(0)) && first->isOpen(), "reuse unaffected screen");
    deliver(second, 1028, 1002, 1);
    deliver(second, 1028, 1003, 5);

    // Answer a sender report slowly on the second screen. Then only the
    // first screen responds. The high sample must expire after one pass.
    std::chrono::milliseconds measured{};
    auto collect = [&] {
        video.feedback([&](uint8_t, bool, unsigned, bool, auto rtt, auto...) { measured = rtt; });
        video.send(true);
    };
    auto answer = [&](auto &track, unsigned source, unsigned receiver, auto delay) {
        binary report;
        until([&] {
            collect();
            while (auto message = track->receive()) {
                auto &bytes = std::get<binary>(*message);
                if (bytes.size() >= 28 && bytes[1] == byte{200})
                    report = bytes;
            }
            return !report.empty();
        }, "sender report for latency sample");
        Reports responses(receiver);
        responses.arrival(1, 9000, Clock::now());
        auto reply = responses.process(report, Clock::now(), source);
        std::this_thread::sleep_for(delay);
        rtc::PendingRtp packet(std::move(reply));
        check(track->trySendRtp(packet) == rtc::RtpWrite::Accepted, "send latency sample");
    };
    answer(second, 1028, 1002, 80ms);
    until([&] { collect(); return measured >= 80ms; }, "slow screen measured");
    while (first->receive()) {}
    answer(first, 1024, 1000, 0ms);
    until([&] { collect(); return measured > 0ms && measured < 80ms; }, "old RTT expires without a new sample");
    const auto fresh = measured;
    auto one = layout;
    one.mutable_displays()->RemoveLast();
    auto large = std::vector<uint8_t>(64000, 0x41);
    std::copy(std::begin(sample), std::end(sample), large.begin());
    video.enqueue(3, large, 2000000, true, 0);
    check(video.capture.poll(Clock::now()), "queued frame consumed capture budget");
    check(video.show(one) && !video.capture.poll(Clock::now()), "hide display and refund waiting picture");
    video.enqueue(3, sample, 2100000, true, 0); // late frame after the selection changed
    std::set<unsigned> active;
    until([&] {
        video.feedback([&](uint8_t number, bool, unsigned, bool, auto rtt, auto...) {
            active.insert(number);
            measured = rtt;
        });
        video.send(true);
        return !active.empty();
    }, "surviving screen feedback");
    check(active == std::set<unsigned>{1} && measured == fresh && video.estimate().next_sequence() == 1008,
          "only shown tracks report and send, retain shared RTT without new samples");
    check(video.show(layout) && second->isOpen() && std::atomic_load(&peers->at(1)) == second,
          "reuse the existing track without an offer");
    deliver(second, 1028, 1008, 1);
}
} // namespace

int main() try {
    multiple_displays();
    compound();
    loopback();
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
