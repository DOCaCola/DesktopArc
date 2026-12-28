// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace arc::host::state {
std::optional<std::string> read(const std::filesystem::path &path);
void publish(const std::filesystem::path &path, std::string_view contents);
} // namespace arc::host::state
