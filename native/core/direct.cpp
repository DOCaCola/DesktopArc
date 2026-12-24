// SPDX-License-Identifier: MPL-2.0
#include "direct.hpp"
#include "signals.hpp"

namespace arc::direct {
namespace {
const char *tag(Kind kind) {
    return kind == Kind::Offer ? "offer" : "answer";
}
} // namespace
std::string hello(const identity::Device &device, std::string_view name) {
    return wire::Json{{"type", "hello"},
                      {"protocol_major", protocol_major},
                      {"device_name", name},
                      {"device_key", device.public_key().encode()}}
        .dump();
}
Peer Peer::accept(std::string_view hello, identity::Role expected_role, identity::Fingerprint expected) {
    auto msg = wire::parse(wire::Link::Direct, hello);
    if (msg.at("type") != "hello" || msg.at("protocol_major") != protocol_major)
        throw std::invalid_argument("incompatible peer greeting");
    auto key = identity::PublicKey::parse(msg.at("device_key").get<std::string>());
    auto observed = key.fingerprint();
    if (observed != expected)
        throw ChangedKey(observed);
    return Peer(std::move(key), expected_role);
}
std::string sign(const identity::Device &device, identity::Role role, Kind kind, std::string_view sdp) {
    auto signature = device.sign(identity::Proof::description(role, sdp));
    return wire::Json{{"type", tag(kind)}, {"sdp", sdp}, {"signature", signature}}.dump();
}
std::string Peer::verify(Kind kind, std::string_view message) const {
    auto msg = wire::parse(wire::Link::Direct, message);
    if (msg.at("type") != tag(kind))
        throw std::invalid_argument("unexpected session description");
    auto sdp = msg.at("sdp").get<std::string>();
    if (!key.verify(identity::Proof::description(role, sdp), msg.at("signature").get<std::string>()))
        throw std::invalid_argument("untrusted DTLS fingerprint");
    return sdp;
}
} // namespace arc::direct
