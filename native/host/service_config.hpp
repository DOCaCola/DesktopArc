// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <system_error>
#include <windows.h>
#include <winsvc.h>

namespace arc::host {
// Run during service installation and upgrades on the newly opened SCM
// handle. Allow 10 seconds for display recovery, 5 + 2 for agent exit,
// and time to drain the worker and audit log.
inline constexpr DWORD preshutdown_ms = 30000;
inline void configure_preshutdown(SC_HANDLE service, auto change) {
    SERVICE_PRESHUTDOWN_INFO budget{preshutdown_ms};
    if (!change(service, SERVICE_CONFIG_PRESHUTDOWN_INFO, &budget))
        throw std::system_error(GetLastError(), std::system_category(), "configure service preshutdown");
}
inline void configure_failure_flag(SC_HANDLE service, auto change) {
    SERVICE_FAILURE_ACTIONS_FLAG flag{TRUE};
    if (!change(service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag))
        throw std::system_error(GetLastError(), std::system_category(), "enable recovery on reported failure");
}
inline void configure_installed_service(const wchar_t *name) {
    struct Handle {
        SC_HANDLE value;
        ~Handle() { if (value) CloseServiceHandle(value); }
    };
    Handle manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!manager.value)
        throw std::system_error(GetLastError(), std::system_category(), "open service control manager");
    Handle service{OpenServiceW(manager.value, name, SERVICE_CHANGE_CONFIG)};
    if (!service.value)
        throw std::system_error(GetLastError(), std::system_category(), "open installed service");
    configure_preshutdown(service.value, ChangeServiceConfig2W);
}
} // namespace arc::host
