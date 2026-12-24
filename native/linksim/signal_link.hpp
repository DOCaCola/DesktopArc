// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "scene.hpp"

namespace arc::sim {
class SignalLink {
    int fd = -1;
    std::string buffer;
    bool closed = false;

  public:
    SignalLink(std::string address, bool listen);
    ~SignalLink();
    SignalLink(const SignalLink &) = delete;
    SignalLink &operator=(const SignalLink &) = delete;
    void send(const Json &msg);
    std::optional<Json> read(int wait_ms, bool finishing = false);
    bool eof() const { return closed; }
    void finish_writing();
};
} // namespace arc::sim
