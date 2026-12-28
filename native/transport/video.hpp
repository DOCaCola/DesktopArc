// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "keyframe.hpp"
#include "channels.hpp"
#include "reports.hpp"
#include "session.hpp"
#include "video_source.hpp"

namespace arc::direct {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;

struct ScreenVideo {
    const uint32_t primary;
    rtp::Reports reports{primary};
    rtp::KeyframeRequests keyframes{primary};
    std::shared_ptr<rtc::Track> track;
    std::unique_ptr<rtp::VideoSource> source;
    bool visible = true, refresh = false;

    ScreenVideo(rtc::PeerConnection &connection, const pb::StreamedDisplay &display, uint32_t ssrc,
                rtp::Pacer &pacer) : primary(ssrc) {
        const uint32_t repair = primary + 1;
        rtc::Description::Video desc(display.mid(), rtc::Description::Direction::SendOnly);
        rtp::VideoCodec codec;
        switch (display.codec()) {
        case pb::CODEC_AV1:
            desc.addAV1Codec(96);
            codec = rtp::VideoCodec::AV1;
            break;
        case pb::CODEC_HEVC:
            desc.addH265Codec(96);
            codec = rtp::VideoCodec::HEVC;
            break;
        case pb::CODEC_H264:
            desc.addH264Codec(96);
            codec = rtp::VideoCodec::H264;
            break;
        default:
            throw std::invalid_argument("unknown video codec");
        }
        desc.addSSRC(primary, display.mid(), display.mid(), display.mid());
        desc.addRtxCodec(120, 96, 90000);
        desc.addRtxSSRC(primary, repair, display.mid());
        desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        desc.rtpMap(96)->addFeedback("transport-cc");
        track = connection.addTrack(desc);
        rtp::VideoRoute route{primary, 96, rtp::VideoRoute::Repair{repair, 120}};
        source = std::make_unique<rtp::VideoSource>(pacer, route, codec, display.mid());
    }
};

// One congestion controller and transport sequence space per peer, including
// repairs. Packetization, keyframe requests and RTCP reports belong to a track.
class Video {
    rtp::Pacer pacer;
    std::map<uint32_t, ScreenVideo> screens;
    std::map<uint32_t, ScreenVideo *> by_source;
    std::shared_ptr<rtp::FeedbackInbox> inbox;
    uint32_t next_source = 1024;
    std::optional<std::chrono::milliseconds> rtt;
    uint32_t rate = 0;
    bool paused = false;
    bool blocked = false;
    Clock::time_point next_report = Clock::now();
    ChannelWriter *writer = nullptr;
    Clock::time_point next_share = Clock::time_point::max();
    double requested = 0, applied = 0;
    uint64_t stream = 0;
    bool announce = false;

    bool change(uint64_t next) {
        if (std::exchange(stream, next) == next)
            return false;
        announce = next != 0;
        return true;
    }
    // Nothing of an earlier stream may leave any more. The next picture that
    // does is a keyframe.
    void suspend(ScreenVideo &screen, Clock::time_point now) {
        capture.refund(pacer.suspend(screen.primary, now), now);
        screen.refresh = false;
        if (!screen.visible)
            screen.reports.suspend();
        capture.set_blocked(blocked || pacer.waiting_for_socket(), now);
    }

  public:
    void share_path(Clock::time_point now) {
        auto limit = requested;
        if (writer) {
            if (auto shared = writer->share_path(pacer.feedback_log.progress(), now))
                limit = std::min(limit, *shared);
            next_share = now + 100ms;
        }
        if (limit != applied) {
            pacer.feedback_log.desired(applied = limit);
            capture.set_rate(pacer.feedback_log.kbps, now);
        }
    }

    SendBudget capture{pacer.feedback_log.kbps, Clock::now()};

    explicit Video(rtc::PeerConnection &connection) {
        if (auto initial = connection.rtt()) {
            rtt = std::max(*initial, 1ms);
            auto now = Clock::now();
            pacer.feedback_log.round_trip(*rtt, now);
            capture.set_rate(pacer.feedback_log.kbps, now);
        }
    }
    void compete(ChannelWriter &outgoing) {
        writer = &outgoing;
        next_share = Clock::now();
    }
    void configure(const pb::StreamSettings &settings) {
        requested = 1000. * desired_kbps(settings);
        share_path(Clock::now());
        capture.set_rate(pacer.feedback_log.kbps, Clock::now());
        rate = 0;
    }
    const rtp::Feedback &estimate() const { return pacer.feedback_log; }
    void update(rtc::PeerConnection &connection, const pb::DisplayStatus &layout, std::function<void()> notify) {
        if (layout.displays().empty() || layout.displays_size() > max_displays)
            throw std::invalid_argument("invalid display count");
        std::erase_if(screens, [&](auto &entry) {
            auto &screen = entry.second;
            for (const auto &display : layout.displays())
                if (display.display() == entry.first && display.mid() == screen.track->mid()) {
                    screen.visible = true;
                    return false;
                }
            auto now = Clock::now();
            capture.refund(pacer.retire(screen.primary, now), now);
            by_source.erase(screen.primary);
            auto retired = screen.track->description();
            retired.markRemoved();
            screen.track->setDescription(std::move(retired));
            screen.track->close();
            return true;
        });
        capture.set_blocked(pacer.waiting_for_socket(), Clock::now());
        blocked = false;
        rate = 0;
        if (change(layout.stream_id()))
            for (auto &[number, screen] : screens)
                suspend(screen, Clock::now());
        std::bitset<max_displays> seen;
        std::vector<rtp::FeedbackInbox::Route> routes;
        for (const auto &display : layout.displays()) {
            const auto number = display.display();
            if (number >= max_displays || seen.test(number))
                throw std::invalid_argument("invalid video display number");
            seen.set(number);
            if (auto existing = screens.find(number); existing != screens.end()) {
                routes.push_back({existing->second.primary, 999 + number});
                continue;
            }
            auto &screen = screens.try_emplace(number, connection, display, next_source, pacer).first->second;
            by_source.emplace(next_source, &screen);
            routes.push_back({next_source, 999 + number});
            next_source += 2;
            screen.track->onOpen(notify);
        }
        inbox = std::make_shared<rtp::FeedbackInbox>(std::move(routes), std::move(notify));
        connection.setMediaHandler(inbox);
    }
    // Every status describes the whole selection, even without an SDP offer.
    // Return false for a layout that needs newly negotiated tracks.
    bool show(const pb::DisplayStatus &layout) {
        std::bitset<max_displays> shown;
        for (const auto &display : layout.displays()) {
            auto found = screens.find(display.display());
            if (found == screens.end() || display.mid() != found->second.track->mid())
                return false;
            shown.set(display.display());
        }
        const auto now = Clock::now();
        const bool renewed = change(layout.stream_id());
        for (auto &[number, screen] : screens) {
            const bool seen = std::exchange(screen.visible, shown.test(number));
            if (seen != screen.visible)
                rate = 0;
            if (seen && (renewed || !screen.visible))
                suspend(screen, now);
        }
        return true;
    }
    // What the client has to know about a new stream. Take it after the layout
    // was applied and before the next picture.
    std::optional<pb::ControlMessage> take_start() {
        if (!std::exchange(announce, false))
            return {};
        pb::ControlMessage message;
        auto &start = *message.mutable_video_start();
        start.set_stream_id(stream);
        for (auto &[number, screen] : screens)
            if (auto sequence = pacer.next_sequence(screen.primary)) {
                auto track = start.add_tracks();
                track->set_display(number);
                track->set_first_sequence(*sequence);
            }
        return message;
    }
    bool open() const {
        return std::ranges::all_of(screens, [](const auto &entry) { return entry.second.track->isOpen(); });
    }
    void enqueue(uint32_t number, std::span<const uint8_t> bytes, uint64_t capture_us, bool keyframe,
                 uint64_t stream_id) {
        // The layout can change while a record is still being read.
        if (stream_id != stream)
            return;
        auto &screen = screens.at(number);
        if (!screen.visible)
            return;
        auto data = std::as_bytes(bytes);
        auto now = Clock::now();
        if (writer)
            writer->picture(data.size(), now);
        capture.spend(data.size(), now);
        auto dropped = screen.source->enqueue(
            {data.begin(), data.end()}, uint32_t(capture_us * 9 / 100), keyframe);
        capture.refund(dropped, Clock::now());
    }
    template <class Report> void feedback(Report report) {
        auto refresh = [&](std::optional<rtp::Pacer::Refresh> request) {
            if (request) {
                capture.refund(request->dropped, Clock::now());
                by_source.at(request->primary)->refresh = true;
            }
        };
        for (auto &item : inbox->take()) {
            auto kind = rtp::rtcp_kind(item.packet);
            if (kind == 0x8fcd) {
                pacer.feedback_log.update(item.packet, item.arrival);
                share_path(Clock::now());
                capture.set_rate(pacer.feedback_log.kbps, Clock::now());
            } else if (kind == 0x81cd) {
                refresh(pacer.nack(item.packet, item.arrival, rtt.value_or(100ms)));
            } else {
                for (auto &[number, screen] : screens) {
                    if (!screen.visible)
                        continue;
                    if (kind == 0x81ce || kind == 0x84ce) {
                        if (screen.keyframes.accept(item.packet))
                            refresh(pacer.keyframe_requested(screen.primary));
                    } else if (unsigned(item.packet[1]) != 207 || rtp::get32(item.packet, 4) == 999 + number) {
                        screen.reports.handle_feedback(item.packet, item.arrival);
                    }
                }
            }
        }
        auto now = Clock::now();
        if (now >= next_share)
            share_path(now);
        const bool reporting = now >= next_report;
        if (reporting) {
            std::optional<std::chrono::milliseconds> measured;
            for (auto &[number, screen] : screens) {
                if (!screen.visible)
                    continue;
                screen.reports.request_report();
                if (auto sample = std::exchange(screen.reports.rtt, {}))
                    measured = std::max(measured.value_or(0ms), *sample);
            }
            if (measured) {
                rtt = measured;
                pacer.feedback_log.round_trip(*rtt, now);
                capture.set_rate(pacer.feedback_log.kbps, now);
            }
            next_report = now + 500ms;
        }
        auto &estimate = pacer.feedback_log;
        const auto kbps = estimate.kbps;
        bool hold = capture.poll(now) || pacer.stalled(now);
        const bool changed = reporting || paused != hold || std::abs(double(kbps) - rate) > rate * 0.05;
        for (auto &[number, screen] : screens) {
            if (screen.visible && (changed || screen.refresh))
                report(uint8_t(number), std::exchange(screen.refresh, false), kbps, hold, rtt.value_or(0ms),
                       float(estimate.loss.value_or(0)), estimate.reserve());
        }
        if (changed) {
            paused = hold;
            rate = kbps;
        }
    }
    Clock::time_point send(bool writable) {
        auto now = Clock::now();
        if (!writable && (blocked || pacer.waiting_for_socket()))
            return next_report;
        auto sign = Clock::time_point::max();
        const bool quiet = pacer.empty() && capture.poll(now);
        const bool retry = blocked;
        blocked = false;
        for (auto &[number, screen] : screens) {
            if (!screen.visible)
                continue;
            if (quiet)
                sign = std::min(sign, screen.reports.keep_awake(now, pacer.quiet_since()));
            if (!screen.reports.flush(*screen.track, now)) {
                blocked = true;
                break;
            }
        }
        if (blocked || retry)
            capture.set_blocked(blocked || pacer.waiting_for_socket(), now);
        if (blocked)
            return next_report;
        if (pacer.waiting_for_socket())
            pacer.writable(now);
        auto next = std::min({next_report, pacer.probe(now), sign});
        if (pacer.ready(now)) {
            auto packet = pacer.send(now, [&](uint32_t primary) -> rtc::Track & {
                return *by_source.at(primary)->track;
            });
            if (pacer.waiting_for_socket())
                capture.set_blocked(true, Clock::now());
            if (packet && (packet->blocked || packet->dropped)) {
                const auto finished = packet->dropped ? Clock::now() : packet->accepted;
                if (packet->blocked)
                    capture.set_blocked(false, finished);
                if (auto bytes = packet->refund_bytes())
                    capture.refund(bytes, finished);
            }
            if (packet && packet->original && !packet->dropped)
                by_source.at(packet->primary)->reports.sent(packet->timestamp, packet->payload, packet->accepted);
        }
        return pacer.empty() ? next : std::min(next, pacer.due());
    }
};
} // namespace arc::direct
