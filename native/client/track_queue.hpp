// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "rtp.hpp"
#include <utility>

namespace arc::client {
// One queue per negotiated track, serialized by the session inbox mutex.
// A video overflow can bisect an access unit. Skip through the next RTP
// marker before allowing the new receiver to assemble any pictures.
class TrackQueue {
  public:
    struct Datagram {
        rtp::Time arrived;
        rtc::binary packet;
    };
    struct Batch {
        std::deque<Datagram> packets;
        size_t overruns = 0;
    };

  private:
    Batch batch;
    size_t bytes = 0;
    bool video, skip = false;

  public:
    explicit TrackQueue(bool video) : video(video) {}
    bool ready() const { return batch.overruns || !batch.packets.empty(); }
    void push(rtp::Time time, rtc::binary packet) {
        if (batch.packets.size() >= 4000 || bytes + packet.size() > 8 * 1024 * 1024) {
            batch.packets.clear();
            bytes = 0;
            ++batch.overruns;
            skip = video;
        }
        if (skip) {
            if (packet.size() >= 2 && (unsigned(packet[1]) < 192 || unsigned(packet[1]) > 223)) {
                if (auto parsed = rtp::Packet::parse(packet); parsed && parsed->marker)
                    skip = false;
            }
            return;
        }
        bytes += packet.size();
        batch.packets.push_back({time, std::move(packet)});
    }
    Batch take() {
        bytes = 0;
        return std::exchange(batch, {});
    }
};
} // namespace arc::client
