// SPDX-License-Identifier: MPL-2.0
#include "agent_media.hpp"
#include "worker_channel.hpp"
#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <source_location>
#include <semaphore>
#include <thread>

namespace {
using namespace arc::host;
using namespace arc::ipc;
using namespace std::chrono_literals;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("agent media check failed at line " + std::to_string(where.line()));
}
Frame sample(Kind kind, uint8_t display, uint64_t stamp, size_t length = 32) {
    return {kind, display, true, 1, stamp, stamp + 1, stamp + 2, std::vector<uint8_t>(length, uint8_t(stamp))};
}
FrameRef read(MediaFeed &feed, MediaWake wake = {}) {
    return std::get<FrameRef>(feed.take(std::move(wake)));
}
void distribution() {
    AgentMedia source;
    source.publish(sample(Kind::AudioFormat, 0, 1));
    auto primary = source.attach(1, true);
    auto secondary = source.attach(2, false);
    auto both = source.attach(3, true);
    auto muted = source.attach(3, false);
    auto layout = read(primary);
    check(layout && layout == read(both) && layout->kind == Kind::AudioFormat);
    unsigned a = 0, b = 0;
    check(!read(primary, [&] { ++a; }));
    check(!read(secondary, [&] { ++b; }));
    source.publish(sample(Kind::Audio, 0, 2));
    source.publish(sample(Kind::Video, 0, 3));
    check(a == 1 && !b);
    source.publish(sample(Kind::Video, 1, 4));
    check(a == 1 && b == 1);
    auto audio = read(both), first = read(both), second = read(both);
    check(audio && audio == read(primary) && audio->capture_us == 2);
    check(first && first == read(primary) && first == read(muted) && first->display == 0);
    check(second && second == read(secondary) && second == read(muted) && second->display == 1);
    check(!read(primary) && !read(secondary) && !read(both) && !read(muted));
    check(!read(muted, [&] { ++a; }));
    muted = source.attach(4, false);
    source.publish(sample(Kind::Video, 0, 5));
    check(a == 1 && !read(muted, [&] { ++b; }));
    source.stop();
    check(b == 2 && std::get<MediaEnd>(muted.take({})) == MediaEnd::AgentStopped);
    check(std::get<MediaEnd>(primary.take({})) == MediaEnd::AgentStopped);
    try {
        source.attach(1, true);
    } catch (const std::logic_error &) {
        return;
    }
    check(false);
}
void subscription() {
    AgentMedia source;
    source.publish(sample(Kind::AudioFormat, 0, 1));
    auto viewer = source.attach(1, true);
    viewer.listen(false);
    unsigned wakes = 0;
    check(!read(viewer, [&] { ++wakes; }));
    viewer.listen(true);
    viewer.listen(true);
    check(wakes == 1 && read(viewer)->capture_us == 1 && !read(viewer));
    source.publish(sample(Kind::Audio, 0, 2));
    source.publish(sample(Kind::Video, 0, 3));
    source.publish(sample(Kind::AudioFormat, 0, 4));
    viewer.listen(false);
    check(read(viewer)->capture_us == 3 && !read(viewer, [&] { ++wakes; }));
    source.publish(sample(Kind::AudioFormat, 0, 5));
    source.publish(sample(Kind::Audio, 0, 6));
    check(wakes == 1);
    viewer.listen(true);
    source.publish(sample(Kind::Audio, 0, 7));
    check(wakes == 2 && read(viewer)->capture_us == 5 && read(viewer)->capture_us == 7 && !read(viewer));
}
void overload() {
    AgentMedia source;
    auto slow = source.attach(1, false);
    auto current = source.attach(1, false);
    source.publish(sample(Kind::Video, 0, 1, media_window));
    check(read(current)->data.size() == media_window);
    source.publish(sample(Kind::Video, 0, 2));
    check(read(current)->capture_us == 2);
    check(std::get<MediaEnd>(slow.take({})) == MediaEnd::Overrun);
    slow = source.attach(1, false);
    for (unsigned i = 0; i < 513; ++i) {
        source.publish(sample(Kind::Video, 0, i, 1));
        check(read(current)->capture_us == i);
    }
    check(std::get<MediaEnd>(slow.take({})) == MediaEnd::Overrun);
}
void concurrent() {
    AgentMedia source;
    std::array<MediaFeed, 4> feeds;
    std::array<std::future<void>, 4> tasks;
    std::counting_semaphore<4> consumed{0};
    for (size_t i = 0; i < feeds.size(); ++i) {
        feeds[i] = source.attach(7, true);
        tasks[i] = std::async(std::launch::async, [&, i] {
            auto signal = std::make_shared<std::binary_semaphore>(0);
            for (unsigned n = 0; n < 4096; ++n) {
                auto item = read(feeds[i], [signal] { signal->release(); });
                if (!item) {
                    check(signal->try_acquire_for(3s));
                    item = read(feeds[i]);
                }
                check(item && item->capture_us == n);
                if (n % 128 == 127)
                    consumed.release();
            }
        });
    }
    for (unsigned n = 0; n < 4096; ++n) {
        source.publish(sample(n % 4 == 3 ? Kind::Audio : Kind::Video, uint8_t(n % 3), n, 2048));
        if (n % 128 == 127)
            for (size_t i = 0; i < feeds.size(); ++i)
                check(consumed.try_acquire_for(3s));
    }
    for (auto &task : tasks)
        task.get();
}
} // namespace
int main() {
    try {
        distribution();
        subscription();
        overload();
        concurrent();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
