// SPDX-License-Identifier: MPL-2.0
#include "file_storage.hpp"
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace arc::files::store {
namespace {
int checked(int result) {
    if (result < 0)
        throw std::system_error(errno, std::generic_category(), "file transfer");
    return result;
}
constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
FileId identity(const struct stat &s) {
    return {uint64_t(s.st_dev), uint64_t(s.st_ino)};
}
} // namespace
File::File(int fd) : value(checked(fd)) {}
File::~File() {
    if (value >= 0)
        ::close(value);
}
File open_root(const fs::path &path) {
    return File(open(path.c_str(), directory_flags));
}
File directory(const File &root, const fs::path &path) {
    File dir(openat(root.value, ".", directory_flags));
    for (const auto &part : path)
        dir = File(openat(dir.value, part.c_str(), directory_flags));
    return dir;
}
std::optional<Source> describe(const File *parent, const fs::path &path) {
    struct stat status;
    checked(fstatat(parent ? parent->value : AT_FDCWD, parent ? path.filename().c_str() : path.c_str(),
                    &status, AT_SYMLINK_NOFOLLOW));
    if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode))
        return {};
    desktoparc::v1::FileEntry entry;
    entry.set_directory(S_ISDIR(status.st_mode));
    if (!entry.directory())
        entry.set_size(status.st_size);
#ifdef __APPLE__
    auto time = status.st_mtimespec;
#else
    auto time = status.st_mtim;
#endif
    entry.set_modified_ms(int64_t(time.tv_sec) * 1000 + time.tv_nsec / 1000000);
    return Source{entry, path, identity(status)};
}
Folder children(const File *parent, const fs::path &path, FileId expected) {
    auto dir = parent ? directory(*parent, path.filename()) : open_root(path);
    struct stat status;
    checked(fstat(dir.value, &status));
    if (identity(status) != expected)
        throw std::runtime_error("source folder changed");
    // Transfer ownership only after fdopendir succeeds. Keep the directory
    // descriptor for relative child lookups during the recursive walk.
    File cursor(fcntl(dir.value, F_DUPFD_CLOEXEC, 0));
    auto close_dir = [](DIR *entries) { closedir(entries); };
    std::unique_ptr<DIR, decltype(close_dir)> entries(fdopendir(cursor.value));
    if (!entries)
        checked(-1);
    cursor.value = File::invalid;
    Paths names;
    for (;;) {
        errno = 0;
        auto item = readdir(entries.get());
        if (!item) {
            if (errno)
                checked(-1);
            break;
        }
        std::string_view name = item->d_name;
        if (name != "." && name != "..")
            names.emplace_back(name);
    }
    return {std::move(dir), std::move(names)};
}
File open_source(const Source &source) {
    File file(open(source.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat status;
    checked(fstat(file.value, &status));
    if (!S_ISREG(status.st_mode) || identity(status) != source.identity ||
        uint64_t(status.st_size) != source.entry.size())
        throw std::runtime_error("source changed");
    return file;
}
size_t read_some(const File &file, std::span<char> buffer) {
    for (;;) {
        auto n = ::read(file.value, buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR)
            continue;
        return checked(int(n));
    }
}
bool exists_at(const File &dir, const fs::path &name) {
    struct stat status;
    if (fstatat(dir.value, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0)
        return true;
    if (errno != ENOENT)
        checked(-1);
    return false;
}
std::optional<FileId> make_directory(const File &parent, const fs::path &name, bool merge) {
    bool created = mkdirat(parent.value, name.c_str(), 0700) == 0;
    if (!created && (errno != EEXIST || !merge))
        checked(-1);
    File dir(openat(parent.value, name.c_str(), directory_flags));
    if (!created)
        return {};
    struct stat status;
    checked(fstat(dir.value, &status));
    return identity(status);
}
void remove_empty(const File &parent, const fs::path &name, FileId created) {
    struct stat status;
    checked(fstatat(parent.value, name.c_str(), &status, AT_SYMLINK_NOFOLLOW));
    if (S_ISDIR(status.st_mode) && identity(status) == created)
        checked(unlinkat(parent.value, name.c_str(), AT_REMOVEDIR));
}
File create_partial(const File &parent, const fs::path &name) {
    return File(openat(parent.value, name.c_str(), O_CLOEXEC | O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW,
                       0600));
}
size_t write_some(const File &file, std::string_view bytes) {
    for (;;) {
        auto n = ::write(file.value, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR)
            continue;
        return checked(int(n));
    }
}
void discard(const File &, const File &parent, const fs::path &temporary) {
    unlinkat(parent.value, temporary.c_str(), 0);
}
void publish(const File &file, const File &parent, const fs::path &temporary, const fs::path &name,
             int64_t ms) {
    if (ms > 0) {
        timespec times[2] = {{0, UTIME_OMIT}, {time_t(ms / 1000), long(ms % 1000) * 1000000}};
        checked(futimens(file.value, times));
    }
    checked(fsync(file.value));
    checked(linkat(parent.value, temporary.c_str(), parent.value, name.c_str(), 0));
    discard(file, parent, temporary);
}
} // namespace arc::files::store
