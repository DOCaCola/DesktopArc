// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "portmap.hpp"
namespace arc::ice {
class Igd {
    struct State;
    std::unique_ptr<State> state;

  public:
    Igd(Network network, Endpoint local, std::stop_token stop);
    ~Igd();
    Lease create();
    Lease renew(Endpoint external);
    void remove(uint16_t port);
};
} // namespace arc::ice
