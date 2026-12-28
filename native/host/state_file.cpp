// SPDX-License-Identifier: MPL-2.0
#include "state_file.hpp"
#include "win_pipe.hpp"

namespace arc::host::state {
using namespace arc::ipc::win;
namespace fs = std::filesystem;

// All writers run on the host's owner thread. A replacement inherits the
// protected directory's ACL and stays on the same volume as the destination.
void publish(const fs::path &path, std::string_view contents) {
    auto temporary = path;
    temporary += L".tmp";
    if (contents.size() > MAXDWORD)
        throw std::system_error(ERROR_FILE_TOO_LARGE, std::system_category(), "host state");
    auto file = own(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr),
                    "create temporary host state");
    try {
        DWORD written;
        check(WriteFile(file.get(), contents.data(), DWORD(contents.size()), &written, nullptr),
              "write host state");
        if (written != contents.size())
            fail("incomplete host state write", ERROR_WRITE_FAULT);
        check(FlushFileBuffers(file.get()), "flush host state");
        file.reset();
        check(MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
              "publish host state");
    } catch (...) {
        file.reset();
        DeleteFileW(temporary.c_str());
        throw;
    }
}
std::optional<std::string> read(const fs::path &path) {
    auto raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND)
        return std::nullopt;
    auto file = own(raw, "open host state");
    LARGE_INTEGER size;
    check(GetFileSizeEx(file.get(), &size), "size host state");
    if (size.QuadPart > MAXDWORD)
        fail("host state", ERROR_FILE_TOO_LARGE);
    std::string text(size.LowPart, 0);
    DWORD count;
    check(ReadFile(file.get(), text.data(), size.LowPart, &count, nullptr), "read host state");
    if (count != size.LowPart)
        fail("incomplete host state read", ERROR_READ_FAULT);
    return text;
}
} // namespace arc::host::state
