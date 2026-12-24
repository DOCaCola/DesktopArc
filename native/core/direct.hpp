// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"
#include <string>

namespace arc::direct {
enum class Kind { Offer, Answer };
struct ChangedKey : std::runtime_error {
    identity::Fingerprint observed;
    explicit ChangedKey(identity::Fingerprint value)
        : std::runtime_error("device key changed"), observed(value) {}
};
class Peer {
    identity::PublicKey key;
    identity::Role role;
    Peer(identity::PublicKey key, identity::Role role) : key(std::move(key)), role(role) {}

  public:
    static Peer host(identity::PublicKey authenticated) {
        return Peer(std::move(authenticated), identity::Role::Host);
    }
    static Peer accept(std::string_view hello, identity::Role expected_role, identity::Fingerprint expected);
    std::string verify(Kind, std::string_view message) const;
};
std::string hello(const identity::Device &, std::string_view name);
std::string sign(const identity::Device &, identity::Role, Kind, std::string_view sdp);
} // namespace arc::direct
