// SPDX-License-Identifier: MPL-2.0
#include "nearby_bridge.hpp"
#include "mdns.hpp"
#include <condition_variable>
#include <cstdio>
#include <mutex>

namespace {
using namespace arc::discovery;
void deliver(const Change &change, void *context, ArcNearbyEvent event) {
    auto &host = change.host;
    std::vector<const char *> addresses, adapters;
    for (auto &value : host.addresses)
        addresses.push_back(value.c_str());
    for (auto &value : host.adapters)
        adapters.push_back(value.c_str());
    auto platform = ARC_NEARBY_UNKNOWN;
    if (host.os)
        platform = *host.os == OS::Windows ? ARC_NEARBY_WINDOWS : ARC_NEARBY_MAC;
    ArcNearbyHost view{host.instance.c_str(),
                       host.hostname.c_str(),
                       host.key ? host.key->c_str() : nullptr,
                       platform,
                       host.port,
                       host.version.has_value(),
                       host.version.value_or(0),
                       addresses.data(),
                       addresses.size(),
                       adapters.data(),
                       adapters.size()};
    auto kind = change.kind == Change::Kind::Found     ? ARC_NEARBY_FOUND
                : change.kind == Change::Kind::Updated ? ARC_NEARBY_UPDATED
                                                       : ARC_NEARBY_LOST;
    event(context, kind, &view);
}
} // namespace

uint32_t arc_protocol_major() {
    return arc::protocol_major;
}

ArcNearby *arc_nearby_create() try {
    return new ArcNearby([](std::stop_token stop) { return query(local_network(), stop); },
                         std::chrono::seconds(5));
} catch (const std::exception &error) {
    std::fprintf(stderr, "Cannot start local discovery (%s)\n", error.what());
    return nullptr;
}

void arc_nearby_run(ArcNearby *handle, void *context, ArcNearbyEvent event) try {
    auto stop = handle->stop.get_token();
    Browser browser;
    std::mutex mutex;
    std::condition_variable_any wake;
    while (!stop.stop_requested()) {
        auto next = arc::Clock::now() + handle->interval;
        try {
            auto hosts = handle->query(stop);
            for (auto &change : browser.update(hosts)) {
                if (stop.stop_requested())
                    return;
                deliver(change, context, event);
            }
        } catch (const std::system_error &error) {
            std::fprintf(stderr, "Local discovery round failed (%s)\n", error.what());
        }
        std::unique_lock lock(mutex);
        wake.wait_until(lock, stop, next, [] { return false; });
    }
} catch (const std::exception &error) {
    std::fprintf(stderr, "Local discovery stopped (%s)\n", error.what());
}

void arc_nearby_stop(ArcNearby *handle) {
    handle->stop.request_stop();
}
void arc_nearby_destroy(ArcNearby *handle) {
    delete handle;
}

bool arc_wake_host(const char *const *adapters, size_t count, char *error, size_t capacity) try {
    std::vector<std::string> values;
    for (size_t i = 0; i < count; ++i)
        values.emplace_back(adapters[i]);
    wake(values, local_network().broadcasts);
    return true;
} catch (const std::exception &failure) {
    std::snprintf(error, capacity, "%s", failure.what());
    return false;
}
