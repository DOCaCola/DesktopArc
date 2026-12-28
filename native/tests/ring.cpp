// SPDX-License-Identifier: MPL-2.0
#include "ring.hpp"
#include <array>
#include <iostream>
#include <new>
#include <thread>

using namespace arc::ipc;
namespace {
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
template <class F> void reject(F attempt) {
    try {
        attempt();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("invalid mapping accepted");
}
Frame frame(unsigned n, size_t size) {
    return {Kind(1 + n % 3),
            uint8_t(n % 4),
            n % 3 == 0,
            1,
            n,
            n + 1,
            n + 2,
            std::vector<uint8_t>(size, uint8_t(n)),
            n + 3};
}
struct Mapping {
    alignas(Header) std::array<uint8_t, sizeof(Header) + 1024> bytes{};
    Ring rx = Ring::initialize(bytes), tx = Ring::attach(bytes);
    Header &header() { return *std::launder(reinterpret_cast<Header *>(bytes.data())); }
};
void capacity() {
    using enum WriteResult;
    Mapping m;
    require(m.tx.push(frame(0, 600)) == TooLarge && m.tx.push(frame(1, 464)) == Written &&
                m.rx.pop() == frame(1, 464),
            "half capacity");
    Mapping q;
    for (unsigned i = 0; i < 5; i++)
        require(q.tx.push(frame(i, 150)) == Written, "write");
    require(q.tx.push(frame(5, 150)) == Full && q.rx.pop() == frame(0, 150) &&
                q.tx.push(frame(5, 150)) == Written,
            "reclaim after read");
    for (unsigned i = 1; i <= 5; i++)
        require(q.rx.pop() == frame(i, 150), "order");
    require(!q.rx.pop(), "drain");
    bool small = false, marker = false;
    for (unsigned i = 0; i < 1000; i++) {
        auto item = frame(i, (i * 31) % 400);
        auto before = q.header().write.load();
        require(q.tx.push(item) == Written, "push");
        auto skip = q.header().write.load() - before - ((48 + item.data.size() + 7) & ~size_t(7));
        small |= skip && skip < 48;
        marker |= skip >= 48;
        require(q.rx.pop() == item && !q.rx.pop(), "wrap");
    }
    require(small && marker, "both skips");
}
void malformed() {
    Mapping m;
    auto &h = m.header();
    reject([&] { Ring::attach(Bytes(m.bytes).subspan(1)); });
    reject([&] { Ring::attach(Bytes(m.bytes).first(400)); });
    h.write = 8;
    reject([&] { m.rx.pop(); });
    h.write = 1032;
    reject([&] { m.rx.pop(); });
    h.write = 0;
    h.read = 8;
    reject([&] { m.tx.push(frame(1, 10)); });
    for (auto offset : {0, 4, 8, 10}) {
        Mapping bad;
        bad.tx.push(frame(0, 1));
        bad.bytes[sizeof(Header) + offset] = 255;
        reject([&] { bad.rx.pop(); });
        require(bad.header().read == 0, "invalid read published");
    }
    Mapping wire;
    wire.tx.push(frame(0, 1));
    auto p = wire.bytes.data() + 192;
    require(wire.bytes[0] == 0x32 && wire.bytes[1] == 0x52 && wire.bytes[2] == 0x41 &&
                wire.bytes[3] == 0x44 && wire.bytes[64] == 56 && wire.bytes[128] == 0 && p[0] == 56 &&
                p[4] == 1 && p[8] == 1 && p[10] == 1 && p[11] == 1 && p[24] == 1 && p[32] == 2 && p[40] == 3,
            "wire layout");
}
void concurrent() {
    Mapping m;
    constexpr unsigned count = 20000;
    std::jthread producer([&](std::stop_token stop) {
        for (unsigned n = 0; n < count && !stop.stop_requested(); n++) {
            auto item = frame(n, n % 350);
            while (m.tx.push(item) == WriteResult::Full && !stop.stop_requested())
                std::this_thread::yield();
        }
    });
    for (unsigned n = 0; n < count; n++) {
        std::optional<Frame> next;
        while (!(next = m.rx.pop()))
            std::this_thread::yield();
        require(*next == frame(n, n % 350), "publication order");
    }
}
} // namespace
int main() try {
    capacity();
    malformed();
    concurrent();
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
