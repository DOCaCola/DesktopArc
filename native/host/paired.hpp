// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "signin.hpp"
#include <filesystem>

namespace arc::host {
// The installation owns the protected data directory. Preview sessions use
// their own in-memory Access and never open the installed pairing store.
Access load_pairings(const std::filesystem::path &data_directory, Verify verify);
} // namespace arc::host
