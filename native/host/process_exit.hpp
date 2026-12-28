// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "log.hpp"
#include <sstream>
#include <windows.h>

namespace arc::host {
// Records how a process that ended by itself exited. Writes nothing while the
// process still runs after a second.
inline void log_exit(const char *process, HANDLE handle, const char *stage = "") {
    DWORD code;
    if (WaitForSingleObject(handle, 1000) == WAIT_OBJECT_0 && GetExitCodeProcess(handle, &code)) {
        std::ostringstream line;
        line << process << " exited" << stage << " with 0x" << std::hex << code;
        log::write(log::Level::Error, line.str());
    }
}
} // namespace arc::host
