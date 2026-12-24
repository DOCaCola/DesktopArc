// SPDX-License-Identifier: MPL-2.0
#include "microphone.hpp"
#include "audio.hpp"
#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

namespace {
using namespace std::chrono_literals;
using arc::console::Microphone;
using desktoparc::v1::AgentCommand;
using arc::audio::frame_samples;

void require(bool ok) {
    if (!ok)
        throw std::runtime_error("console microphone check failed");
}
void wait(const auto &ready) {
    auto until = std::chrono::steady_clock::now() + 4s;
    while (!ready()) {
        require(std::chrono::steady_clock::now() < until);
        std::this_thread::sleep_for(1ms);
    }
}
AgentCommand start(std::string id) {
    AgentCommand command;
    command.mutable_start_microphone()->set_endpoint_id(std::move(id));
    return command;
}
AgentCommand sample() {
    std::array<float, frame_samples> silence{};
    auto packet = arc::audio::Encoder(1, 32).push(silence).at(0);
    AgentCommand command;
    command.set_microphone_packet(packet.data(), packet.size());
    return command;
}
struct State {
    std::atomic_uint opens{}, closes{}, writes{}, queries{}, starts{}, errors{}, padding{};
    std::atomic_bool fail{};
};
struct Sink final : arc::console::Cable {
    State &state;
    explicit Sink(State &state) : state(state) { ++state.opens; }
    ~Sink() override { ++state.closes; }
    size_t capacity() const override { return 4800; }
    size_t queued() const override {
        auto result = state.padding.load();
        ++state.queries;
        return result;
    }
    void write(std::span<const float> samples) override {
        require(samples.size() == frame_samples);
        if (state.fail.exchange(false))
            throw std::runtime_error("device removed");
        state.padding += samples.size();
        ++state.writes;
    }
    void start() override {
        require(state.padding == 2 * frame_samples);
        ++state.starts;
    }
};
void run() {
    State state;
    Microphone mic(
        [&](const std::string &id) {
            require(state.opens == state.closes && id == (state.opens ? "second" : "first"));
            state.padding = 0;
            return std::make_unique<Sink>(state);
        },
        [&](std::exception_ptr) { ++state.errors; });
    auto packet = sample();
    require(!mic.dispatch({}) && mic.dispatch(packet) && state.opens == 0);
    require(mic.dispatch(start("first")));
    wait([&] { return state.opens == 1; });
    AgentCommand damaged;
    damaged.set_microphone_packet("\x03", 1);
    require(mic.dispatch(damaged));
    require(mic.dispatch(packet));
    wait([&] { return state.writes == 1; });
    require(state.queries == 1 && state.starts == 0);
    require(mic.dispatch(packet));
    wait([&] { return state.starts == 1; });
    for (unsigned i = 3; i <= 6; ++i) {
        require(mic.dispatch(packet));
        wait([&] { return state.writes == i; });
    }
    require(mic.dispatch(packet));
    wait([&] { return state.queries == 7; });
    state.padding = 0;
    require(mic.dispatch(packet));
    wait([&] { return state.queries == 8 && state.writes == 7; });
    require(state.starts == 1 && state.errors == 0);
    require(mic.dispatch(start("second")));
    wait([&] { return state.opens == 2; });
    require(state.closes == 1);
    state.fail = true;
    require(mic.dispatch(packet));
    wait([&] { return state.errors == 1; });
    // These samples belong to the unavailable device. Never play stale audio.
    for (int i = 0; i < 20; ++i)
        require(mic.dispatch(packet));
    wait([&] { return state.opens == 3; });
    require(mic.dispatch(packet));
    wait([&] { return state.writes == 8; });
    AgentCommand stop;
    stop.set_stop_microphone(true);
    require(mic.dispatch(stop) && mic.dispatch(packet));
    require(state.closes == 3 && state.writes == 8 && state.starts == 1 && state.errors == 1);
    try {
        mic.dispatch(start(std::string("id\0suffix", 9)));
        require(false);
    } catch (const std::invalid_argument &) {
    }
#ifdef _WIN32
    // Exercise apartment teardown and ID conversion without selecting a device.
    try {
        arc::console::open_cable("\xff");
        require(false);
    } catch (const std::system_error &failure) {
        require(failure.code().value() == ERROR_NO_UNICODE_TRANSLATION);
    }
#endif
}
} // namespace

int main() try {
    run();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
