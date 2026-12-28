// SPDX-License-Identifier: MPL-2.0
#include "paired.hpp"
#include "win_pipe.hpp"

namespace arc::host {
namespace {
using namespace arc::ipc::win;
namespace fs = std::filesystem;

// All writers run on the host's owner thread. A replacement inherits the
// protected directory's ACL and stays on the same volume as the destination.
void publish(const fs::path &path, std::string_view contents) {
    auto temporary = path;
    temporary += L".tmp";
    if (contents.size() > MAXDWORD)
        throw std::system_error(ERROR_FILE_TOO_LARGE, std::system_category(), "pairing store");
    auto file = own(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr),
                    "create temporary pairing store");
    try {
        DWORD written;
        check(WriteFile(file.get(), contents.data(), DWORD(contents.size()), &written, nullptr),
              "write paired devices");
        if (written != contents.size())
            fail("incomplete pairing store write", ERROR_WRITE_FAULT);
        check(FlushFileBuffers(file.get()), "flush paired devices");
        file.reset();
        check(MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
              "publish paired devices");
    } catch (...) {
        file.reset();
        DeleteFileW(temporary.c_str());
        throw;
    }
}
} // namespace

Access load_pairings(const std::filesystem::path &directory, Verify verify) {
    using namespace arc::ipc::win;
    auto path = directory / L"paired-devices.json";
    Access access(std::move(verify), [path](std::string_view text) { publish(path, text); });
    auto raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND)
        return access;
    auto file = own(raw, "open paired devices");
    LARGE_INTEGER size;
    check(GetFileSizeEx(file.get(), &size), "size paired devices");
    if (size.QuadPart > MAXDWORD)
        fail("pairing store", ERROR_FILE_TOO_LARGE);
    std::string text(size.LowPart, 0);
    DWORD count;
    check(ReadFile(file.get(), text.data(), size.LowPart, &count, nullptr), "read paired devices");
    if (count != size.LowPart)
        fail("incomplete pairing store read", ERROR_READ_FAULT);
    access.restore(text);
    return access;
}
} // namespace arc::host
