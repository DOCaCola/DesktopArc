// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "shell.hpp"
namespace arc::user {
inline uint64_t number(const wchar_t *text) {
    wchar_t *end;
    auto value = wcstoull(text, &end, 10);
    if (!value || *end)
        throw std::invalid_argument("invalid helper argument");
    return value;
}
void run_session(DWORD service, DWORD server_session, uint64_t nonce, fs::path downloads, fs::path send_to,
                 fs::path clipboard, decltype(&OleSetClipboard) place = OleSetClipboard);
enum class SendResult : LRESULT { unavailable, accepted, stale, denied, busy, invalid, too_large, unreadable, timeout };
SendResult send_selection(int argc, wchar_t **argv);
} // namespace arc::user
