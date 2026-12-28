// SPDX-License-Identifier: MPL-2.0
#include "encoders.hpp"
#include "log.hpp"
#include "media_foundation.hpp"
#include "openh264.hpp"
#include "yuv444.hpp"
#include <algorithm>
#include <iterator>

namespace arc::encode {
std::vector<Candidate> Catalog::find(LUID adapter) const {
    std::vector<Candidate> result;
    // Trouble with one interface leaves the encoders of the others.
    auto add = [&](auto find) {
        log::attempt([&] { std::ranges::move(find(), std::back_inserter(result)); });
    };
    add([&] {
        Adapter gpu(adapter);
        switch (gpu.description.VendorId) {
        case 0x10de: return nvenc_encoders(gpu);
        case 0x8086: return vpl_encoders(gpu);
        default: return std::vector<Candidate>{};
        }
    });
    add([&] { return media_foundation_encoders(adapter); });
    if (!openh264.empty())
        result.push_back(openh264_encoder(openh264));
    return result;
}
} // namespace arc::encode
