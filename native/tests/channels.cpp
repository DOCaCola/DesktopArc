// SPDX-License-Identifier: MPL-2.0
#include "channels.hpp"
#include <atomic>
#include <cstring>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#ifdef __linux__
#include <sys/socket.h>
// Identify the sender socket from the isolated click. The subsequent
// outage affects only its DTLS application data, leaving ICE and reverse
// traffic on the other peer's socket intact.
static std::atomic_bool drop_next, outage;
static std::atomic_int sender_fd{-1}, receiver_fd{-1};
static std::atomic_uint dropped, departures;
// The application data of one socket can also wait here.
struct Held {
    std::vector<std::byte> data;
    sockaddr_storage address{};
    socklen_t length = 0;
};
static std::mutex held_mutex;
static std::vector<Held> held;
static int held_fd = -1;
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
        if (fd == sender_fd)
            ++departures;
        else if (sender_fd >= 0)
            receiver_fd = fd;
        std::lock_guard guard(held_mutex);
        if (fd == held_fd) {
            auto &packet = held.emplace_back();
            auto first = static_cast<const std::byte *>(data);
            packet.data.assign(first, first + size);
            std::memcpy(&packet.address, address, length);
            packet.length = length;
            return ssize_t(size);
        }
    }
    return __real_sendto(fd, data, size, flags, address, length);
}
static void hold(int fd) {
    std::lock_guard guard(held_mutex);
    held_fd = fd;
}
static void release() {
    std::lock_guard guard(held_mutex);
    auto fd = std::exchange(held_fd, -1);
    for (const auto &packet : std::exchange(held, {}))
        __real_sendto(fd, packet.data.data(), packet.data.size(), 0,
                      reinterpret_cast<const sockaddr *>(&packet.address), packet.length);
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
// Video and a file transfer on a path with a queue of 40 ms. SCTP fills that
// queue while it has no fixed rate.
class SharedPath {
    struct Part {
        bool video;
        double bytes;
    };
    std::deque<Part> queue;
    Clock::time_point now = Clock::time_point{} + 100s, cut{};
    // Bits per second. The desired rate is the most that video uses.
    double capacity, desired, estimate;
    double queued = 0, video = 0, files = 0;
    VideoProgress progress{};

    double delay() const { return queued * 8 / capacity; }
    void add(bool video, double bytes) {
        bytes = std::min(bytes, capacity / 8 * .04 - queued);
        queue.push_back({video, bytes});
        queued += bytes;
    }
    void deliver(double room) {
        while (room > 0 && !queue.empty()) {
            auto &part = queue.front();
            auto bytes = std::min(room, part.bytes);
            (part.video ? video : files) += bytes;
            part.bytes -= bytes;
            queued -= bytes;
            room -= bytes;
            if (part.bytes <= 0)
                queue.pop_front();
        }
    }
    void report() {
        if (delay() > .025 && now - cut >= 300ms) {
            estimate *= .85;
            cut = now;
            ++progress.cuts;
        } else
            estimate = std::min({estimate * 1.004, desired, share.video_limit().value_or(desired)});
        progress.estimate = estimate;
        progress.delivered = uint64_t(video);
        share.update(progress, uint64_t(files),
                     std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(delay())), now);
    }

  public:
    BulkShare share;
    // Mb/s, and the part of the time with a queue of at least 15 ms
    struct Result {
        double video, files, queue;
    };
    explicit SharedPath(double mbps) : capacity(mbps * 1e6), desired(mbps * .8e6), estimate(mbps * .4e6) {}
    void change_capacity(double factor) { capacity *= factor; }
    Result run(int seconds, bool motion) {
        double video_before = video, files_before = files, waiting = 0;
        for (int ms = 0; ms < 1000 * seconds; ++ms, now += 1ms) {
            if (motion && ms % 17 == 0) {
                auto picture = size_t(.9 * estimate / 8 * .017);
                share.picture(picture, now);
                add(true, double(picture));
                progress.sent += picture;
            }
            auto rate = share.rate(now);
            add(false, rate ? rate * .001 : capacity);
            waiting += delay() >= .015;
            deliver(capacity / 8 * .001);
            if (ms % 50 == 0)
                report();
        }
        auto mbps = [&](double bytes) { return bytes * 8 / 1e6 / seconds; };
        return {mbps(video - video_before), mbps(files - files_before), waiting / (1000 * seconds)};
    }
};
void bulk_share() {
    auto expect = [](const char *stage, SharedPath::Result result, double video, double files) {
        std::cout << stage << " video " << result.video << " files " << result.files << " Mb/s, queue "
                  << result.queue << '\n';
        check(result.video >= video && result.files >= files && result.queue <= .25, stage);
    };
    for (double mbps : {10., 50., 200.}) {
        SharedPath path(mbps);
        path.run(15, true);
        // Video gets half of a slow path and .6 of a fast one.
        double video = mbps > 10 ? .48 : .41, files = mbps > 10 ? .42 : .48;
        expect("motion", path.run(10, true), video * mbps, files * mbps);
        path.run(3, false);
        expect("still picture", path.run(5, false), 0, .95 * mbps);
        path.run(3, true);
        expect("motion again", path.run(10, true), video * mbps, files * mbps);

        path.change_capacity(.5);
        path.run(5, true);
        expect("slower path", path.run(10, true), .4 * mbps / 2, .42 * mbps / 2);
        path.change_capacity(2);
        path.run(20, true);
        expect("restored path", path.run(10, true), video * mbps, files * mbps);

        path.share.finish();
        check(!path.share.video_limit(), "limit after the transfer");
    }
}
struct Inbox {
    std::mutex mutex;
    std::map<std::string, std::vector<std::string>> data;
    std::vector<size_t> files_before_control;
    std::vector<std::string> order;
};
std::shared_ptr<rtc::DataChannel> channel(const Channels &streams, std::string_view label) {
    return *std::ranges::find(streams, label, &rtc::DataChannel::label);
}
// A reader that stops holds the sender back. Messages the other way still
// arrive, and the rest follows once it reads again.
void full_receiver(const Channels &streams, const Channels &remote, Inbox &reverse) {
    constexpr size_t count = 6000, size = 1000;
    auto message = [](size_t n) {
        auto text = std::to_string(n);
        return text + std::string(size - text.size(), '.');
    };
    auto out = channel(streams, "clipboard"), in = channel(remote, "clipboard");
    in->onMessage(nullptr);
    for (size_t n = 0; n < count; ++n) {
        auto text = message(n);
        out->send(reinterpret_cast<const std::byte *>(text.data()), text.size());
    }
    std::this_thread::sleep_for(200ms);
    auto held = out->bufferedAmount(), waiting = in->availableAmount();
    std::cout << "A full receive queue with " << waiting << " bytes holds back " << held << std::endl;
    check(held >= size * count / 4 && waiting >= size * 1024 && waiting <= size * 1100, "full receive queue");
    channel(remote, "control")->send(rtc::binary{std::byte{1}});
    wait([&] {
        std::lock_guard guard(reverse.mutex);
        return reverse.data["control"].size() == 1;
    });
    for (size_t n = 0; n < count; ++n) {
        std::optional<rtc::message_variant> next;
        wait([&] { return bool(next = in->receive()); });
        auto &bytes = std::get<rtc::binary>(*next);
        check(std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()) == message(n),
              "message order after a full queue");
    }
    check(!in->receive() && !out->bufferedAmount(), "messages after a full queue");
    std::lock_guard guard(reverse.mutex);
    reverse.data.clear();
}
#ifdef __linux__
// A message waits behind an acknowledgment that lets more of a file leave.
// The application must still get the message first.
void read_first(rtc::PeerConnection &sender, const Channels &streams, const Channels &remote, Inbox &inbox) {
    auto count = [&](const char *label) {
        std::lock_guard guard(inbox.mutex);
        return inbox.data[label].size();
    };
    ChannelWriter out(streams);
    auto submit = [&](const char *label, const std::string &value) {
        check(out.submit(label, value, Clock::now()) == Admission::Accepted, "admission failed");
        out.flush(Clock::now());
    };
    // Two packets fill the window from the next acknowledgment on.
    sender.setSctpRate(1);
    submit("control", "window");
    std::this_thread::sleep_for(150ms);
    auto files = count("files");

    std::promise<void> busy, resume;
    std::promise<unsigned> clicked;
    channel(streams, "control")->onMessage([&](auto) {
        busy.set_value();
        resume.get_future().wait();
    });
    channel(streams, "input")->onMessage([&](auto) { clicked.set_value(departures); });
    channel(remote, "control")->send(rtc::binary{std::byte{1}});
    busy.get_future().wait();
    while (!out.pending_transfer("files"))
        submit("files", std::string(100000, 'f'));
    std::this_thread::sleep_for(50ms);
    channel(remote, "input")->send(rtc::binary{std::byte{2}});
    std::this_thread::sleep_for(50ms);
    unsigned before = departures;
    resume.set_value();
    auto passed = clicked.get_future().get() - before;
    std::cout << passed << " file packets passed a message that waited" << std::endl;
    check(!passed, "files passed a waiting message");
    sender.setSctpRate(0);
    wait([&] {
        out.flush(Clock::now());
        return count("files") == files + out.dispatched("files") && !out.backlog();
    });
}
// Fill SCTP with files while its first two packets wait. Control messages that
// follow must still arrive before the first file is complete.
void pass_files(rtc::PeerConnection &peer, const Channels &streams, Inbox &inbox, int fd) {
    auto count = [&](const char *label) {
        std::lock_guard guard(inbox.mutex);
        return inbox.data[label].size();
    };
    ChannelWriter out(streams);
    auto submit = [&](const char *label, const std::string &value) {
        check(out.submit(label, value, Clock::now()) == Admission::Accepted, "admission failed");
        out.flush(Clock::now());
    };
    // A minimal window applies from the next acknowledgment.
    peer.setSctpRate(1);
    auto controls = count("control") + 1, files = count("files");
    submit("control", "window");
    wait([&] { return count("control") == controls; });
    std::this_thread::sleep_for(150ms);

    hold(fd);
    // The receiver reads a message of this size in two parts.
    auto file = [](size_t n) { return std::string(100000, char(n)); };
    size_t sent = 0;
    while (!out.pending_transfer("files"))
        submit("files", file(sent++));
    for (int n = 0; n < 8; ++n)
        submit("control", std::to_string(n));
    check(sent > 10 && out.dispatched("control") == 9, "control waits for files to leave");
    release();
    wait([&] {
        out.flush(Clock::now());
        return count("files") == files + sent && count("control") == controls + 8;
    });
    peer.setSctpRate(0);
    std::lock_guard guard(inbox.mutex);
    for (size_t n = 0; n < 8; ++n) {
        check(inbox.data["control"].at(controls + n) == std::to_string(n), "control order");
        check(inbox.files_before_control.at(controls + n) == files, "control behind a file");
    }
    for (size_t n = 0; n < sent; ++n)
        check(inbox.data["files"].at(files + n) == file(n), "file content or order");
}
#endif
void run() {
    configure_sctp();
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    config.maxMessageSize = 256 * 1024;
    rtc::PeerConnection sender(config), receiver(config);
    auto inbox = std::make_shared<Inbox>(), reverse = std::make_shared<Inbox>();
    auto accepted = std::make_shared<std::vector<std::shared_ptr<rtc::DataChannel>>>();
    auto listen = [](const auto &stream, std::shared_ptr<Inbox> inbox) {
        stream->onMessage([inbox, label = stream->label()](rtc::message_variant message) {
            auto &bytes = std::get<rtc::binary>(message);
            std::lock_guard guard(inbox->mutex);
            inbox->order.push_back(label);
            if (label == "control")
                inbox->files_before_control.push_back(inbox->data["files"].size());
            inbox->data[label].emplace_back(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        });
    };
    receiver.onDataChannel([inbox, accepted, listen](auto stream) {
        listen(stream, inbox);
        std::lock_guard guard(inbox->mutex);
        accepted->push_back(stream);
    });
    auto streams = open_channels(sender);
    for (const auto &stream : streams)
        listen(stream, reverse);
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
    // The peer that opened the channels gave them their priorities.
    Channels remote;
    {
        std::lock_guard guard(inbox->mutex);
        std::ranges::transform(channels, remote.begin(), [&](auto &entry) {
            return *std::ranges::find(*accepted, entry.label, &rtc::DataChannel::label);
        });
    }
    {
        // Interactive messages leave in the order of their submission.
        ChannelWriter writer(streams);
        const std::vector<std::string> order{"input", "control", "pen", "control", "input"};
        for (const auto &label : order)
            check(writer.submit(label, label, Clock::now()) == Admission::Accepted, "admission failed");
        check(writer.flush(Clock::now()) == order.size(), "interactive messages blocked");
        wait([&] {
            std::lock_guard guard(inbox->mutex);
            return inbox->order.size() == order.size();
        });
        std::lock_guard guard(inbox->mutex);
        check(inbox->order == order, "order of interactive messages");
        inbox->data.clear();
        inbox->files_before_control.clear();
    }
    full_receiver(streams, remote, *reverse);
    listen(channel(remote, "clipboard"), inbox);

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

    pass_files(sender, streams, *inbox, sender_fd);
    pass_files(receiver, remote, *reverse, receiver_fd);
    read_first(sender, streams, remote, *inbox);
    listen(channel(streams, "control"), reverse);
    listen(channel(streams, "input"), reverse);
    next = 64;
    {
        std::lock_guard guard(inbox->mutex);
        inbox->data["files"].resize(next);
        inbox->data["control"].resize(2);
        inbox->files_before_control.resize(2);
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
    remote[1]->send(reinterpret_cast<const std::byte *>(click.data()), click.size());
    auto clicks = [&] {
        std::lock_guard guard(reverse->mutex);
        return reverse->data["input"];
    };
    wait([&] { return clicks().size() == 1; });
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
    check(clicks() == std::vector<std::string>{click}, "reverse input lost or duplicated");
    for (size_t n = 64; n < 128; ++n)
        check(inbox->data["files"].at(n) == file(n), "recovery file order or duplication");
    std::cout << "Recovered 4 MiB and control in " << recovery.count() << " ms after losing "
              << dropped.load() << " datagrams" << std::endl;
#endif
}
} // namespace
int main() try {
    bulk_share();
    run();
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
