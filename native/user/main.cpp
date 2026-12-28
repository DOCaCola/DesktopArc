// SPDX-License-Identifier: MPL-2.0
#include "session_windows.hpp"

int wmain(int argc, wchar_t **argv) {
    using namespace arc::user;
    try {
        if (argc >= 2 && std::wstring_view(argv[1]) == L"send") {
            const wchar_t *reason = L"The DesktopArc file helper is unavailable.";
            switch (send_selection(argc, argv)) {
            case SendResult::accepted: return 0;
            case SendResult::unavailable: break;
            case SendResult::stale: reason = L"The receiving client changed. Reopen the Send to menu."; break;
            case SendResult::denied: reason = L"No connected client may receive files."; break;
            case SendResult::busy: reason = L"Wait for the current paste to finish."; break;
            case SendResult::invalid: reason = L"Select files or folders to send."; break;
            case SendResult::too_large: reason = L"The file list is too large. Select fewer files."; break;
            case SendResult::unreadable: reason = L"DesktopArc could not read the selected files."; break;
            case SendResult::timeout: reason = L"The file helper did not respond in time."; break;
            }
            MessageBoxW(nullptr, reason, L"DesktopArc", MB_OK | MB_ICONWARNING);
            return 1;
        }
        if (argc != 4 || std::wstring_view(argv[1]) != L"--helper")
            return 2;
        auto pid = DWORD(number(argv[2]));
        DWORD session;
        if (!ProcessIdToSessionId(pid, &session) || session != 0)
            return 2;
        fs::path menu;
        try {
            menu = folder(FOLDERID_SendTo);
        } catch (const std::system_error &) {
            OutputDebugStringW(L"DesktopArc could not locate the Send To folder.");
        }
        run_session(pid, number(argv[3]), folder(FOLDERID_Downloads) / L"DesktopArc", std::move(menu),
                    folder(FOLDERID_LocalAppData) / L"DesktopArc" / L"Clipboard");
        return 0;
    } catch (const std::exception &) {
        return 1;
    }
}
