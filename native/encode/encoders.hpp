// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "media_foundation.hpp"
#include <filesystem>
#include <windows.h>

namespace arc::encode {
// Own the platform runtime for the whole interval from discovery through
// destruction of the last display stream. An empty path disables OpenH264.
class Catalog {
    MediaFoundation media;
    std::filesystem::path openh264;

  public:
    explicit Catalog(std::filesystem::path path) : openh264(std::move(path)) {}
    std::vector<Candidate> find(LUID adapter) const;
};
} // namespace arc::encode
