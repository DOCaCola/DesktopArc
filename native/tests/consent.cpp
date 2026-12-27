// SPDX-License-Identifier: MPL-2.0
#include "channels.hpp"
#include <atomic>
#include <cstring>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <sys/socket.h>
#include <thread>

extern "C" ssize_t __real_sendto(int, const void *, size_t, int, const sockaddr *, socklen_t);

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
struct Reply {
    sockaddr_storage address{};
    socklen_t length{};
    std::vector<uint8_t> bytes;
    unsigned count{};
};
std::map<int, Reply> replies;
std::mutex mutex;
std::atomic_bool hold, gap;
std::atomic_uint dropped;
bool pending_nomination;
std::atomic_uint nominations;

// The controlling peer can use an ICE pair before nomination completes.
// Lose only its USE-CANDIDATE checks so it stays in that state.
bool nomination(const uint8_t *p, size_t size) {
    if (size < 20 || p[0] != 0 || p[1] != 1 || std::memcmp(p + 4, "\x21\x12\xa4\x42", 4))
        return false;
    for (size_t i = 20; i + 4 <= size;) {
        if (p[i] == 0 && p[i + 1] == 0x25)
            return true;
        size_t length = size_t(p[i + 2]) * 256 + p[i + 3];
        i += 4 + ((length + 3) & ~size_t(3));
    }
    return false;
}
void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
void release() {
    std::lock_guard lock(mutex);
    check(replies.size() == 2, "both peers must have checked consent");
    for (auto &[fd, reply] : replies) {
        check(reply.count >= 2, "no newer check");
        auto n = __real_sendto(fd, reply.bytes.data(), reply.bytes.size(), 0,
                               reinterpret_cast<const sockaddr *>(&reply.address), reply.length);
        check(n == ssize_t(reply.bytes.size()), "could not forward delayed response");
    }
}
template <class Test> void wait(Test test, Clock::time_point deadline, const char *why) {
    while (!test()) {
        check(Clock::now() < deadline, why);
        std::this_thread::sleep_for(10ms);
    }
}
void run() {
    arc::configure_sctp();
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    rtc::PeerConnection sender(config), receiver(config);
    auto arrived = std::make_shared<std::promise<void>>();
    auto received = arrived->get_future();
    auto accepted = std::make_shared<std::promise<std::shared_ptr<rtc::DataChannel>>>();
    receiver.onDataChannel([arrived, accepted](auto stream) {
        stream->onMessage([arrived](rtc::message_variant) { arrived->set_value(); });
        accepted->set_value(stream);
    });
    auto channel = sender.createDataChannel("control");
    auto deadline = Clock::now() + 5s;
    auto exchange = [&](auto &from, auto &to, rtc::Description::Type type) {
        from.setLocalDescription(type);
        wait([&] { return from.gatheringState() == rtc::PeerConnection::GatheringState::Complete; },
             deadline, "gathering");
        auto sdp = from.localDescription().value();
        auto candidates = sdp.extractCandidates();
        to.setRemoteDescription(sdp);
        for (auto &candidate : candidates)
            to.addRemoteCandidate(candidate);
    };
    exchange(sender, receiver, rtc::Description::Type::Offer);
    exchange(receiver, sender, rtc::Description::Type::Answer);
    auto stream = accepted->get_future();
    check(stream.wait_until(deadline) == std::future_status::ready, "channel setup");
    auto remote = stream.get();
    wait([&] { return channel->isOpen() && remote->isOpen(); }, deadline, "channel open");
    using Ice = rtc::PeerConnection::IceState;
    auto expired = [](auto &peer) {
        return peer.iceState() == Ice::Failed || peer.iceState() == Ice::Closed;
    };
    if (pending_nomination) {
        wait([] { return nominations.load() > 0; }, deadline, "nomination never started");
        check(sender.iceState() == Ice::Connected && receiver.iceState() == Ice::Connected,
              "expected connected pair before nomination");
        auto start = Clock::now();
        channel->send("on the provisional route");
        check(received.wait_for(1s) == std::future_status::ready, "unusable route");
        std::this_thread::sleep_until(start + 29s);
        check(channel->isOpen() && remote->isOpen() && nominations > 1, "early close before nomination");
        wait([&] { return expired(sender) || expired(receiver); }, start + 31s, "late provisional expiry");
        std::cout << "Pending nomination expired after "
                  << std::chrono::duration<double>(Clock::now() - start).count() << " s\n";
        return;
    }
    wait([&] { return sender.iceState() == Ice::Completed && receiver.iceState() == Ice::Completed; },
         deadline, "nomination");
    hold = gap = true;
    channel->send("through the gap");
    std::this_thread::sleep_for(16s);
    auto renewed = Clock::now();
    release();
    std::this_thread::sleep_until(renewed + 6s);
    check(dropped > 5 && channel->isOpen() && remote->isOpen(), "SCTP closed before consent expired");
    gap = false;
    check(received.wait_until(renewed + 18s) == std::future_status::ready, "missing retransmission");
    // A replay of the same authenticated replies must not renew consent twice.
    std::this_thread::sleep_until(renewed + 19s);
    release();
    std::this_thread::sleep_until(renewed + 29500ms);
    check(channel->isOpen() && remote->isOpen(), "early expiry");
    wait([&] { return expired(sender) && expired(receiver); }, renewed + 31s, "late ICE expiry");
    // Channel cleanup runs asynchronously after the ICE state change.
    wait([&] { return channel->isClosed() && remote->isClosed(); }, renewed + 36s, "channel cleanup");
    std::cout << dropped << " missed transmissions, delivery resumed, both closed "
              << std::chrono::duration<double>(Clock::now() - renewed).count() << " s after renewal\n";
}
} // namespace

extern "C" ssize_t __wrap_sendto(int fd, const void *data, size_t size, int flags, const sockaddr *address,
                                 socklen_t length) {
    auto p = static_cast<const uint8_t *>(data);
    if (pending_nomination && nomination(p, size)) {
        ++nominations;
        return size;
    }
    if (hold && size >= 20 && p[0] == 1 && p[1] == 1 && !std::memcmp(p + 4, "\x21\x12\xa4\x42", 4)) {
        std::lock_guard lock(mutex);
        auto &reply = replies[fd];
        if (!reply.count++) {
            reply.bytes.assign(p, p + size);
            reply.length = length;
            std::memcpy(&reply.address, address, length);
        }
        return size;
    }
    if (gap && size && p[0] == 23) {
        ++dropped;
        return size;
    }
    return __real_sendto(fd, data, size, flags, address, length);
}
int main(int argc, char **argv) try {
    pending_nomination = argc == 2 && std::string_view(argv[1]) == "--pending";
    run();
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
