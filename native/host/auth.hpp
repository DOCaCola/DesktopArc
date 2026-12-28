// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "signin.hpp"
namespace arc::host {
struct AccountName {
    std::string full, user;
    std::optional<std::string> domain;
};
std::optional<AccountName> split_account(std::string_view name);
Failure windows_failure(uint32_t error);
std::variant<Account, Failure> windows_account(std::string_view name, std::string_view password);
} // namespace arc::host
