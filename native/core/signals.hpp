// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <nlohmann/json.hpp>

namespace arc::wire {
using Json = nlohmann::json;
enum class Link { Direct, ToBroker, FromBroker };
enum class Field {
    String,
    U32,
    U64,
    Strings,
    OptionalString,
    Boolean,
    Role,
    Mode,
    Reason,
    Failure,
    Signal,
    Account,
    Host,
    Hosts,
    Client,
    Relays
};
using Schema = std::initializer_list<std::pair<const char *, Field>>;
using enum Field;

inline void check(const Json &value, Field field);
inline void fields(const Json &value, Schema schema) {
    for (auto [name, field] : schema) {
        if (field == OptionalString && !value.contains(name))
            continue;
        check(value.at(name), field);
    }
}
inline void one_of(const Json &value, std::initializer_list<const char *> options) {
    for (auto item : options)
        if (value == item)
            return;
    throw std::invalid_argument("invalid protocol enum");
}
inline void check(const Json &v, Field field) {
    switch (field) {
    case String:
        if (v.is_string())
            return;
        break;
    case U32:
        if (v.is_number_unsigned() && v.get<uint64_t>() <= UINT32_MAX)
            return;
        break;
    case U64:
        if (v.is_number_unsigned())
            return;
        break;
    case Boolean:
        if (v.is_boolean())
            return;
        break;
    case OptionalString:
        if (v.is_null() || v.is_string())
            return;
        break;
    case Signal:
        if (v.is_object())
            return;
        break;
    case Mode:
        return one_of(v, {"automatic", "direct_only", "relay_only"});
    case Role:
        return one_of(v, {"host", "client"});
    case Failure:
        return one_of(v, {"offline", "unknown_host", "rate_limited", "version"});
    case Reason:
        return one_of(v, {"ended", "busy", "replaced", "shutdown", "connection_lost", "client_outdated",
                          "host_outdated", "access_removed", "idle_timeout", "time_limit", "error"});
    case Strings:
    case Hosts:
        if (!v.is_array())
            break;
        for (auto &elem : v)
            check(elem, field == Hosts ? Host : String);
        return;
    case Host:
        if (v.contains("last_seen") && !v.at("last_seen").is_null())
            check(v.at("last_seen"), U64);
        return fields(v, {{"device_id", String},
                          {"name", String},
                          {"platform", String},
                          {"key", String},
                          {"online", Boolean},
                          {"users", Strings},
                          {"user_count", U32}});
    case Account:
        return fields(v, {{"email", String}, {"display_name", String}});
    case Client:
        return fields(v,
                      {{"device_id", String}, {"key", String}, {"name", String}, {"account_name", String}});
    case Relays:
        return fields(v, {{"urls", Strings}, {"username", String}, {"credential", String}, {"expires", U64}});
    }
    throw std::invalid_argument("invalid protocol field");
}
struct UnknownBrokerMessage : std::invalid_argument {
    UnknownBrokerMessage() : std::invalid_argument("unknown broker signal") {}
};
inline Json parse(Link link, std::string_view text) {
    if (text.size() > max_frame)
        throw std::length_error("signal too large");
    int depth = 0;
    auto msg = Json::parse(text, [&](int level, Json::parse_event_t, Json &) {
        depth = std::max(depth, level);
        if (depth > 32)
            throw std::invalid_argument("excessive JSON depth");
        return true;
    });
    const auto &tag = msg.at("type").get_ref<const std::string &>();
    if (link == Link::Direct) {
        if (tag == "hello")
            fields(msg, {{"device_key", String}, {"device_name", String}, {"protocol_major", U32}});
        else if (tag == "offer" || tag == "answer")
            fields(msg, {{"sdp", String}, {"signature", String}});
        else if (tag == "candidate")
            fields(msg, {{"candidate", OptionalString}});
        else if (tag == "bye")
            fields(msg, {{"reason", Reason}, {"message", String}});
        else
            throw std::invalid_argument("unknown direct signal");
    } else if (tag == "signal") {
        fields(msg, {{"session_id", String}, {"signal", Signal}});
    } else if (link == Link::ToBroker) {
        if (tag == "authenticate")
            fields(msg, {{"key", String},
                         {"name", String},
                         {"platform", String},
                         {"protocol_major", U32},
                         {"signature", String}});
        else if (tag == "resume")
            fields(msg, {{"session_ids", Strings}});
        else if (tag == "connect")
            fields(msg, {{"request_id", U32}, {"host", String}, {"mode", Mode}});
        else if (tag == "presence")
            fields(msg, {{"users", Strings}, {"user_count", U32}});
        else if (tag != "leave")
            throw std::invalid_argument("unknown client signal");
    } else {
        if (tag == "challenge")
            fields(msg, {{"nonce", String}});
        else if (tag == "welcome")
            fields(msg, {{"device_id", String}, {"account", Account}, {"relays", Relays}});
        else if (tag == "hosts")
            fields(msg, {{"hosts", Hosts}});
        else if (tag == "host_changed")
            fields(msg, {{"host", Host}});
        else if (tag == "host_removed")
            fields(msg, {{"device_id", String}});
        else if (tag == "incoming")
            fields(msg, {{"session_id", String}, {"client", Client}, {"mode", Mode}, {"relays", Relays}});
        else if (tag == "session")
            fields(msg, {{"request_id", U32}, {"session_id", String}, {"host", String}, {"relays", Relays}});
        else if (tag == "connect_failed") {
            fields(msg, {{"request_id", U32}, {"reason", Failure}});
            if (msg.contains("retry_after") && !msg.at("retry_after").is_null())
                check(msg.at("retry_after"), U32);
            if (msg.contains("update_side") && !msg.at("update_side").is_null())
                check(msg.at("update_side"), Role);
        } else if (tag == "session_ended")
            fields(msg, {{"session_id", String}});
        else if (tag != "unknown_device")
            throw UnknownBrokerMessage();
    }
    return msg;
}
// Only the established link permits extensions. A malformed known
// message or an unexpected authentication response is still an error.
inline std::optional<Json> broker_update(std::string_view text) {
    try {
        return parse(Link::FromBroker, text);
    } catch (const UnknownBrokerMessage &) {
        return {};
    }
}
// Keep the envelope in protocol order and the forwarded signal opaque.
inline std::string broker_signal(std::string_view session_id, const Json &signal) {
    check(signal, Field::Signal);
    nlohmann::ordered_json message = {{"type", "signal"}, {"session_id", session_id}, {"signal", signal}};
    auto text = message.dump();
    if (text.size() > max_frame)
        throw std::length_error("signal too large");
    return text;
}
enum class ConnectFailure { Offline, UnknownHost, RateLimited, Version };
enum class DeviceRole { Host, Client };
inline std::string connection_failed(uint32_t request, ConnectFailure reason,
                                     std::optional<uint32_t> retry_after = {},
                                     std::optional<DeviceRole> update_side = {}) {
    static constexpr std::array reasons{"offline", "unknown_host", "rate_limited", "version"};
    nlohmann::ordered_json message = {
        {"type", "connect_failed"}, {"request_id", request}, {"reason", reasons.at(size_t(reason))}};
    if (retry_after)
        message["retry_after"] = *retry_after;
    if (update_side)
        message["update_side"] = *update_side == DeviceRole::Host ? "host" : "client";
    return message.dump();
}
} // namespace arc::wire
