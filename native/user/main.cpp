// SPDX-License-Identifier: MPL-2.0
#include "session_windows.hpp"

int wmain(int argc, wchar_t **argv) {
    using namespace arc::user;
    try {
        if (argc >= 2 && std::wstring_view(argv[1]) == L"send") {
            if (send_selection(argc, argv))
                return 0;
            MessageBoxW(nullptr, L"The file transfer could not start. Check the current connection and permissions.",
                        L"DesktopArc", MB_OK | MB_ICONWARNING);
            return 1;
        }
        if (argc != 4 || std::wstring_view(argv[1]) != L"--helper")
            return 2;
        auto pid = DWORD(number(argv[2]));
        DWORD session;
        if (!ProcessIdToSessionId(pid, &session) || session != 0)
            return 2;
        run_session(pid, number(argv[3]), folder(FOLDERID_Downloads) / L"DesktopArc", folder(FOLDERID_SendTo));
        return 0;
    } catch (const std::exception &) {
        return 1;
    }
}
