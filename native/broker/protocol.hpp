// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"
#include "signals.hpp"
#include <functional>

namespace arc::broker {
using wire::Json;
using View = std::string_view;
struct Address {
    std::string origin, authority, host;
    uint16_t port;
    std::optional<identity::Fingerprint> pin;
    static Address parse(View);
};
// Called once after the TLS and WebSocket handshakes, on the link thread.
using Authenticate = std::function<Json(const Address &, View nonce)>;
struct Profile {
    identity::Device key;
    wire::DeviceRole role;
    std::string name, platform;
    Json describe() const;
    Json authenticate(const Address &, View nonce) const;
    Json poll(const Address &, View device_code) const;
    Json enroll(const Address &, View token) const;
};
struct Response {
    unsigned status;
    std::string body;
};
inline constexpr size_t body_limit = 1024 * 1024;
Response parse_response(View);
inline constexpr char authorize_path[] = "/v1/device/authorize", token_path[] = "/v1/device/token",
                      enroll_path[] = "/v1/device/enroll", connect_path[] = "/v1/connect";
enum class Mode { Automatic, Direct, Relay };
struct Server {
    std::string url, user, password;
};
struct Settings {
    Mode mode;
    std::vector<Server> servers;
    std::optional<std::string> proxy;
    bool port_mapping;
};
std::optional<Settings> ice_settings(Mode host, Mode client, const Json &relays,
                                     std::optional<std::string> proxy, bool port_mapping);
std::optional<std::string> proxy_url(View list);
std::string user_code();
std::string normalize(View);
std::string local_path(View);
std::string format_time(uint64_t);
struct RelayConfig {
    std::vector<std::string> urls;
    std::string secret;
};
Json relays_for(const std::optional<RelayConfig> &, View device, uint64_t now);
std::string random_token();
std::string random_id();
std::string challenge();
std::string decode_nonce(View);
} // namespace arc::broker
