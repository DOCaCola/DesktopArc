// SPDX-License-Identifier: MPL-2.0
#include "account_bridge.hpp"
#include "broker_session.hpp"
#include <cstdio>

namespace {
arc::broker::Mode mode_for(ArcRouteMode mode) {
    switch (mode) {
    case ARC_ROUTE_AUTOMATIC:
        return arc::broker::Mode::Automatic;
    case ARC_ROUTE_DIRECT:
        return arc::broker::Mode::Direct;
    case ARC_ROUTE_RELAY:
        return arc::broker::Mode::Relay;
    }
    throw std::invalid_argument("invalid broker connection mode");
}
std::optional<std::string> proxy_for(const char *value) {
    if (value)
        return std::string(value);
    return {};
}

struct HostStrings {
    std::string hex, display, short_id;
    std::vector<const char *> users;
    explicit HostStrings(const arc::client::AccountHost &host) {
        auto pin = host.key.fingerprint();
        hex = pin.hex();
        display = pin.groups();
        short_id = pin.short_id();
        for (auto &name : host.users)
            users.push_back(name.c_str());
    }
};
} // namespace

struct ArcAccount final : arc::client::AccountEvents {
    void *context;
    ArcAccountStatus status;
    ArcAccountDirectory directory;
    std::unique_ptr<arc::client::BrokerAccount> account;
    ArcAccount(void *context, ArcAccountStatus status, ArcAccountDirectory directory)
        : context(context), status(status), directory(directory) {}
    void connecting() override {
        status(context, ARC_ACCOUNT_CONNECTING, nullptr, nullptr, nullptr, nullptr);
    }
    void connected(const arc::client::AccountInfo &info) override {
        status(context, ARC_ACCOUNT_CONNECTED, info.device_id.c_str(), info.email.c_str(),
               info.display_name.c_str(), nullptr);
    }
    void removed() override { status(context, ARC_ACCOUNT_REMOVED, nullptr, nullptr, nullptr, nullptr); }
    void failed(const std::string &message) override {
        status(context, ARC_ACCOUNT_FAILED, nullptr, nullptr, nullptr, message.c_str());
    }
    void hosts(const std::vector<arc::client::AccountHost> &snapshot) override {
        std::vector<HostStrings> storage;
        std::vector<ArcAccountHost> rows;
        storage.reserve(snapshot.size());
        rows.reserve(snapshot.size());
        for (auto &host : snapshot) {
            auto &strings = storage.emplace_back(host);
            rows.push_back({host.id.c_str(), host.name.c_str(), host.platform.c_str(), strings.hex.c_str(),
                            strings.display.c_str(), strings.short_id.c_str(), host.online,
                            host.last_seen.has_value(), host.last_seen.value_or(0), strings.users.data(),
                            strings.users.size(), host.user_count});
        }
        directory(context, rows.data(), rows.size());
    }
};
arc::client::BrokerAccount &arc::client::native_account(ArcAccount *handle) {
    return *handle->account;
}
ArcAccount *arc_account_connect(const char *url, const char *proxy, const char *key_path,
                                const char *device_name, ArcRouteMode mode, void *context,
                                ArcAccountStatus status, ArcAccountDirectory directory, char *error,
                                size_t capacity) try {
    auto handle = std::make_unique<ArcAccount>(context, status, directory);
    arc::client::BrokerRoute route;
    route.address = arc::broker::Address::parse(url);
    route.proxy = proxy_for(proxy);
    route.mode = mode_for(mode);
    auto profile = arc::client::client_profile(arc::identity::Device::load_or_create(key_path), device_name);
    handle->account =
        std::make_unique<arc::client::BrokerAccount>(std::move(profile), std::move(route), handle.get());
    return handle.release();
} catch (const std::exception &failure) {
    std::snprintf(error, capacity, "%s", failure.what());
    return nullptr;
} catch (...) {
    std::snprintf(error, capacity, "failed to initialize broker account");
    return nullptr;
}
bool arc_account_set_network(ArcAccount *handle, ArcRouteMode mode, const char *proxy) try {
    handle->account->set_network(mode_for(mode), proxy_for(proxy));
    return true;
} catch (...) {
    return false;
}
bool arc_account_sign_out(ArcAccount *handle) try {
    handle->account->sign_out();
    return true;
} catch (...) {
    return false;
}
void arc_account_destroy(ArcAccount *handle) {
    handle->account.reset();
    delete handle;
}
