// SPDX-License-Identifier: MPL-2.0
#include "file_storage.hpp"
#include <windows.h>
#include <winternl.h>
#include <cstring>
#include <limits>

namespace arc::files::store {
namespace {
constexpr int64_t epoch_ms = 11644473600000;
constexpr DWORD folder_access = FILE_TRAVERSE | FILE_READ_ATTRIBUTES;
constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
[[noreturn]] void fail(DWORD error = GetLastError()) {
    throw std::system_error(int(error), std::system_category(), "file transfer");
}
void checked(BOOL ok) {
    if (!ok)
        fail();
}
void check_status(NTSTATUS status) {
    if (!NT_SUCCESS(status))
        fail(RtlNtStatusToDosError(status));
}
template <class T> T information(const File &file, FILE_INFO_BY_HANDLE_CLASS kind) {
    T info;
    checked(GetFileInformationByHandleEx(file.value, kind, &info, sizeof info));
    return info;
}
FileId identity(const File &file) {
    auto info = information<FILE_ID_INFO>(file, FileIdInfo);
    FileId id{info.VolumeSerialNumber, 0};
    std::memcpy(&id.low, info.FileId.Identifier, sizeof id.low);
    std::memcpy(&id.high, info.FileId.Identifier + sizeof id.low, sizeof id.high);
    return id;
}
void verify_directory(const File &file) {
    auto attributes = information<FILE_ATTRIBUTE_TAG_INFO>(file, FileAttributeTagInfo).FileAttributes;
    if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
        fail(ERROR_DIRECTORY);
}
File open_path(const fs::path &path, DWORD access, DWORD sharing) {
    return File(CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
}

// Each name is one validated component. A parent handle anchors the lookup
// even when another process changes a directory between transfer messages.
File child(const File &parent, const fs::path &name, DWORD access, DWORD disposition, DWORD options,
           DWORD sharing, bool *created = nullptr) {
    auto length = USHORT(name.native().size() * sizeof(wchar_t));
    UNICODE_STRING part{length, length, const_cast<wchar_t *>(name.c_str())};
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &part, OBJ_CASE_INSENSITIVE, parent.value, nullptr);
    IO_STATUS_BLOCK result;
    HANDLE handle;
    check_status(NtCreateFile(&handle, access | SYNCHRONIZE, &attributes, &result, nullptr,
                              FILE_ATTRIBUTE_NORMAL, sharing, disposition,
                              options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0));
    if (created)
        *created = result.Information == FILE_CREATED;
    return File(handle);
}
void remove_on_close(const File &file) {
    FILE_DISPOSITION_INFO info{TRUE};
    SetFileInformationByHandle(file.value, FileDispositionInfo, &info, sizeof info);
}
} // namespace

File::File(Native handle) : value(handle) {
    if (value == INVALID_HANDLE_VALUE)
        fail();
}
File::~File() {
    if (value != invalid)
        CloseHandle(value);
}
std::optional<Source> describe(const File *parent, const fs::path &path) {
    auto file = parent ? child(*parent, path.filename(), FILE_READ_ATTRIBUTES, FILE_OPEN, 0,
                               share | FILE_SHARE_DELETE)
                       : open_path(path, FILE_READ_ATTRIBUTES, share | FILE_SHARE_DELETE);
    auto info = information<FILE_BASIC_INFO>(file, FileBasicInfo);
    if ((info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || GetFileType(file.value) != FILE_TYPE_DISK)
        return {};
    desktoparc::v1::FileEntry entry;
    entry.set_directory((info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (!entry.directory())
        entry.set_size(information<FILE_STANDARD_INFO>(file, FileStandardInfo).EndOfFile.QuadPart);
    entry.set_modified_ms(info.LastWriteTime.QuadPart / 10000 - epoch_ms);
    return Source{entry, path, identity(file)};
}
Folder children(const File *parent, const fs::path &path, FileId expected) {
    constexpr DWORD access = folder_access | FILE_LIST_DIRECTORY;
    auto dir = parent ? child(*parent, path.filename(), access, FILE_OPEN, FILE_DIRECTORY_FILE, share)
                      : open_path(path, access, share);
    verify_directory(dir);
    if (identity(dir) != expected)
        throw std::runtime_error("source folder changed");
    Paths names;
    auto buffer = std::make_unique<std::byte[]>(16384);
    while (GetFileInformationByHandleEx(dir.value, FileIdBothDirectoryInfo, buffer.get(), 16384)) {
        auto record = buffer.get();
        for (;;) {
            auto &item = *reinterpret_cast<FILE_ID_BOTH_DIR_INFO *>(record);
            std::wstring_view name(item.FileName, item.FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L"..")
                names.emplace_back(name);
            if (!item.NextEntryOffset)
                break;
            record += item.NextEntryOffset;
        }
    }
    if (GetLastError() != ERROR_NO_MORE_FILES)
        fail();
    return {std::move(dir), std::move(names)};
}
File open_source(const Source &source) {
    auto file = open_path(source.path, GENERIC_READ, FILE_SHARE_READ);
    auto attributes = information<FILE_ATTRIBUTE_TAG_INFO>(file, FileAttributeTagInfo).FileAttributes;
    if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        identity(file) != source.identity ||
        uint64_t(information<FILE_STANDARD_INFO>(file, FileStandardInfo).EndOfFile.QuadPart) != source.entry.size())
        throw std::runtime_error("source changed");
    return file;
}
size_t read_some(const File &file, std::span<char> buffer) {
    DWORD count;
    checked(ReadFile(file.value, buffer.data(), DWORD(buffer.size()), &count, nullptr));
    return count;
}
File open_root(const fs::path &path) {
    auto root = open_path(path, folder_access, share);
    verify_directory(root);
    return root;
}
File directory(const File &root, const fs::path &relative) {
    HANDLE handle;
    checked(DuplicateHandle(GetCurrentProcess(), root.value, GetCurrentProcess(), &handle, 0, FALSE,
                            DUPLICATE_SAME_ACCESS));
    File dir(handle);
    for (const auto &part : relative) {
        dir = child(dir, part, folder_access, FILE_OPEN, FILE_DIRECTORY_FILE, share);
        verify_directory(dir);
    }
    return dir;
}
bool exists_at(const File &parent, const fs::path &name) {
    try {
        child(parent, name, FILE_READ_ATTRIBUTES, FILE_OPEN, 0, share | FILE_SHARE_DELETE);
        return true;
    } catch (const std::system_error &error) {
        if (error.code().value() != ERROR_FILE_NOT_FOUND)
            throw;
        return false;
    }
}
std::optional<FileId> make_directory(const File &parent, const fs::path &name, bool merge) {
    bool created;
    auto dir = child(parent, name, folder_access, merge ? FILE_OPEN_IF : FILE_CREATE, FILE_DIRECTORY_FILE,
                     share, &created);
    verify_directory(dir);
    if (!created)
        return {};
    return identity(dir);
}
void remove_empty(const File &parent, const fs::path &name, FileId created) {
    auto dir = child(parent, name, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_DIRECTORY_FILE, share);
    verify_directory(dir);
    if (identity(dir) == created)
        remove_on_close(dir);
}
File create_partial(const File &parent, const fs::path &name) {
    return child(parent, name, GENERIC_WRITE | DELETE, FILE_CREATE, FILE_NON_DIRECTORY_FILE, 0);
}
size_t write_some(const File &file, std::string_view bytes) {
    DWORD count;
    checked(WriteFile(file.value, bytes.data(), DWORD(bytes.size()), &count, nullptr));
    return count;
}
void discard(const File &file, const File &, const fs::path &) {
    remove_on_close(file);
}
void publish(const File &file, const File &, const fs::path &, const fs::path &name, int64_t ms) {
    if (ms > 0) {
        if (ms > std::numeric_limits<int64_t>::max() / 10000 - epoch_ms)
            throw std::invalid_argument("invalid file modification time");
        ULARGE_INTEGER ticks;
        ticks.QuadPart = (ms + epoch_ms) * 10000;
        FILETIME time{ticks.LowPart, ticks.HighPart};
        checked(SetFileTime(file.value, nullptr, nullptr, &time));
    }
    checked(FlushFileBuffers(file.value));
    // A single name and no root handle rename within the open file's
    // directory. Never replace a file that arrived during the transfer.
    auto bytes = ULONG(name.native().size() * sizeof(wchar_t));
    auto length = ULONG(sizeof(FILE_RENAME_INFORMATION) + bytes);
    auto buffer = std::make_unique<std::byte[]>(length);
    auto &rename = *reinterpret_cast<FILE_RENAME_INFORMATION *>(buffer.get());
    rename.ReplaceIfExists = FALSE;
    rename.RootDirectory = nullptr;
    rename.FileNameLength = bytes;
    std::memcpy(rename.FileName, name.c_str(), bytes);
    IO_STATUS_BLOCK result;
    check_status(NtSetInformationFile(file.value, &result, &rename, length, FileRenameInformation));
}
} // namespace arc::files::store
