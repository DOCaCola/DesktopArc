// SPDX-License-Identifier: MPL-2.0
#pragma once
namespace arc::host {
inline constexpr wchar_t provider_key[] =
    LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{EB52D84A-28C4-4B7A-A57C-6CE3330F4F0A})";
inline constexpr wchar_t provider_class[] =
    LR"(SOFTWARE\Classes\CLSID\{EB52D84A-28C4-4B7A-A57C-6CE3330F4F0A})";
} // namespace arc::host
