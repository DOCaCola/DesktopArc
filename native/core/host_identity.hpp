// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"

namespace arc::identity {
enum class HostStore { Tpm, Dpapi };
struct HostIdentity {
    Device device;
    HostStore store;

    // The Windows service supplies its protected data directory. Normal
    // startup must never provision, rotate, or change the store of a key.
    static HostIdentity open(const std::filesystem::path &data);
};
} // namespace arc::identity
