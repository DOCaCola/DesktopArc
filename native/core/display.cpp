// SPDX-License-Identifier: MPL-2.0
#include "display.hpp"
#include <set>

namespace arc::display {
namespace {
uint32_t hz(uint32_t mhz) {
    return (uint64_t(mhz) + 500) / 1000;
}
constexpr std::pair<uint32_t, uint32_t> common[] = {{1280, 720},  {1600, 900},  {1920, 1080}, {1920, 1200},
                                                    {2560, 1440}, {2560, 1600}, {3440, 1440}, {3840, 2160}};
} // namespace
std::vector<Mode> catalog(std::span<const ClientScreen> screens,
                          std::span<const VirtualDisplaySpec> requested,
                          std::span<const VirtualDisplaySpec> anticipated,
                          std::span<const VirtualDisplaySpec> saved) {
    std::vector<Mode> modes;
    // The adapter adds a 60 Hz mode at each resolution. Account for it before
    // accepting a new size so the driver never truncates the requested list.
    auto add = [&](uint32_t w, uint32_t h, uint32_t refresh) {
        w &= ~1u;
        h &= ~1u;
        if (!w || !h || !refresh)
            return;
        size_t before = modes.size();
        for (auto rate : {refresh, 60u}) {
            Mode mode{w, h, rate};
            if (std::ranges::find(modes, mode) == modes.end())
                modes.push_back(mode);
        }
        if (modes.size() > 100)
            modes.resize(before);
    };
    auto append = [&](auto displays) {
        for (auto &d : displays)
            add(d.width_px(), d.height_px(), hz(d.refresh_mhz()));
    };
    append(requested);
    append(anticipated);
    for (auto &s : screens) {
        add(s.width_px(), s.height_px(), hz(s.refresh_mhz()));
        add(s.width_px(), s.height_px(), 60);
    }
    for (auto &s : screens)
        add(s.fullscreen_width_px(), s.fullscreen_height_px(), hz(s.refresh_mhz()));
    for (auto &s : screens)
        for (unsigned fraction : {90, 80, 75, 66, 60, 50})
            add(uint64_t(s.width_px()) * fraction / 100, uint64_t(s.height_px()) * fraction / 100,
                hz(s.refresh_mhz()));
    append(saved);
    for (auto [width, height] : common) {
        add(width, height, 60);
        for (auto &s : screens)
            add(width, height, hz(s.refresh_mhz()));
    }
    return modes;
}
std::optional<Mode> largest_fitting(std::span<const Mode> modes, const VirtualDisplaySpec &spec) {
    std::optional<Mode> best;
    for (auto mode : modes)
        if (mode.hz == hz(spec.refresh_mhz()) && mode.width <= spec.width_px() &&
            mode.height <= spec.height_px() && (!best || mode.area() >= best->area()))
            best = mode;
    return best;
}
std::optional<CodecCapability> choose(std::span<const CodecCapability> encoders,
                                      std::span<const CodecCapability> decoders,
                                      std::optional<Codec> preferred, uint32_t width, uint32_t height) {
    using namespace desktoparc::v1;
    auto fits = [&](auto &c) {
        return (!c.max_width() || c.max_width() >= width) && (!c.max_height() || c.max_height() >= height);
    };
    std::set<std::pair<int, uint32_t>> seen;
    for (auto &d : decoders) {
        if (!fits(d) || !seen.emplace(d.chroma(), d.bit_depth()).second)
            continue;
        for (auto codec : {preferred.value_or(CODEC_UNSPECIFIED), CODEC_AV1, CODEC_HEVC, CODEC_H264}) {
            if (codec == CODEC_UNSPECIFIED)
                continue;
            auto match = [&](auto &c) {
                return c.codec() == codec && c.chroma() == d.chroma() && c.bit_depth() == d.bit_depth() &&
                       fits(c);
            };
            if (!std::ranges::any_of(decoders, match))
                continue;
            auto encoder = std::ranges::find_if(encoders, match);
            if (encoder != encoders.end())
                return *encoder;
        }
    }
    return {};
}
} // namespace arc::display
