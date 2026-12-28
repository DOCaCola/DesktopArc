// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct_service.hpp"

namespace arc::host {
void supervise_user(const std::filesystem::path &program, DirectService &, uint32_t session,
                    std::stop_token cancel);
} // namespace arc::host
