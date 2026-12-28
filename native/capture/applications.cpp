// SPDX-License-Identifier: MPL-2.0
#include "applications.hpp"
#include <filesystem>
#include <cstring>
#include <shellapi.h>
#include <vector>
#include <winver.h>

namespace arc::apps {
namespace {
std::filesystem::path executable(DWORD id) {
    auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!process)
        return {};
    std::wstring path(32768, 0);
    DWORD length = DWORD(path.size());
    auto ok = QueryFullProcessImageNameW(process, 0, path.data(), &length);
    CloseHandle(process);
    if (!ok)
        return {};
    path.resize(length);
    return path;
}
std::string description(const std::filesystem::path &path) {
    DWORD unused;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), &unused);
    if (!size || size > 1024 * 1024)
        return {};
    std::vector<BYTE> bytes(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, bytes.data()))
        return {};
    void *value = nullptr;
    UINT count = 0;
    WORD locale[2];
    if (!VerQueryValueW(bytes.data(), LR"(\VarFileInfo\Translation)", &value, &count) || count < sizeof locale)
        return {};
    std::memcpy(locale, value, sizeof locale);
    wchar_t field[80];
    std::swprintf(field, std::size(field), LR"(\StringFileInfo\%04x%04x\FileDescription)",
                  unsigned(locale[0]), unsigned(locale[1]));
    if (!VerQueryValueW(bytes.data(), field, &value, &count) || !count)
        return {};
    return label({static_cast<const wchar_t *>(value), count});
}
} // namespace

// Version resources and process names can contain arbitrary UTF-16. Limit
// the label before converting, without splitting a surrogate pair.
std::string label(std::wstring_view raw) {
    std::wstring clean;
    for (size_t i = 0; i < raw.size() && clean.size() < 80; ++i) {
        auto c = raw[i];
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || (c >= 0x200b && c <= 0x200f) ||
            (c >= 0x2028 && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff)
            continue;
        if (IS_HIGH_SURROGATE(c)) {
            if (i + 1 == raw.size() || !IS_LOW_SURROGATE(raw[i + 1]) || clean.size() == 79)
                continue;
            clean += c;
            clean += raw[++i];
        } else if (!IS_LOW_SURROGATE(c))
            clean += c;
    }
    auto first = clean.find_first_not_of(L' ');
    if (first == clean.npos)
        return {};
    auto view = std::wstring_view(clean).substr(first, clean.find_last_not_of(L' ') - first + 1);
    std::string text(view.size() * 3, 0);
    text.resize(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, view.data(), int(view.size()),
                                    text.data(), int(text.size()), nullptr, nullptr));
    return text;
}
DWORD process(HWND window) {
    DWORD id = 0;
    GetWindowThreadProcessId(window, &id);
    return id;
}
std::string name(DWORD id) {
    auto text = label(executable(id).filename().native());
    return text.empty() ? "process " + std::to_string(id) : text;
}
std::string full_screen() {
    QUERY_USER_NOTIFICATION_STATE state;
    if (FAILED(SHQueryUserNotificationState(&state)) || state != QUNS_RUNNING_D3D_FULL_SCREEN)
        return {};
    auto path = executable(process(GetForegroundWindow()));
    if (path.empty())
        return {};
    auto text = description(path);
    return text.empty() ? label(path.stem().native()) : text;
}
} // namespace arc::apps
