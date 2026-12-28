// SPDX-License-Identifier: MPL-2.0
// Messages are handled on the thread that received their packet. Another
// connection of the same process must be able to open and close meanwhile.
#include <rtc/rtc.hpp>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>

using namespace std::chrono_literals;
namespace {
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
rtc::Configuration loopback() {
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    return config;
}
struct Pair {
    std::promise<void> offered, answered;
    std::promise<bool> handled;
    rtc::PeerConnection offerer{loopback()}, answerer{loopback()};
    std::shared_ptr<rtc::DataChannel> channel, remote;
    explicit Pair(std::function<bool()> handler) {
        using State = rtc::PeerConnection::GatheringState;
        offerer.onGatheringStateChange([this](State state) {
            if (state == State::Complete)
                offered.set_value();
        });
        answerer.onGatheringStateChange([this](State state) {
            if (state == State::Complete)
                answered.set_value();
        });
        answerer.onDataChannel([this, handler](auto incoming) {
            remote = std::move(incoming);
            remote->onMessage([this, handler](auto) { handled.set_value(handler()); });
        });
        channel = offerer.createDataChannel("control");
        channel->onOpen([this] { channel->send(rtc::binary(45)); });
        offered.get_future().get();
        answerer.setRemoteDescription(offerer.localDescription().value());
        answered.get_future().get();
        offerer.setRemoteDescription(answerer.localDescription().value());
    }
};
} // namespace
int main() try {
    std::future<bool> other;
    Pair first([&] {
        other = std::async(std::launch::async, [] {
            Pair second([] { return true; });
            return second.handled.get_future().wait_for(10s) == std::future_status::ready;
        });
        return other.wait_for(5s) == std::future_status::ready;
    });
    auto done = first.handled.get_future();
    require(done.wait_for(20s) == std::future_status::ready, "first connection");
    require(done.get() && other.get(), "a message handler held up another connection");
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
