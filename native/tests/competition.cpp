// SPDX-License-Identifier: MPL-2.0
#include "competition.hpp"
#include "files.hpp"
#include <deque>
#include <sstream>

namespace {
using namespace arc;
using desktoparc::v1::FileMessage;
using sim::Competition;
struct Packet {
    std::string label, data;
};
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("competing traffic contract");
}
void reject(Competition &peer, const Packet &packet, int64_t at) {
    try {
        peer.receive(packet.label, packet.data, at);
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("malformed traffic accepted");
}
void deliver(std::deque<Packet> &pending, Competition &peer, int64_t at) {
    while (!pending.empty()) {
        auto &packet = pending.front();
        peer.receive(packet.label, packet.data, at);
        pending.pop_front();
    }
}
} // namespace

int main() {
    constexpr int64_t start = 1000000;
    std::deque<Packet> down, up;
    unsigned allowed = 0;
    Competition host(true, [&](auto label, auto data) {
        if (label == "files") {
            if (!allowed)
                return false;
            --allowed;
        }
        down.push_back({std::string(label), std::string(data)});
        return true;
    });
    Competition client(false, [&](auto label, auto data) {
        up.push_back({std::string(label), std::string(data)});
        return true;
    });
    unsigned echoes = 0;
    host.heard = client.heard = [](uint64_t sent) { require(sent > 0); };
    client.echoed = [](int64_t age, uint64_t at) { require(age == 20000 && at > 0); };
    host.echoed = [&](int64_t age, uint64_t at) {
        require(age == 100000 && at == uint64_t(start + 1020000 + 100000 * echoes));
        ++echoes;
    };
    require(!client.advance(start));
    allowed = 1;
    host.start(start);
    deliver(down, client, start + 10000);
    deliver(up, host, start + 20000);
    // Without acknowledgments the source stops exactly at the file window.
    allowed = 256;
    host.advance(start + 30000);
    require(down.size() == files::window / files::chunk_size);
    reject(client, down[1], start + 35000);
    auto damaged = down.front();
    FileMessage message;
    require(message.ParseFromString(damaged.data));
    message.mutable_chunk()->mutable_data()->back() ^= 1;
    damaged.data = message.SerializeAsString();
    reject(client, damaged, start + 35000);
    auto original = down.front();
    deliver(down, client, start + 40000);
    reject(client, original, start + 41000);
    require(up.size() == files::window / files::ack_interval);
    host.advance(start + 50000);
    require(down.empty());
    deliver(up, host, start + 60000);
    require(client.advance(start + 70000) == start + 1000000);
    for (unsigned tick = 0; tick < 800; tick++) {
        const auto now = start + 1000000 + 50000LL * tick;
        client.advance(now);
        deliver(up, host, now + 10000);
        allowed = 1;
        host.advance(now + 10000);
        deliver(down, client, now + 20000);
    }
    require(echoes == 390);
    std::ostringstream tx, rx;
    host.finish(tx);
    client.finish(rx);
    require(tx.str().find("load_host,800,41960000\n") != std::string::npos);
    require(rx.str().find("load_return,2000000,2020000\n") != std::string::npos);
    require(rx.str().find("load_end,") != std::string::npos);
}
