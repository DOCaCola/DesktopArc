// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "encoder.hpp"
#include <filesystem>
#include <windows.h>

namespace arc::encode {
// The encoders for the displays of a GPU, in the order of preference. The path
// of the OpenH264 library is empty if it is not installed.
std::vector<Candidate> find_encoders(LUID adapter, const std::filesystem::path &openh264);
} // namespace arc::encode
