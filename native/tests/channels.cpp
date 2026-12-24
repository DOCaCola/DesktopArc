// SPDX-License-Identifier: MPL-2.0
#include "channels.hpp"
#include <atomic>
#include <iostream>
#include <mutex>
#include <thread>
#ifdef __linux__
#include <sys/socket.h>
// Identify the sender socket from the isolated click. The subsequent
// outage affects only its DTLS application data, leaving ICE and reverse
// traffic on the other peer's socket intact.
static std::atomic_bool drop_next, outage;
static std::atomic_int sender_fd{-1};
static std::atomic_uint dropped;
extern "C" ssize_t __real_sendto(int, const void *, size_t, int, const sockaddr *, socklen_t);
extern "C" ssize_t __wrap_sendto(int fd, const void *data, size_t size, int flags, const sockaddr *address,
                                 socklen_t length) {
    if (size >= 13 && static_cast<const uint8_t *>(data)[0] == 23) {
        if (drop_next.exchange(false)) {
            sender_fd = fd;
            return ssize_t(size);
        }
        if (outage && fd == sender_fd) {
            ++dropped;
            return ssize_t(size);
        }
    }
    return __real_sendto(fd, data, size, flags, address, length);
}
#endif
namespace {
using namespace std::chrono_literals;
using namespace arc;
void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
template <typename F> void wait(F condition) {
    auto deadline = Clock::now() + 10s;
    while (!condition()) {
        check(Clock::now() < deadline, "data channel timeout");
        std::this_thread::sleep_for(1ms);
    }
}
struct Inbox {
    std::mutex mutex;
    std::map<std::string, std::vector<std::string>> data;
    std::vector<size_t> files_before_control;
};
void run() {
    configure_sctp();
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    config.maxMessageSize = 256 * 1024;
    rtc::PeerConnection sender(config), receiver(config);
    auto inbox = std::make_shared<Inbox>();
    auto accepted = std::make_shared<std::vector<std::shared_ptr<rtc::DataChannel>>>();
    auto listen = [inbox](const auto &stream, std::string label) {
        stream->onMessage([inbox, label](rtc::message_variant message) {
            auto &bytes = std::get<rtc::binary>(message);
            std::lock_guard guard(inbox->mutex);
            if (label == "control")
                inbox->files_before_control.push_back(inbox->data["files"].size());
            inbox->data[label].emplace_back(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        });
    };
    receiver.onDataChannel([inbox, accepted, listen](auto stream) {
        listen(stream, stream->label());
        std::lock_guard guard(inbox->mutex);
        accepted->push_back(stream);
    });
    auto streams = open_channels(sender);
    auto negotiate = [](auto &from, auto &to, rtc::Description::Type type) {
        from.setLocalDescription(type);
        wait([&] { return from.gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
        auto sdp = from.localDescription().value();
        auto candidates = sdp.extractCandidates();
        check(!candidates.empty(), "no local candidates");
        to.setRemoteDescription(sdp);
        for (auto &c : candidates)
            to.addRemoteCandidate(c);
    };
    negotiate(sender, receiver, rtc::Description::Type::Offer);
    negotiate(receiver, sender, rtc::Description::Type::Answer);
    wait([&] {
        std::lock_guard guard(inbox->mutex);
        return accepted->size() == channels.size() &&
               std::ranges::all_of(streams, [](auto &s) { return s->isOpen(); });
    });
    ChannelWriter out(streams);
    auto submit = [&](auto label, const std::string &value) {
        check(out.submit(label, value, Clock::now()) == Admission::Accepted, "admission failed");
    };
    auto received = [&](auto label, size_t count) {
        std::lock_guard guard(inbox->mutex);
        return inbox->data[label].size() == count;
    };
    submit("input", "revoked");
    submit("pointer", "revoked");
    submit("files", "discarded");
    submit("clipboard", "discarded");
    check(out.pending_transfer("files") && out.pending_transfer("clipboard"), "missing staged transfers");
    out.discard_transfers();
    check(!out.pending_transfer("files") && !out.pending_transfer("clipboard") && out.backlog() == 14,
          "transfer revocation must preserve queued input");
    for (int i = 0; i < 3; ++i)
        submit("clipboard", "text");
    check(out.submit_owned_control("attention", Clock::now()) == Admission::Accepted, "owned control");
    check(out.submit_gamepad(1, "one", Clock::now()) == Admission::Accepted, "gamepad 1");
    auto before = out.backlog();
    check(out.submit_gamepad(3, "three", Clock::now()) == Admission::Accepted, "gamepad 3");
    check(out.submit_gamepad(1, "1", Clock::now()) == Admission::Accepted && out.backlog() == before + 3,
          "replace one controller independently");
    out.discard_gamepad(3);
    check(out.backlog() == before - 2, "discard only the removed controller");
    out.discard_input();
    check(out.backlog() == 12, "discard only revoked input");
    while (out.flush(Clock::now())) {
    }
    check(out.dispatched("clipboard") == 3, "continue after immediate bulk send");
    wait([&] { return received("clipboard", 3); });
    submit("pointer", "expired");
    check(out.flush(Clock::now() + ChannelWriter::max_age) == 0 && !out.backlog(), "stale pointer");
    submit("pointer", "old");
    submit("pointer", "latest");
    check(out.flush(Clock::now()) == 1, "replaced pointer");
    wait([&] { return received("pointer", 1); });
    constexpr size_t chunk = 64 * 1024;
    auto file = [](size_t n) { return std::string(chunk, char(n)); };
    for (size_t n = 0; n < 15; ++n)
        submit("files", file(n));
    check(out.submit("files", file(15), Clock::now()) == Admission::Backpressure,
          "missing file backpressure");
    submit("control", std::string(chunk, 'a'));
    check(out.backlog() == ChannelWriter::capacity, "capacity");
    check(out.submit("presence", "busy", Clock::now()) == Admission::Dropped, "unreliable overload");
    check(out.submit("input", "click", Clock::now()) == Admission::Backpressure, "reliable overload");
    out.flush(Clock::now());
    check(out.dispatched("control") == 1 && out.dispatched("files") <= 1, "initial dispatch priority");
    submit("input", "click");
    size_t next = 15;
    bool interrupted = false;
    wait([&] {
        while (next < 64 && out.submit("files", file(next), Clock::now()) == Admission::Accepted)
            ++next;
        if (!interrupted && next >= 32) {
            submit("control", "during transfer");
            interrupted = true;
        }
        auto previous = out.dispatched("files");
        out.flush(Clock::now());
        check(out.dispatched("files") - previous <= 1, "bulk scheduling quantum");
        if (interrupted && out.dispatched("files") > previous)
            check(out.dispatched("control") == 2, "bulk traffic preempted control");
        check(out.backlog() <= ChannelWriter::capacity, "overflow");
        return received("files", 64) && received("control", 2) && received("input", 1);
    });
    {
        std::lock_guard guard(inbox->mutex);
        std::cout << "Control callbacks after " << inbox->files_before_control.at(0) << " and "
                  << inbox->files_before_control.at(1) << " chunks" << std::endl;
        check(inbox->files_before_control.at(0) == 0 && inbox->files_before_control.at(1) < 64,
              "control behind file traffic");
        check(inbox->data["input"].front() == "click", "backpressure retry");
        std::cout << "Control interrupted file transfer after " << inbox->files_before_control.at(1)
                  << " of 64 chunks" << std::endl;
        check(inbox->data["pointer"].front() == "latest", "old pointer delivered");
        for (size_t n = 0; n < 64; ++n)
            check(inbox->data["files"].at(n) == file(n), "file order or duplication");
    }
    std::cout << "1 MiB queue, 4 MiB ordered transfer and control priority passed" << std::endl;
    // Allow delayed SACKs for the batch to finish before the isolated click.
    std::this_thread::sleep_for(150ms);
    auto data = Input{1, 0, 1, 1, 100, 200, 1, 0, 42}.encode();
    std::string click(reinterpret_cast<const char *>(data.data()), data.size());
    submit("input", click);
    auto start = Clock::now();
#ifdef __linux__
    drop_next = true;
#endif
    check(out.flush(start) == 1, "click blocked");
    wait([&] { return received("input", 2); });
    auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    {
        std::lock_guard guard(inbox->mutex);
        check(inbox->data["input"].at(1) == click, "click content");
    }
#ifdef __linux__
    std::cout << "Isolated click recovered after " << delay.count() << " ms" << std::endl;
    check(!drop_next && delay >= 280ms && delay < 1500ms, "isolated click retransmission");

    auto input = [](const auto &peer) {
        auto it = std::ranges::find_if(peer, [](const auto &stream) { return stream->label() == "input"; });
        check(it != peer.end(), "missing input stream");
        return *it;
    };
    listen(input(streams), "reverse");
    std::shared_ptr<rtc::DataChannel> remote;
    {
        std::lock_guard guard(inbox->mutex);
        remote = input(*accepted);
    }

    // Fill SCTP until a complete record is waiting in libdatachannel.
    // Keep the application queue full while that write is blocked.
    outage = true;
    auto pump = [&] {
        while (next < 128 && out.submit("files", file(next), Clock::now()) == Admission::Accepted)
            ++next;
        out.flush(Clock::now());
        check(out.backlog() <= ChannelWriter::capacity, "recovery queue overflow");
    };
    wait([&] {
        pump();
        return std::ranges::any_of(streams, [](const auto &stream) {
            return stream->label() == "files" && stream->bufferedAmount() > 0;
        });
    });
    check(next < 128 && out.pending_transfer("files"), "expected queued file records");
    submit("control", "resume");
    remote->send(reinterpret_cast<const std::byte *>(click.data()), click.size());
    wait([&] { return received("reverse", 1); });
    // Stay disconnected through the first retransmission timeout.
    std::this_thread::sleep_for(400ms);
    check(dropped > 1 && received("files", 64) && received("control", 2), "one-way loss injection");
    outage = false;
    auto restored = Clock::now();
    wait([&] {
        pump();
        return received("files", 128) && received("control", 3);
    });
    auto recovery = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - restored);
    std::lock_guard guard(inbox->mutex);
    check(!out.backlog() && inbox->data["control"].at(2) == "resume", "control recovery");
    check(inbox->files_before_control.at(2) < 128, "control starved during recovery");
    check(inbox->data["reverse"] == std::vector<std::string>{click}, "reverse input lost or duplicated");
    for (size_t n = 64; n < 128; ++n)
        check(inbox->data["files"].at(n) == file(n), "recovery file order or duplication");
    std::cout << "Recovered 4 MiB and control in " << recovery.count() << " ms after losing "
              << dropped.load() << " datagrams" << std::endl;
#endif
}
} // namespace
int main() try {
    run();
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
