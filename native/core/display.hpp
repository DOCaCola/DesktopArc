// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"

namespace arc::display {
using desktoparc::v1::ClientScreen;
using desktoparc::v1::Codec;
using desktoparc::v1::CodecCapability;
using desktoparc::v1::VirtualDisplaySpec;
inline unsigned quality_rate(desktoparc::v1::QualityPreference quality, unsigned kbps, uint64_t pixels,
                             unsigned full) {
    if (quality == desktoparc::v1::QUALITY_PREFERENCE_SMOOTHNESS || !pixels)
        return full;
    bool sharp = quality == desktoparc::v1::QUALITY_PREFERENCE_SHARPNESS;
    double affordable = kbps * 1000.0 / (pixels * (sharp ? 0.1 : 0.04));
    return unsigned(std::clamp<double>(affordable, std::min(full, sharp ? 15u : 30u), full));
}
inline uint32_t hz(uint32_t mhz) {
    return uint32_t((uint64_t(mhz) + 500) / 1000);
}
struct Mode {
    uint32_t width, height, hz;
    bool operator==(const Mode &) const = default;
    uint64_t area() const { return uint64_t(width) * height; }
};
std::vector<Mode> catalog(std::span<const ClientScreen> screens,
                          std::span<const VirtualDisplaySpec> requested,
                          std::span<const VirtualDisplaySpec> anticipated,
                          std::span<const VirtualDisplaySpec> saved);
std::optional<Mode> largest_fitting(std::span<const Mode> modes, const VirtualDisplaySpec &spec);
std::optional<CodecCapability> choose(std::span<const CodecCapability> encoders,
                                      std::span<const CodecCapability> decoders,
                                      std::optional<Codec> preferred, uint32_t width, uint32_t height);
} // namespace arc::display
