// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <windows.h>
#include <string>

namespace arc::provider {
inline constexpr CLSID class_id{0xeb52d84a, 0x28c4, 0x4b7a, {0xa5, 0x7c, 0x6c, 0xe3, 0x33, 0x0f, 0x4f, 0x0a}};
inline constexpr wchar_t pipe_name[] = LR"(\\.\pipe\DesktopArcConsoleSignIn)";
inline std::wstring fixture_pipe() {
    return LR"(\\.\pipe\DesktopArcProviderFixture-)" + std::to_wstring(GetCurrentProcessId());
}
} // namespace arc::provider
