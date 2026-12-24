// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"

namespace arc::identity {
// Private to the service identity backend. No worker operation receives this
// interface, the platform key handle or a caller-selectable signing context.
struct PlatformSigner {
    using Point = std::array<unsigned char, 65>;
    using Hash = std::span<const unsigned char, 32>;
    using Signature = std::array<unsigned char, 64>;
    virtual ~PlatformSigner() = default;
    virtual Point point() const = 0;
    virtual Signature sign(Hash) const = 0;
};
Device platform_device(std::shared_ptr<const PlatformSigner>);
} // namespace arc::identity
