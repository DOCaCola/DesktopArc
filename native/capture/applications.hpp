// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <string>
#include <string_view>
#include <windows.h>

namespace arc::apps {
std::string label(std::wstring_view raw);
DWORD process(HWND window);
std::string name(DWORD id);
std::string full_screen();
} // namespace arc::apps
