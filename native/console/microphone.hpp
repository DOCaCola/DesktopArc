// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <exception>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace arc::console {
// All methods and destruction run on the playback thread.
struct Cable {
    virtual ~Cable() = default;
    virtual size_t capacity() const = 0;
    virtual size_t queued() const = 0;
    virtual void write(std::span<const float> mono) = 0;
    virtual void start() = 0;
};
using OpenCable = std::function<std::unique_ptr<Cable>(const std::string &endpoint)>;
#ifdef _WIN32
std::unique_ptr<Cable> open_cable(const std::string &endpoint);
#endif

// One instance per agent connection. Dispatch commands serially. Report
// device failures on the playback thread without re-entering the dispatcher.
class Microphone {
    struct Playback;
    OpenCable open;
    std::function<void(std::exception_ptr)> report;
    std::unique_ptr<Playback> active;

  public:
    Microphone(OpenCable open, std::function<void(std::exception_ptr)> report);
    ~Microphone();
    bool dispatch(const desktoparc::v1::AgentCommand &command);
    void stop();
};
} // namespace arc::console
