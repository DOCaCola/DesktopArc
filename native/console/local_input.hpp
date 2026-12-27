// SPDX-License-Identifier: MPL-2.0
// The keyboard and mouse of the host itself
#pragma once
#include "desktoparc.pb.h"
#include <optional>

namespace arc::console {
struct LocalInput {
    // GetTickCount when it happened
    uint32_t tick, age_ms;
};
// The newest input of the session. Empty if this process injected it. Windows
// keeps one time, so an injection hides the local input before it.
std::optional<LocalInput> last_local_input();
desktoparc::v1::LockKeys lock_keys();
} // namespace arc::console
