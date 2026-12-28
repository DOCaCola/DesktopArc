// SPDX-License-Identifier: MPL-2.0
#include "applications.hpp"
#include <iostream>
#include <stdexcept>

using namespace arc::apps;
int main() try {
    if (label(L"  Game\r\n\t\u202e\u0085.exe ") != "Game.exe" || !label(L"\n ").empty())
        throw std::runtime_error("control characters");
    std::wstring prefix(79, L'x');
    if (label(prefix + L"abc") != std::string(79, 'x') + "a" ||
        label(prefix + L"\U0001F3AE") != std::string(79, 'x') ||
        label(L"\U0001F3AE") != "\xf0\x9f\x8e\xae" ||
        label(std::wstring{wchar_t(0xd800), L'a', wchar_t(0xdc00)}) != "a")
        throw std::runtime_error("UTF-16 label");
    if (name(GetCurrentProcessId()) != "applications-test.exe")
        throw std::runtime_error("process name");
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
