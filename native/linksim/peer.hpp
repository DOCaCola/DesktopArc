// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "signal_link.hpp"
#include "channels.hpp"
#include "competition.hpp"
#include <rtc/rtc.hpp>
#include "session_wake.hpp"
#include <mutex>
#include <deque>
#include <fstream>
#include <thread>

namespace arc::sim {
struct Incoming : rtc::MediaHandler {
    struct Datagram {
        rtc::message_ptr packet;
        Clock::time_point arrival;
    };
    std::deque<Datagram> packets;
    void incoming(rtc::message_vector &data, const rtc::message_callback &) override {
        auto arrival = Clock::now();
        std::unique_lock guard(lock);
        const bool wake = packets.empty() && !data.empty();
        for (auto &packet : data)
            if (packets.size() < 4096)
                packets.push_back({std::move(packet), arrival});
        data.clear();
        guard.unlock();
        if (wake)
            wakeup.notify();
    }
    std::mutex lock;
    SessionWake wakeup;
    static void enable_writes(rtc::Configuration &config, const std::shared_ptr<Incoming> &box) {
        config.pacedWritable = [weak = std::weak_ptr(box)] {
            if (auto state = weak.lock())
                state->wakeup.signal_writable();
        };
    }
    std::vector<std::shared_ptr<rtc::DataChannel>> channels;
    std::shared_ptr<rtc::Track> track;
};
class Peer {
    SignalLink link;
    std::shared_ptr<Incoming> state = std::make_shared<Incoming>();
    Channels streams;
    std::optional<ChannelWriter> writer;
    std::shared_ptr<Competition> competition;
    std::shared_ptr<rtc::PeerConnection> pc;
    void negotiate(bool sender, bool files);
    void enable_traffic(bool sender);
    Clock::time_point service_traffic(Clock::time_point deadline);
    void publish(rtc::Description::Type type);
    void accept(std::string_view expected);
    bool candidate(const Json &message);

  public:
    std::shared_ptr<rtc::Track> video;
    Peer(std::string address, bool sender, bool files);
    rtc::PeerConnection::IceState ice_state() const { return pc->iceState(); }
    bool has_traffic() const { return bool(competition); }
    void start_traffic(int64_t origin) {
        if (competition)
            competition->start(origin);
    }
    // Returns the most that video can use beside the traffic, if limited.
    std::optional<double> share_path(VideoProgress video, Clock::time_point now) {
        return writer->share_path(video, now);
    }
    bool bulk_waiting() const { return writer && writer->bulk_waiting(); }
    void picture(size_t bytes, Clock::time_point now) { writer->picture(bytes, now); }
    void finish_traffic(std::ostream &out) {
        if (competition)
            competition->finish(out);
    }
    void receive_traffic();
    Clock::time_point next_event(Clock::time_point deadline) {
        return competition ? service_traffic(deadline) : deadline;
    }
    std::optional<Json> poll(int wait_ms);
    void finish(Json report);
    bool remote_done(int wait_ms);
    void await_close();
    void receipt();
    std::optional<std::chrono::milliseconds> rtt() { return pc->rtt(); }
    bool writable() { return state->wakeup.take_writable(); }
    bool wait_media(Clock::time_point until) { return state->wakeup.wait(until); }
    void signal_ready() { state->wakeup.notify(); }
    std::deque<Incoming::Datagram> media() {
        std::lock_guard guard(state->lock);
        std::deque<Incoming::Datagram> packets;
        packets.swap(state->packets);
        return packets;
    }
    std::optional<uint32_t> repair_for(uint32_t source) const {
        auto remote = pc->remoteDescription().value();
        for (int i = 0; i < remote.mediaCount(); i++) {
            auto section = remote.media(i);
            if (auto media = std::get_if<rtc::Description::Media *>(&section);
                media && (*media)->mid() == video->mid())
                return (*media)->getRtxSsrcForSsrc(source);
        }
        return {};
    }
    void trace_route() const;
};
} // namespace arc::sim
