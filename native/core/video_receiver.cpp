// SPDX-License-Identifier: MPL-2.0
#include "video_receiver.hpp"
#include <utility>

namespace arc::rtp {
VideoReceiver::VideoReceiver(VideoRoute route, VideoCodec codec, uint32_t local, ArrivalLog &arrivals,
                             Time start, std::function<void(binary)> send, std::function<void(Frame)> output)
    : route(route), local(local), arrivals(arrivals), reports(local), reorder(codec), now(start),
      next_probe(start + 1s), send(std::move(send)), output(std::move(output)) {
    if (route.pt > 127 || (route.rtx && (route.rtx->pt > 127 || route.rtx->pt == route.pt ||
                                        route.rtx->ssrc == route.primary)))
        throw std::invalid_argument("invalid video stream");
    reorder.nack = [this](uint16_t seq) { missing(seq); };
    reorder.stuck = [this] { request(); };
    reorder.lost = [this] {
        if (lost)
            lost();
        awaiting = true;
        request();
    };
    reorder.output = [this](Frame frame) {
        if (frame.key)
            awaiting = false;
        if (awaiting) {
            request();
            if (skipped)
                skipped(frame);
            return;
        }
        retry.reset();
        this->output(std::move(frame));
    };
}

void VideoReceiver::receive(Packet packet, Time arrival) {
    const bool primary = packet.ssrc == route.primary && packet.pt == route.pt;
    if (!primary && (!route.rtx || packet.ssrc != route.rtx->ssrc || packet.pt != route.rtx->pt))
        return;
    if (packet.twcc)
        arrivals.add(*packet.twcc, arrival);
    if (packet.payload.empty())
        return;
    if (primary)
        reports.arrival(packet.sequence, packet.timestamp, arrival);
    else {
        if (packet.payload.size() < 3)
            return;
        packet.sequence = get16(packet.payload, 0);
        packet.payload = packet.payload.subspan(2);
        ++repair_count;
    }
    now = arrival;
    reorder.insert(packet.sequence, packet.timestamp, packet.marker, packet.payload, arrival);
}

void VideoReceiver::control(Bytes compound, Time arrival) {
    while (compound.size() >= 4) {
        auto n = 4 * (get16(compound, 2) + 1);
        if (n > compound.size())
            return;
        if (auto reply = reports.process(compound.first(n), arrival, route.primary); !reply.empty())
            send(std::move(reply));
        compound = compound.subspan(n);
    }
}

void VideoReceiver::missing(uint16_t sequence) {
    // Reorder visits missing packets in extended sequence order. Each
    // Generic NACK entry describes its base plus the next 16 positions.
    if (!requests.empty()) {
        auto end = requests.size();
        auto distance = uint16_t(sequence - get16(requests, end - 4));
        if (distance >= 1 && distance <= 16) {
            put16(requests, end - 2, get16(requests, end - 2) | (1u << (distance - 1)));
            return;
        }
        if (end == 1120)
            flush_requests();
    }
    if (requests.empty()) {
        requests = feedback(1, 205, route.primary, 16);
        put32(requests, 4, local);
    } else
        requests.resize(requests.size() + 4);
    put16(requests, requests.size() - 4, sequence);
}

void VideoReceiver::flush_requests() {
    if (requests.empty())
        return;
    put16(requests, 2, requests.size() / 4 - 1);
    send(std::exchange(requests, {}));
}

void VideoReceiver::request() {
    if (retry && now < *retry)
        return;
    auto pli = feedback(1, 206, route.primary, 12);
    put32(pli, 4, local);
    send(std::move(pli));
    retry = now + 500ms;
}
void VideoReceiver::request_keyframe(Time time) {
    now = time;
    awaiting = true;
    request();
}
void VideoReceiver::poll(Time time) {
    now = time;
    if (now >= next_probe) {
        send(reports.receiver_reference(now));
        next_probe = now + 500ms;
    }
    reorder.poll(now, reports.rtt.value_or(100ms));
    flush_requests();
    if (retry && now >= *retry)
        request();
}
} // namespace arc::rtp
