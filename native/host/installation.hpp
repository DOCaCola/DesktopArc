// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "config.hpp"
#include "worker_process.hpp"
#include <vector>

namespace arc::host {
namespace fs = std::filesystem;
inline wchar_t service_name[] = L"DesktopArcHost";
inline constexpr wchar_t first_install_argument[] = L"--first-install";
inline constexpr wchar_t account_name[] = L"DesktopArcNetwork";
fs::path host_directory();
void require_system();
void check_directory(const fs::path &data);
inline constexpr wchar_t account_record[] = L"worker-account.dpapi";
void install_account(const fs::path &data);
void uninstall_account(const fs::path &data);
std::shared_ptr<arc::ipc::WorkerProcess> network(const fs::path &program);
struct Rule {
    std::wstring name;
    fs::path application;
    std::wstring ports;
    bool udp, public_profile;
};
std::vector<Rule> host_rules(const fs::path &, const HostConfig &);
} // namespace arc::host
