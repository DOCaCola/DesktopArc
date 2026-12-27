// SPDX-License-Identifier: MPL-2.0
#include "peer.hpp"
#include <iostream>

namespace arc::sim {
namespace {
template <class Ready> void wait_for(const char *stage, Ready ready) {
    auto deadline = Clock::now() + 20s;
    while (!ready()) {
        if (Clock::now() >= deadline)
            throw std::runtime_error(stage);
        std::this_thread::sleep_for(1ms);
    }
}
} // namespace
static void trace_sdp(std::string_view expected, const std::string &sdp) {
    for (std::istringstream input(sdp); input;) {
        std::string line;
        std::getline(input, line);
        if (line.starts_with("m=") || line.starts_with("a=rtcp-fb:") || line.starts_with("a=rtpmap:") ||
            line.starts_with("a=fmtp:") || line.starts_with("a=ssrc-group:") || line.starts_with("a=extmap:"))
            std::cerr << expected << " " << line << "\n";
    }
}
void Peer::publish(rtc::Description::Type type) {
    pc->setLocalDescription(type);
    wait_for("ICE gathering",
             [&] { return pc->gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
    auto sdp = std::string(pc->localDescription().value());
    trace_sdp(type == rtc::Description::Type::Offer ? "local-offer" : "local-answer", sdp);
    link.send({{"kind", type == rtc::Description::Type::Offer ? "offer" : "answer"}, {"sdp", sdp}});
}
bool Peer::candidate(const Json &m) {
    if (m.at("kind") != "candidate")
        return false;
    if (!m.at("candidate").is_null())
        pc->addRemoteCandidate(rtc::Candidate(m.at("candidate").get<std::string>()));
    return true;
}
void Peer::accept(std::string_view expected) {
    wait_for("SDP timeout", [&] {
        auto m = link.read(100);
        if (!m || candidate(*m))
            return false;
        if (m->at("kind") != expected)
            throw std::runtime_error("unexpected signal");
        auto sdp = m->at("sdp").get<std::string>();
        trace_sdp(expected, sdp);
        pc->setRemoteDescription(rtc::Description(sdp, std::string(expected)));
        return true;
    });
}
Peer::Peer(std::string address, bool sender, bool files) : link(address, sender) {
    configure_sctp();
    rtc::Configuration config;
    config.disableAutoNegotiation = true;
    config.forceMediaTransport = true;
    config.maxMessageSize = 262144;
    Incoming::enable_writes(config, state);
    pc = std::make_shared<rtc::PeerConnection>(config);
    pc->setMediaHandler(state);
    try {
        negotiate(sender, files);
    } catch (...) {
        std::cerr << "Setup failed with ICE " << pc->iceState() << " and connection " << pc->state() << '\n';
        throw;
    }
}
void Peer::negotiate(bool sender, bool files) {
    using Type = rtc::Description::Type;
    if (sender) {
        pc->onDataChannel([box = state](auto channel) {
            std::lock_guard lock(box->lock);
            box->channels.push_back(std::move(channel));
        });
        accept("offer");
        publish(Type::Answer);
        wait_for("SCTP open", [&] {
            if (auto m = link.read(0); m && !candidate(*m))
                throw std::runtime_error("unexpected negotiation");
            std::lock_guard lock(state->lock);
            return !state->channels.empty() && state->channels.front()->isOpen();
        });
        rtc::Description::Video desc("v0", rtc::Description::Direction::SendOnly);
        desc.addH264Codec(127, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f");
        desc.addRtxCodec(121, 127, 90000);
        desc.addSSRC(100, "display-0", "display-0", "display-0");
        desc.addRtxSSRC(100, 200, "display-0");
        desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        desc.rtpMap(127)->addFeedback("transport-cc");
        video = pc->addTrack(desc);
        publish(Type::Offer);
        accept("answer");
    } else {
        pc->onTrack([box = state](auto track) {
            std::lock_guard lock(box->lock);
            box->track = std::move(track);
        });
        streams = open_channels(*pc);
        publish(Type::Offer);
        accept("answer");
        accept("offer");
        publish(Type::Answer);
        wait_for("remote track", [&] {
            std::lock_guard lock(state->lock);
            video = state->track;
            return bool(video);
        });
    }
    wait_for("media open", [&] { return video->isOpen(); });
    if (files)
        enable_traffic(sender);
    trace_route();
}
// The thread that receives input delivers it. The session loop can be busy with a picture.
static bool immediate(const Channel &channel) {
    return channel.label == "input";
}
static void deliver(Competition &traffic, const Channel &channel, const rtc::message_variant &message) {
    const auto &data = std::get<rtc::binary>(message);
    traffic.receive(channel.label, {reinterpret_cast<const char *>(data.data()), data.size()}, unix_us());
}
void Peer::enable_traffic(bool sender) {
    wait_for("all data channels", [&] {
        if (sender) {
            std::lock_guard lock(state->lock);
            if (state->channels.size() != channels.size())
                return false;
            for (const auto &stream : state->channels) {
                auto i = std::ranges::find(channels, stream->label(), &Channel::label);
                if (i == channels.end())
                    throw std::runtime_error("unknown data channel");
                streams[i - channels.begin()] = stream;
            }
        }
        return std::ranges::all_of(streams, [](const auto &stream) { return stream && stream->isOpen(); });
    });
    auto notify = [weak = std::weak_ptr(state)] {
        if (auto box = weak.lock())
            box->wakeup.notify();
    };
    pc->onSctpWritable(notify);
    writer.emplace(*pc, streams);
    competition = std::make_shared<Competition>(sender, [this](std::string_view label, std::string_view bytes) {
        return writer->submit(label, bytes, Clock::now()) == Admission::Accepted;
    });
    competition->heard = [this](uint64_t sent) { writer->received(sent, Clock::now()); };
    competition->echoed = [this](int64_t age, uint64_t there) {
        writer->arrived(Clock::now() - std::chrono::microseconds(age), there);
    };
    for (size_t i = 0; i < streams.size(); ++i) {
        streams[i]->onBufferedAmountLow(notify);
        if (immediate(channels[i]))
            streams[i]->onMessage([traffic = competition, channel = channels[i]](rtc::message_variant message) {
                deliver(*traffic, channel, message);
            });
        else
            streams[i]->onAvailable(notify);
    }
}
void Peer::receive_traffic() {
    if (!competition)
        return;
    for (size_t i = 0; i < streams.size(); ++i)
        if (!immediate(channels[i]))
            while (auto message = streams[i]->receive())
                deliver(*competition, channels[i], *message);
}
Clock::time_point Peer::service_traffic(Clock::time_point deadline) {
    receive_traffic();
    auto due = competition->advance(unix_us());
    auto now = Clock::now();
    if (writer->flush(now) && writer->backlog())
        return now;
    if (due)
        deadline = std::min(deadline, now + std::chrono::microseconds(*due - unix_us()));
    return deadline;
}
void Peer::trace_route() const {
    rtc::Candidate local, remote;
    if (pc->getSelectedCandidatePair(&local, &remote))
        std::cerr << "route " << int(local.type()) << '/' << int(remote.type()) << " mid " << video->mid()
                  << '\n';
}
std::optional<Json> Peer::poll(int wait_ms) {
    auto m = link.read(wait_ms);
    if (!m || candidate(*m))
        return {};
    if (m->at("kind") != "finished")
        throw std::runtime_error("expected finished");
    return std::move(m->at("report"));
}
bool Peer::remote_done(int wait_ms) {
    auto msg = link.read(wait_ms, true);
    if (msg && !candidate(*msg))
        throw std::runtime_error("unexpected signal after final report");
    return link.eof();
}
void Peer::await_close() {
    auto until = Clock::now() + 5s;
    while (!remote_done(50)) {
        if (Clock::now() >= until)
            throw std::runtime_error("peer shutdown timed out");
    }
}
void Peer::receipt() {
    // The receive grace period has ended and the report file is closed.
    // Keep DTLS alive until the sender stops writing.
    link.finish_writing();
    await_close();
}
void Peer::finish(Json report) {
    link.send({{"kind", "finished"}, {"report", std::move(report)}});
}
} // namespace arc::sim
