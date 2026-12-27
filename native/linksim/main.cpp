// SPDX-License-Identifier: MPL-2.0
#include "build_info.hpp"
#include "frame_trace.hpp"
#include "sender_timing.hpp"
#include <cstdlib>
#include "summary.hpp"
#include "peer.hpp"
#ifdef __linux__
#include "socket_trace.h"
#endif
#include "video_receiver.hpp"
#include "video_source.hpp"
#include "annex_b.hpp"
#include "keyframe.hpp"
#include "reports.hpp"
#include <iostream>
#include <charconv>
#include <future>

namespace arc::sim {
using namespace arc::rtp;
#ifdef __linux__
void powersave(double sleep, double beacon, int finish_fd);
void controlled_loss(std::string mode);
#endif

class Sender {
    Peer &peer;
    FrameTrace trace{std::getenv("ARC_LIVE_FRAME_LOG") != nullptr};
    std::optional<SenderTiming> timing;
    Pacer pacer;
    Reports reports{100};
    bool report_blocked = false;
    KeyframeRequests keyframes{100};
    Feedback &feedback_log = pacer.feedback_log;
    VideoSource display{pacer, {100, 127, VideoRoute::Repair{200, 121}}, VideoCodec::H264, "display-0"};
    Encoder encoder;
    Capture capture{5000, Clock::now()};
    Time next_rtt = Clock::now() + 1s;
    Time next_share = Time::max();
    double video_limit = 0;
    unsigned frame_id = 0;
    unsigned requests = 0;
    void adapt(Time now) { capture.set_rate(feedback_log.kbps, feedback_log.reserve(), now); }
    // Video and the file transfer divide a full path.
    void share_path(Time now) {
        auto limit = capture.desired() * 1000.;
        if (auto shared = peer.share_path(feedback_log.progress(), now))
            limit = std::min(limit, *shared);
        if (limit != video_limit)
            feedback_log.desired(video_limit = limit);
        next_share = now + 100ms;
    }
    // The next picture has to be a keyframe. What it replaces is not sent.
    void refresh(const std::optional<Pacer::Refresh> &source) {
        if (!source)
            return;
        capture.refund(source->dropped, Clock::now());
        encoder.key = true;
        requests++;
    }
    void control() {
        for (auto &datagram : peer.media()) {
            Bytes p = *datagram.packet;
            while (p.size() >= 4) {
                size_t size = 4 * (get16(p, 2) + 1);
                if (size > p.size())
                    break;
                auto part = p.first(size);
                reports.handle_feedback(part, datagram.arrival);
                if (rtcp_kind(part) == 0x8fcd) {
                    auto prior = feedback_log.cuts();
                    auto now = Clock::now();
                    feedback_log.update(part, now);
                    auto cuts = feedback_log.cuts();
                    if (cuts.loss != prior.loss)
                        trace.cut(true, feedback_log.sample(now));
                    if (cuts.delay != prior.delay)
                        trace.cut(false, feedback_log.sample(now));
                    now = Clock::now();
                    if (peer.has_traffic())
                        share_path(now);
                    adapt(now);
                } else if (rtcp_kind(part) == 0x81cd) {
                    refresh(pacer.nack(part, datagram.arrival, reports.rtt.value_or(100ms)));
                } else if (keyframes.accept(part)) {
                    refresh(pacer.keyframe_requested(100));
                }
                p = p.subspan(size);
            }
        }
    }
#ifdef __linux__
    int64_t first_rejection = 0;
#endif
    void drain(Time until) {
        while (Clock::now() < until) {
            control();
            // Messages must not wait until the pacer has no packet left.
            peer.receive_traffic();
            auto now = Clock::now();
            if ((pacer.waiting_for_socket() || report_blocked) && !peer.writable()) {
                peer.wait_media(peer.next_event(until));
                continue;
            }
            if (now >= next_rtt) {
                reports.request_report();
                if (reports.rtt) {
                    feedback_log.round_trip(*reports.rtt, now);
                    adapt(now);
                }
                next_rtt = now + 500ms;
            }
            if (now >= next_share) {
                share_path(now);
                adapt(now);
            }
            const bool waiting = pacer.empty() && capture.paused(now);
            const auto next_sign = waiting ? reports.keep_awake(now, pacer.quiet_since()) : Time::max();
            bool retry = report_blocked;
            report_blocked = !reports.flush(*peer.video, now);
            if (report_blocked || retry)
                capture.set_blocked(report_blocked || pacer.waiting_for_socket(), now);
            if (report_blocked)
                continue;
            if (pacer.waiting_for_socket())
                pacer.writable(now);
            const auto next_probe = pacer.probe(now);
            if (!pacer.ready(now)) {
                // One wait to the next deadline. Splitting it would add the
                // timer's wake delay once per piece. Feedback ends it early.
                auto wake = peer.next_event(std::min({until, next_rtt, next_share, next_probe, next_sign}));
                bool pacing = !pacer.empty() && pacer.due() <= wake;
                auto deadline = pacing ? pacer.due() : wake;
                if (timing) {
                    const char *reason = pacing ? "pacer" : wake == next_rtt ? "report" : "tick";
                    auto before = Clock::now();
                    bool notified = peer.wait_media(deadline);
                    timing->waited(reason, before, deadline, Clock::now(), pacer.queued_bytes(), notified);
                } else
                    peer.wait_media(deadline);
                continue;
            }
            Pacer::Credit credit{};
#ifdef __linux__
            arc_sim_begin_rtp();
#endif
            std::optional<Pacer::Transmission> item;
            const auto prior_backlog = pacer.queued_bytes();
            bool was_original = false;
            try {
                item = pacer.send(now, [&](uint32_t) -> rtc::Track & {
                    was_original = pacer.sending_original();
                    return *peer.video;
                },
                                  timing ? &credit : nullptr);
            } catch (const std::exception &) {
                auto failure = Clock::now().time_since_epoch();
                std::cerr << "rtp_rejected,"
                          << std::chrono::duration_cast<std::chrono::nanoseconds>(failure).count() << ','
                          << int(peer.ice_state()) << ',' << peer.video->isOpen() << ','
                          << was_original << ',' << prior_backlog << ',' << feedback_log.kbps
#ifdef __linux__
                          << ',' << arc_sim_rejected_at()
#endif
                          << '\n';
                throw;
            }
            if (pacer.waiting_for_socket())
                capture.set_blocked(true, Clock::now());
            if (item && item->blocked)
                capture.set_blocked(false, item->dropped ? Clock::now() : item->accepted);
            if (item && item->dropped) {
                std::cerr << "rtp_dropped," << item->primary << ',' << item->timestamp << '\n';
                throw std::runtime_error("unmeasurable local send drop");
            }
#ifdef __linux__
            if (!item && !first_rejection)
                first_rejection = arc_sim_rejected_at();
            if (item && item->blocked) {
                std::cerr << "rtp_resumed," << first_rejection << ',' << item->blocked << ','
                          << std::chrono::duration_cast<std::chrono::microseconds>(
                                 item->accepted - item->attempted).count()
                          << ',' << item->payload << ',' << item->original << '\n';
                first_rejection = 0;
            }
#endif
            if (!item)
                continue;
            if (item->original) {
                reports.sent(item->timestamp, item->payload, item->accepted);
                trace.sending(item->timestamp, item->due, item->attempted);
                if (item->last)
                    trace.sent(item->timestamp, item->accepted);
            } else {
                trace.repair(item->timestamp, item->repaired, item->accepted);
            }
            if (timing)
                timing->sending(item->accepted, credit.payload, credit.discount);
        }
    }
    void enqueue(Frame f, unsigned index, unsigned tick) {
        auto start = Clock::now();
        auto sent = unix_us();
        auto data = payload(f, frame_id, index, sent);
        auto backlog = pacer.queued_bytes();
        f.bytes = data.size();
        capture.spend(data.size(), Clock::now());
        Time packetized, ready = timing ? Clock::now() : Time{};
#ifdef __linux__
        if (peer.has_traffic())
            arc_sim_enqueue(frame_id, index, tick * 1500);
#endif
        if (peer.has_traffic())
            peer.picture(f.bytes, Clock::now());
        const auto dropped = display.enqueue(std::move(data), tick * 1500, f.key, timing ? &packetized : nullptr);
        auto queued = Clock::now();
        capture.refund(dropped, queued);
        if (timing)
            timing->prepared(frame_id, start, ready, packetized, queued);
        trace.queued(frame_id++, index, sent, f, backlog, feedback_log.kbps, start, queued, tick * 1500,
                     pacer.repair_totals());
    }

  public:
    Sender(Peer &p, uint64_t seed) : peer(p), encoder(seed) {}
    void play(std::string name) {
        auto start = Clock::now();
        if (const char *level = std::getenv("ARC_LINKSIM_LOG"); level && std::string_view(level) == "timing")
            timing.emplace(start);
        if (auto rtt = peer.rtt()) {
            feedback_log.round_trip(std::max(*rtt, 1ms), start);
            adapt(start);
        }
        auto origin = unix_us();
        peer.start_traffic(origin);
        auto phases = Json::array(), seconds = Json::array();
        unsigned tick = 0;
        for (auto &part : scene(name)) {
            auto first = origin + int64_t(tick) * 1000000 / 60;
            unsigned frames = 0, keys = 0, paused = 0, prior = requests;
            size_t bytes = 0, largest = 0;
            for (int s = 0; s < part.seconds; s++) {
                unsigned sent = 0, kbits = 0, skipped = 0;
                for (int n = 0; n < 60; n++, tick++) {
                    drain(start + std::chrono::nanoseconds(tick * 16666667LL));
                    auto now = Clock::now();
                    bool pause = capture.paused(now) || pacer.stalled(now);
                    auto fits = [&](size_t nal) { return nal_packets(false, nal) <= pacer.available_packets(); };
                    auto frame = encoder.tick(part.activity, tick, capture.target(), now, pause, fits);
                    skipped += pause;
                    if (frame) {
                        enqueue(*frame, phases.size(), tick);
                        keys += frame->key;
                        sent++;
                        bytes += frame->bytes;
                        largest = std::max(largest, frame->bytes);
                        kbits += frame->bytes * 8 / 1000;
                    }
                }
                frames += sent;
                paused += skipped;
                auto rtt = reports.rtt;
                seconds.push_back(
                    {{"second", seconds.size()},
                     {"estimate_kbps", feedback_log.kbps},
                     {"target_kbps", capture.target()},
                     {"frames", sent},
                     {"kbps", kbits},
                     {"paused_ms", skipped * 1000. / 60},
                     {"round_trip_ms", rtt ? Json(rtt->count()) : Json(nullptr)},
                     {"egress_loss", feedback_log.loss ? Json(*feedback_log.loss) : Json(nullptr)}});
            }
            phases.push_back({{"name", part.name},
                              {"activity", part.activity},
                              {"start_us", first},
                              {"end_us", first + part.seconds * 1000000LL},
                              {"frames", frames},
                              {"bytes", bytes},
                              {"keyframes", keys},
                              {"keyframe_requests", requests - prior},
                              {"largest_frame", largest},
                              {"paused_ms", paused * 1000. / 60}});
        }
        peer.finish({{"scene", name}, {"phases", phases}, {"seconds", seconds}});
        auto stop = Clock::now() + 5s;
        // The repair budget starts on send. The receiver starts its own
        // grace period only once Finished arrives. Keep the track alive
        // for its final RTCP until it half-closes the signaling connection.
        while (Clock::now() < stop && !peer.remote_done(0) && peer.video->isOpen())
            drain(std::min(stop, Clock::now() + 5ms));
        peer.await_close();
        trace.flush();
        peer.finish_traffic(std::cerr);
#ifdef __linux__
        if (peer.has_traffic() && !arc_sim_write_trace())
            throw std::runtime_error("incomplete UDP write trace");
#endif
        if (timing) {
            std::ostringstream text;
            timing->write(text);
            std::cerr << text.str();
        }
    }
};

class Receiver {
    Peer &peer;
    FrameTrace trace{std::getenv("ARC_LIVE_FRAME_LOG") != nullptr};
    uint32_t source = 0;
    ArrivalLog feedback_log;
    std::optional<VideoReceiver> video;
    bool feedback_blocked = false;
    void feedback(binary packet) {
        auto now = Clock::now();
        video->queue_feedback(std::move(packet), now);
        if (!feedback_blocked)
            feedback_blocked = !video->flush_feedback(*peer.video, now);
    }
    std::vector<Arrival> frames;
    void observe(const rtp::Frame &frame, bool shown) {
        auto received = unix_us();
        auto &b = frame.data;
        std::string_view text(reinterpret_cast<const char *>(b.data()), b.size());
        auto start = text.find("ALS ");
        if (start == text.npos || text.size() - start < 34)
            throw std::runtime_error("bad simulator payload");
        auto parse = [&](size_t pos, size_t length) {
            uint64_t value = 0;
            auto first = text.data() + start + pos;
            auto result = std::from_chars(first, first + length, value, 16);
            if (result.ec != std::errc{} || result.ptr != first + length)
                throw std::runtime_error("bad frame label");
            return value;
        };
        auto id = parse(4, 8);
        auto phase = unsigned(parse(13, 2));
        int64_t sent = parse(16, 16);
        frames.push_back({phase, sent, received, shown});
        trace.received(id, phase, sent, received, b.size(), shown, frame.key);
    }
    void receive(Bytes data, Time now) {
        if (data.size() < 2)
            return;
        if (unsigned(data[1]) >= 192 && unsigned(data[1]) <= 223) {
            if (video)
                video->control(data, now);
            return;
        }
        auto p = Packet::parse(data);
        if (!p)
            return;
        if (!video) {
            if (p->payload.empty())
                return;
            auto desc = peer.video->description();
            auto *codec = desc.rtpMap(p->pt);
            if (!codec || codec->format != "H264")
                return;
            source = p->ssrc;
            auto repair_pt = desc.getRtxPayloadType(p->pt);
            auto repair_source = peer.repair_for(source);
            VideoRoute route{source, p->pt, {}};
            if (repair_pt && repair_source)
                route.rtx = VideoRoute::Repair{*repair_source, unsigned(*repair_pt)};
            std::cerr << "primary " << source << " pt " << p->pt << " rtx " << repair_pt.value_or(-1) << '\n';
            video.emplace(
                route, VideoCodec::H264, 999, feedback_log, now,
                [this](binary packet) { feedback(std::move(packet)); },
                [this](rtp::Frame frame) { observe(frame, true); });
            video->lost = [this] { trace.loss(); };
            video->skipped = [this](const rtp::Frame &frame) { observe(frame, false); };
        }
        video->receive(*p, now);
    }

  public:
    explicit Receiver(Peer &p) : peer(p) {}
    void run(std::string profile, std::string path) {
        std::optional<Json> report;
        auto end = Clock::now() + 110s;
        auto next = Clock::now(), next_share = next;
        // A blocking signaling read must neither delay a repair nor cause
        // periodic wakes during an idle scene. One reader owns the socket
        // through Finished. Its bounded poll also permits shutdown on error.
        std::promise<Json> finished;
        auto result = finished.get_future();
        std::jthread reader([&](std::stop_token stop) {
            try {
                while (!stop.stop_requested())
                    if (auto message = peer.poll(100)) {
                        finished.set_value(std::move(*message));
                        peer.signal_ready();
                        return;
                    }
            } catch (...) {
                finished.set_exception(std::current_exception());
                peer.signal_ready();
            }
        });
        while (Clock::now() < end) {
            if (!report && result.wait_for(0ms) == std::future_status::ready) {
                report = result.get();
                reader.join();
                end = Clock::now() + 3s;
            }
            auto deadline = video ? std::min(end, video->due()) : end;
            if (feedback_log.size())
                deadline = std::min(deadline, next);
            if (peer.bulk_waiting()) {
                if (auto now = Clock::now(); now >= next_share) {
                    peer.share_path({}, now);
                    next_share = now + 100ms;
                }
                deadline = std::min(deadline, next_share);
            }
            peer.wait_media(peer.next_event(deadline));
            if (feedback_blocked && peer.writable())
                feedback_blocked = !video->flush_feedback(*peer.video, Clock::now());
            for (auto &d : peer.media())
                receive(*d.packet, d.arrival);
            auto now = Clock::now();
            if (video)
                video->poll(now);
            if (feedback_log.size() && now >= next) {
                while (feedback_log.size())
                    feedback(feedback_log.report(source));
                next = now + 50ms;
            }
        }
        if (!report)
            throw std::runtime_error("missing finish report");
        auto phases = results(*report, frames);
        Json output = {{"profile", profile},
                       {"scene", report->at("scene")},
                       {"phases", phases},
                       {"seconds", report->at("seconds")}};
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(path);
        out << output.dump(2) << '\n';
        out.close();
        for (auto &phase : phases) {
            std::cout << phase["name"] << " shown " << phase["shown_fps"] << " fps, freezes "
                      << phase["freezes"] << '\n';
            if (phase["activity"] != "idle" && phase["frames_shown"] == 0)
                throw std::runtime_error("empty motion phase");
        }
        peer.receipt();
        trace.flush();
        peer.finish_traffic(std::cerr);
    }
};
} // namespace arc::sim
int main(int argc, char **argv) {
    using namespace arc::sim;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--version") {
            std::cout << arc::version << '\n';
            return 0;
        }
        if (argc >= 2 && std::string_view(argv[1]) == "summarize") {
            summarize({argv + 2, static_cast<size_t>(argc - 2)}, std::cout);
            return 0;
        }
        rtc::InitLogger(rtc::LogLevel::Warning);
        if (argc < 2 || argc % 2)
            throw std::invalid_argument("expected send or receive followed by option pairs");
        std::map<std::string, std::string> opts{
            {"--listen", "0.0.0.0:7000"}, {"--scene", "standard"}, {"--seed", "1"}, {"--profile", ""}};
        for (int i = 2; i < argc; i += 2)
            opts[argv[i]] = argv[i + 1];
        std::string command = argv[1];
#ifdef __linux__
        if (command == "powersave") {
            powersave(std::stod(opts.at("--sleep-ms")), std::stod(opts.at("--beacon-ms")),
                      opts.contains("--finish-fd") ? std::stoi(opts.at("--finish-fd")) : -1);
            return 0;
        }
        if (command == "loss-test") {
            controlled_loss(opts.at("--mode"));
            return 0;
        }
#endif
        bool files = std::getenv("ARC_LINKSIM_FILES") != nullptr;
        if (files && opts.at("--scene") != "standard")
            throw std::invalid_argument("file competition requires the standard scene");
        if (command == "send") {
            auto name = opts.at("--scene");
            scene(name);
            Peer peer(opts.at("--listen"), true, files);
            Sender(peer, std::stoull(opts.at("--seed"))).play(name);
        } else if (command == "receive") {
            Peer peer(opts.at("--connect"), false, files);
            Receiver(peer).run(opts.at("--profile"), opts.at("--out"));
        } else
            throw std::invalid_argument("unknown command " + command);
        rtc::Cleanup().wait();
    } catch (const std::exception &e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}
