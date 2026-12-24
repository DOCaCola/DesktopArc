// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <rtc/rtc.hpp>
#include <array>
#include "identity.hpp"
#include <functional>
struct VideoSamples {
    std::array<rtc::binary, 3> frames;
};
struct BrokerSignals {
    arc::identity::Device host, client;
    arc::identity::PublicKey directory_host, incoming_client;
    std::function<std::string(arc::identity::Role, const std::string &)> exchange;
};
void addresses();
void exercise_session(std::string mode, VideoSamples *samples = nullptr,
                      const BrokerSignals *broker = nullptr);
