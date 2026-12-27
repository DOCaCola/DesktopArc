// SPDX-License-Identifier: MPL-2.0
#include "encoders.hpp"
#include "log.hpp"
#include "media_foundation.hpp"
#include "openh264.hpp"
#include <algorithm>
#include <iterator>

namespace arc::encode {
std::vector<Candidate> find_encoders(LUID adapter, const std::filesystem::path &openh264) {
    std::vector<Candidate> result;
    // Trouble with one interface leaves the encoders of the others.
    auto add = [&](auto find) {
        log::attempt([&] { std::ranges::move(find(), std::back_inserter(result)); });
    };
    add([&] { return media_foundation_encoders(adapter); });
    if (!openh264.empty())
        result.push_back(openh264_encoder(openh264));
    return result;
}
} // namespace arc::encode
