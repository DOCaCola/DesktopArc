// SPDX-License-Identifier: MPL-2.0
// H.264 on the processor, for computers without a hardware encoder. Only
// Cisco's own builds of OpenH264 are used, because Cisco's patent license
// covers no others.
#pragma once
#include "encoder.hpp"
#include <filesystem>

namespace arc::encode {
Candidate openh264_encoder(const std::filesystem::path &library);
} // namespace arc::encode
