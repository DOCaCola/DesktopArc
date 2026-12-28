// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "host_identity.hpp"
#include <optional>

namespace arc::identity::windows {
// The production service has a fixed machine key name. Integration tests
// have their own storage provider and per-test container name.
class Store {
    std::filesystem::path file;
    std::wstring provider, name;
    std::optional<Device> unseal() const;
    std::optional<Device> platform(bool create, std::string *unavailable = nullptr) const;
    Device seal() const;

  public:
    Store(const std::filesystem::path &directory, std::wstring provider, std::wstring name);
    HostIdentity open() const;
    HostIdentity first_start(std::string &reason) const;
    HostIdentity provision(HostStore kind) const;
};
HostIdentity first_start(const std::filesystem::path &data, std::string &reason);
} // namespace arc::identity::windows
