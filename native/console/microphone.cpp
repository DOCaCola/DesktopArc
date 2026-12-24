// SPDX-License-Identifier: MPL-2.0
#include "microphone.hpp"
#include "audio.hpp"
#include "worker_channel.hpp"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace arc::console {
using namespace std::chrono_literals;
namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t prefill = 2 * audio::frame_samples;
constexpr size_t max_packets = 6;
constexpr size_t max_frames = max_packets * audio::frame_samples;
struct Packet {
    Clock::time_point arrival;
    std::array<uint8_t, ipc::microphone_packet_limit> data;
    size_t size;
};
} // namespace

struct Microphone::Playback {
    std::mutex mutex;
    std::condition_variable changed;
    std::array<Packet, max_packets> packets;
    size_t first = 0, pending = 0;
    bool stopped = false;
    std::thread thread;

    Playback(const Microphone &owner, std::string endpoint)
        : thread([this, &owner, endpoint = std::move(endpoint)] {
              for (;;) {
                  try {
                      auto device = owner.open(endpoint);
                      play(*device);
                      return;
                  } catch (const std::exception &) {
                      owner.report(std::current_exception());
                      std::unique_lock lock(mutex);
                      if (changed.wait_for(lock, 1s, [&] { return stopped; }))
                          return;
                      pending = 0;
                  }
              }
          }) {}
    ~Playback() {
        {
            std::lock_guard lock(mutex);
            stopped = true;
        }
        changed.notify_one();
        thread.join();
    }
    void submit(const std::string &packet) {
        if (packet.empty() || packet.size() > ipc::microphone_packet_limit)
            return;
        std::lock_guard lock(mutex);
        if (pending == max_packets) {
            first = (first + 1) % max_packets;
            --pending;
        }
        auto &slot = packets[(first + pending++) % max_packets];
        slot.arrival = Clock::now();
        slot.size = packet.size();
        std::copy(packet.begin(), packet.end(), slot.data.begin());
        changed.notify_one();
    }
    void play(Cable &device) {
        auto limit = std::min(max_frames, device.capacity());
        if (limit < prefill)
            throw std::runtime_error("microphone render buffer cannot hold 20 ms");
        audio::Decoder decoder(audio::Layout::mono());
        std::array<float, audio::Decoder::max_frame_samples> samples;
        bool started = false;
        for (;;) {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return stopped || pending; });
            if (stopped)
                return;
            auto &slot = packets[first];
            first = (first + 1) % max_packets;
            --pending;
            if (Clock::now() - slot.arrival >= 60ms)
                continue;
            std::array<uint8_t, ipc::microphone_packet_limit> packet;
            auto size = slot.size;
            std::copy_n(slot.data.begin(), size, packet.begin());
            lock.unlock();
            std::span<float> mono;
            try {
                mono = decoder.decode_into({packet.data(), size}, samples);
            } catch (const std::runtime_error &) {
                // Invalid Opus must not reset a healthy device.
                continue;
            }
            auto total = device.queued() + mono.size();
            if (total > limit)
                continue;
            device.write(mono);
            if (!started && total >= prefill) {
                device.start();
                started = true;
            }
        }
    }
};

Microphone::Microphone(OpenCable open, std::function<void(std::exception_ptr)> report)
    : open(std::move(open)), report(std::move(report)) {}
Microphone::~Microphone() = default;
void Microphone::stop() {
    active.reset();
}
bool Microphone::dispatch(const desktoparc::v1::AgentCommand &command) {
    using Command = desktoparc::v1::AgentCommand;
    switch (command.body_case()) {
    case Command::kStartMicrophone: {
        stop();
        const auto &id = command.start_microphone().endpoint_id();
        if (id.empty() || id.find('\0') != std::string::npos)
            throw std::invalid_argument("missing or invalid microphone endpoint");
        active = std::make_unique<Playback>(*this, id);
        return true;
    }
    case Command::kStopMicrophone:
        stop();
        return true;
    case Command::kMicrophonePacket:
        if (active)
            active->submit(command.microphone_packet());
        return true;
    default:
        return false;
    }
}
} // namespace arc::console
