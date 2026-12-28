// SPDX-License-Identifier: MPL-2.0
#include "paired.hpp"
#include "state_file.hpp"

namespace arc::host {
Access load_pairings(const std::filesystem::path &directory, Verify verify) {
    auto path = directory / L"paired-devices.json";
    Access access(std::move(verify), [path](std::string_view text) { state::publish(path, text); });
    if (auto text = state::read(path))
        access.restore(*text);
    return access;
}
} // namespace arc::host
