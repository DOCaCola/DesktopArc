// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_nearby.h"
#include "discovery.hpp"
#include <functional>
#include <stop_token>

struct ArcNearby {
    using Query = std::function<std::vector<arc::discovery::Host>(std::stop_token)>;
    Query query;
    std::chrono::milliseconds interval;
    std::stop_source stop;
    ArcNearby(Query query, std::chrono::milliseconds interval)
        : query(std::move(query)), interval(interval) {}
};
