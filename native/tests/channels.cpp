// SPDX-License-Identifier: MPL-2.0
#include "channels.hpp"
#include "../transport/video.hpp"
#include "session_wake.hpp"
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
// Feed 100 ms reports to the sender. The other clock runs seven seconds ahead.
struct SharedPath {
    BulkShare share;
    Clock::time_point now = Clock::time_point{} + 100s;
    uint64_t acknowledged = 0;
    VideoProgress video;

    BulkWindow step(std::chrono::milliseconds wait, size_t bytes, size_t flight, bool report = true) {
        now += 100ms;
        acknowledged += bytes;
        if (report) {
            auto there = std::chrono::duration_cast<std::chrono::microseconds>(
                now.time_since_epoch() + 7s - 20ms).count();
            share.received(there, now);
            share.arrived(now - 40ms - wait, there);
        }
        auto trip = 40ms + wait;
        share.update(video, {acknowledged, report ? trip : 0ms, trip, 200000, flight}, now);
        return share.window(now);
    }
    void clear(size_t bytes) {
        for (int i = 0; i < 4; ++i)
            step(0ms, bytes, 18000);
        check(share.window(now).mode == BulkWindow::Mode::Fixed, "post-drain echo did not settle");
    }
    void fill(size_t bytes) {
        for (int i = 0; i < 5; ++i)
            check(!step(0ms, bytes, 30000).limited(), "SCTP starts the transfer");
        for (int i = 0; i < 3; ++i)
            step(60ms, bytes, 80000);
        check(share.window(now).limited(), "standing queue");
    }
};
void bulk_share() {
    // At 10 Mb/s the video limit is 70%. Above the intersection the
    // original division of fast links still applies.
    for (auto [rate, limit] : {std::pair{10, 7}, {50, 29}, {200, 119}}) {
        SharedPath path;
        auto bytes = size_t(rate * 12500);
        path.fill(bytes);
        check(path.share.video_limit() == limit * 1e6, "video limit");
        path.clear(bytes);
        auto still = path.share.window(path.now);
        path.video.estimate = limit * 1e6;
        path.step(0ms, bytes, 30000);
        path.share.picture(100000, path.now);
        auto moving = path.share.window(path.now);
        check(moving.limited() && moving.bytes < still.bytes && moving.bytes >= 2400, "room for a picture");
        path.share.finish();
        const BulkWindow restart{size_t(rate * 6250)}; // 40 ms base plus 10 ms of queue
        check(!path.share.video_limit() && path.share.window(path.now) == restart, "transfer ended");
        path.share.finish();
        check(path.share.window(path.now + 2s) == restart, "idle flush changed slow start");
    }

    SharedPath faster;
    faster.fill(125000);
    faster.clear(125000);
    faster.share.finish();
    BulkWindow original{62500};
    check(faster.step(0ms, 125000, 62500) == original, "wait a round trip");
    check(faster.step(0ms, 125000, 62500, false) == original, "wait for a fresh round trip");
    check(faster.step(8ms, 125000, 62500) == original, "queue prevents growth");
    check(faster.step(0ms, 125000, 62500) == original, "queue interrupted the full window");
    check(faster.step(0ms, 125000, 62000) == original, "underfilled window");
    check(faster.step(0ms, 125000, 62500) == original, "first full report");
    check(faster.step(0ms, 125000, 62500) == BulkWindow{93750}, "increase by half");

    SharedPath brief;
    brief.share.finish();
    check(brief.share.window(brief.now) == BulkWindow{}, "idle before any file");
    brief.step(0ms, 65536, 0);
    brief.share.finish();
    check(brief.share.window(brief.now) == BulkWindow{UINT32_MAX}, "unknown path rate");

    SharedPath starting;
    for (int i = 0; i < 10; ++i)
        check(!starting.step(i < 4 ? 0ms : 60ms, 0, 30000).limited(), "no initial delivery");
    for (int i = 0; i < 5; ++i)
        starting.step(60ms, 62500, 80000);
    check(starting.share.window(starting.now).limited(), "delivery began");

    // A report received after drain can refer to an older message.
    SharedPath observe;
    observe.fill(62500);
    using Mode = BulkWindow::Mode;
    const auto ceiling = observe.share.window(observe.now);
    check(ceiling == BulkWindow{20000, Mode::Probe}, "deep initial test");
    observe.step(60ms, 30000, 20000);
    auto drained = observe.now;
    for (int i = 0; i < 4; ++i) {
        observe.now += 100ms;
        auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(drained.time_since_epoch() + 7s);
        observe.share.arrived(drained - (4 - i) * 1ms, (stamp + 20ms).count());
        observe.share.update({}, {observe.acknowledged, 40ms, 40ms, 200000, 20000}, observe.now);
        check(observe.share.window(observe.now).mode == Mode::Probe, "old feedback ended a test");
    }
    for (int i = 0; i < 2; ++i)
        check(observe.step(80ms, 1000, 20000) == ceiling, "file plateau too short");
    check(observe.step(80ms, 1000, 20000).mode == Mode::Resume, "standing after drainage");

    SharedPath weak;
    weak.video = {5e6, 0, 0};
    for (int i = 0; i < 5; ++i)
        weak.step(0ms, 62500, 30000);
    for (int i = 0; i < 3; ++i) {
        weak.video.sent += 40000;
        weak.video.delivered += 40000;
        weak.step(80ms, 22500, 80000);
    }
    auto request = weak.share.window(weak.now);
    check(request == BulkWindow{16825, Mode::Probe}, "ordinary allocation beside video");
    auto falling = weak;
    for (auto wait : {80ms, 75ms, 70ms, 60ms, 50ms, 40ms, 30ms})
        check(falling.step(wait, 10000, request.bytes) == request, "still draining a picture");
    auto fixed = falling.step(20ms, 10000, request.bytes);
    check(fixed.mode == Mode::Fixed, "picture drained");
    for (int i = 0; i < 4; ++i)
        check(weak.step(80ms, 10000, request.bytes) == request, "video plateau too short");
    check(weak.step(80ms, 10000, request.bytes) == BulkWindow{0, Mode::Resume}, "resume SCTP after plateau");

    // A check entered from fixed control sets a slow-start threshold
    // beside video, leaving the live congestion window to the transport.
    auto next = fixed;
    BulkWindow previous;
    for (int i = 0; i < 40 && next.mode == Mode::Fixed; ++i) {
        previous = next;
        falling.video.sent += 40000;
        falling.video.delivered += 40000;
        next = falling.step(80ms, 22500, 80000);
    }
    check(next.mode == Mode::Probe, "missing video return check");
    for (int i = 0; i < 8 && next.mode == Mode::Probe; ++i)
        next = falling.step(80ms, 10000, next.bytes);
    check(next.mode == Mode::Threshold && next.bytes >= previous.bytes && !falling.share.video_limit(),
          "video handover lowered the prior window");

    // With a two-packet floor there may be no reduction to measure.
    // Persistent wait then leaves SCTP in charge.
    SharedPath floor;
    for (int i = 0; i < 5; ++i)
        floor.step(0ms, 1000, 2400);
    for (int i = 0; i < 3; ++i)
        floor.step(60ms, 1000, 2400);
    check(floor.share.window(floor.now) == BulkWindow{2400, Mode::Probe}, "minimum flight probe");
    for (int i = 0; i < 3; ++i)
        floor.step(60ms, 1000, 2400);
    check(floor.share.window(floor.now).mode == Mode::Probe, "minimum flight needs a plateau");
    check(floor.step(60ms, 1000, 2400).mode == Mode::Probe, "minimum flight plateau too short");
    floor.step(60ms, 1000, 2400);
    check(floor.share.window(floor.now) == BulkWindow{0, Mode::Resume}, "minimum flight took ownership");

    // With no video, compare the 60 kB reduction at 10 Mb/s to the
    // observed drop. 34 ms of relief suffices, 33 ms does not.
    for (auto relief : {33ms, 34ms}) {
        SharedPath file;
        file.fill(125000);
        file.step(60ms, 30000, 20000);
        auto action = file.step(60ms - relief, 30000, 20000);
        if (relief == 33ms) {
            check(action.mode == Mode::Probe, "one sample without relief");
            check(file.step(27ms, 30000, 20000).mode == Mode::Probe, "100 ms without relief");
            action = file.step(27ms, 30000, 20000);
        }
        check(action.mode == (relief == 34ms ? Mode::Fixed : Mode::Resume), "file drain at measured rate");
    }

    SharedPath silent;
    silent.fill(62500);
    for (int i = 0; i < 12; ++i)
        check(silent.step(60ms, 0, 30000, false).limited(), "silence during a check");
    check(silent.step(0ms, 0, 30000).limited() && silent.share.video_limit() == 3.5e6,
          "zero delivery must retain the last rate");

    SharedPath path;
    path.fill(62500);
    path.clear(62500);
    auto window = path.share.window(path.now);
    for (int i = 0; i < 40 && window.limited(); ++i)
        window = path.step(80ms, i < 8 ? 40000 : 15000, window.mode == BulkWindow::Mode::Probe ? 5000 : 20000);
    check(window.mode == BulkWindow::Mode::Start && window.bytes && !path.share.video_limit(), "handover");
    for (int i = 0; i < 100; ++i)
        check(path.step(80ms, 1000, 3000) == window, "do not remeasure a throttled file");
    for (int i = 0; i < 60 && !window.limited(); ++i)
        window = path.step(80ms, 62500, 60000);
    check(window.mode == BulkWindow::Mode::Probe, "recheck at restored delivery");
    for (int i = 0; i < 20; ++i)
        check(path.step(0ms, 50000, 10000).limited(), "queue drained");
    check(path.share.video_limit() >= 2.8e6, "delivery after competition");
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
    ChannelWriter out(sender, streams);
    auto submit = [&](const char *label, const std::string &value) {
        check(out.submit(label, value, Clock::now()) == Admission::Accepted, "admission failed");
        out.flush(Clock::now());
    };
    // Two packets fill the window from the next acknowledgment on.
    sender.setSctpWindow(2560, rtc::SctpWindowMode::Fixed);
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
    sender.setSctpWindow(0, rtc::SctpWindowMode::Resume);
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
    ChannelWriter out(peer, streams);
    auto submit = [&](const char *label, const std::string &value) {
        check(out.submit(label, value, Clock::now()) == Admission::Accepted, "admission failed");
        out.flush(Clock::now());
    };
    // A minimal window applies from the next acknowledgment.
    peer.setSctpWindow(2560, rtc::SctpWindowMode::Fixed);
    check(peer.sctpProgress().fixed == 2560, "fixed window applied");
    auto controls = count("control") + 1, files = count("files");
    submit("control", "window");
    wait([&] { return count("control") == controls; });
    std::this_thread::sleep_for(150ms);

    auto wake = std::make_shared<SessionWake>();
    peer.onSctpWritable([wake] { wake->notify(); });
    hold(fd);
    // The receiver reads a message of this size in two parts.
    auto file = [](size_t n) { return std::string(100000, char(n)); };
    size_t sent = 0;
    while (!out.pending_transfer("files"))
        submit("files", file(sent++));
    for (int n = 0; n < 8; ++n)
        submit("control", std::to_string(n));
    check(sent == 2 && out.dispatched("control") == 9, "one record at each stage");
    check(!wake->wait(Clock::now() + 10ms), "premature queue notification");
    release();
    // Nothing polls the writer or the SCTP counters while the transfer is blocked.
    check(wake->wait(Clock::now() + 4s), "no wake from a SACK");
    check(out.flush(Clock::now()) == 1 && !out.pending_transfer("files"),
          "session did not dispatch the waiting record on wake");
    peer.onSctpWritable(nullptr);
    auto sample = peer.sctpQueue();
    check(sample.lowestRoundTrip.count() > 0 && peer.sctpQueue().lowestRoundTrip.count() > 0 &&
          peer.sctpProgress().lowestRoundTrip.count() > 0, "queue read consumed the minimum RTT");
    std::cout << "SACK woke session and dispatched pending record with RTT sample intact" << std::endl;
    wait([&] {
        out.flush(Clock::now());
        return count("files") == files + sent && count("control") == controls + 8;
    });
    peer.setSctpWindow(0, rtc::SctpWindowMode::Resume);
    check(!peer.sctpProgress().fixed, "window released");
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
        ChannelWriter writer(sender, streams);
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
        inbox->order.clear();
    }
    {
        // This peer states a smaller limit than the largest pointer shape.
        ChannelWriter writer(sender, streams);
        check(writer.ready("cursor", 256 * 1024) && !writer.ready("cursor", 256 * 1024 + 1),
              "size that the peer accepts");
        // The next shape waits until the peer confirms this one.
        const std::string shape(100000, 's');
        check(writer.submit("cursor", shape, Clock::now()) == Admission::Accepted &&
              !writer.ready("cursor", 1), "shape admission");
        writer.flush(Clock::now());
        check(!writer.ready("cursor", 1) && writer.ready("cursor-pos", 1), "shape in SCTP");
        wait([&] { return writer.ready("cursor", 1); });
        std::lock_guard guard(inbox->mutex);
        check(inbox->data["cursor"].size() == 1 && inbox->data["cursor"][0] == shape, "confirmed shape");
        inbox->data.clear();
        inbox->order.clear();
    }
    {
        // The client opened the channels. Keep a host file ready while a
        // synthetic 4 Mb/s path builds a queue. The window is applied to
        // the real host SCTP association and the real video estimator.
        rtc::SctpProgress path{};
        path.bytesPending = 160000;
        path.window = 200000;
        path.flight = 80000;
        ChannelWriter host(receiver, remote, [&] { return path; });
        direct::Video video(receiver);
        video.compete(host);
        video.configure({});
        auto before = video.estimate().kbps;
        auto now = Clock::now();
        std::string file(65537, 'x');
        check(host.submit("files", file, now) == Admission::Accepted &&
              host.submit("files", file, now) == Admission::Backpressure, "host file queue");
        for (auto delay : {0ms, 0ms, 0ms, 0ms, 0ms, 60ms, 60ms, 60ms}) {
            now += 100ms;
            auto there = std::chrono::duration_cast<std::chrono::microseconds>(
                now.time_since_epoch() + 7s - 20ms).count();
            host.received(there, now);
            host.arrived(now - 40ms - delay, there);
            path.bytesAcknowledged += 50000;
            path.lowestRoundTrip = path.roundTrip = 40ms + delay;
            host.picture(22000, now);
            video.share_path(now);
        }
        check(video.estimate().kbps < before, "file did not reduce video estimate");
        check(host.submit("control", "reply", now) == Admission::Accepted, "control lacked room");
        host.flush(now);
        auto applied = receiver.sctpProgress();
        check(applied.fixed || applied.probe, "host SCTP limit not applied");
        wait([&] {
            std::lock_guard guard(reverse->mutex);
            return !reverse->data["control"].empty() && !reverse->data["files"].empty();
        });
        {
            std::lock_guard guard(reverse->mutex);
            check(reverse->files_before_control.front() == 0, "host reply behind waiting file");
            reverse->files_before_control.clear();
            reverse->data.clear();
            reverse->order.clear();
        }
        receiver.setSctpWindow(0, rtc::SctpWindowMode::Resume);
    }
    full_receiver(streams, remote, *reverse);
    listen(channel(remote, "clipboard"), inbox);

    ChannelWriter out(sender, streams);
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
    for (auto label : {"files", "clipboard"}) {
        submit(label, std::string(max_channel_message, 'o'));
        check(out.submit(label, "next", Clock::now()) == Admission::Backpressure, "oversize admission");
        out.discard_transfers();
    }
    submit("files", file(0));
    check(out.submit("files", file(1), Clock::now()) == Admission::Backpressure,
          "missing file backpressure");
    // Fill the rest with reliable messages to test the global bound independently.
    for (size_t n = 0; n < 14; ++n)
        submit("input", file(n));
    check(out.backlog() == 15 * chunk, "interactive room after bulk backpressure");
    submit("control", std::string(chunk, 'a'));
    check(out.backlog() == ChannelWriter::capacity, "capacity");
    check(out.submit("presence", "busy", Clock::now()) == Admission::Dropped, "unreliable overload");
    check(out.submit("input", "click", Clock::now()) == Admission::Backpressure, "reliable overload");
    out.discard_input();
    out.flush(Clock::now());
    check(out.dispatched("control") == 1 && out.dispatched("files") <= 1, "initial dispatch priority");
    submit("input", "click");
    size_t next = 1;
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

    // Block an ordered record while SCTP still has socket buffer space.
    outage = true;
    auto pump = [&] {
        while (next < 128 && out.submit("files", file(next), Clock::now()) == Admission::Accepted)
            ++next;
        out.flush(Clock::now());
        check(out.backlog() <= ChannelWriter::capacity, "recovery queue overflow");
    };
    wait([&] {
        pump();
        return out.pending_transfer("files") && sender.sctpQueue().bytesPending > 0;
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
