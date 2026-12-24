// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "file_store.hpp"
#include <utility>

// Filesystem operations used by the transfer state machine. Only the local
// root and the user's own sources are opened by full path. Below the receive
// root every lookup is relative to an open directory and rejects links.
namespace arc::files::store {
struct File {
#ifdef _WIN32
    using Native = void *;
    static constexpr Native invalid = nullptr;
#else
    using Native = int;
    static constexpr Native invalid = -1;
#endif
    Native value;
    explicit File(Native handle);
    File(File &&other) noexcept : value(std::exchange(other.value, invalid)) {}
    File &operator=(File &&other) noexcept {
        std::swap(value, other.value);
        return *this;
    }
    ~File();
};
struct Folder {
    File file;
    Paths names;
};
// A null parent denotes an item explicitly selected by the local user.
std::optional<Source> describe(const File *parent, const fs::path &path);
Folder children(const File *parent, const fs::path &path, FileId expected);
File open_source(const Source &source);
size_t read_some(const File &source, std::span<char> buffer);
File open_root(const fs::path &path);
File directory(const File &root, const fs::path &relative);
bool exists_at(const File &parent, const fs::path &name);
std::optional<FileId> make_directory(const File &parent, const fs::path &name, bool merge);
void remove_empty(const File &parent, const fs::path &name, FileId created);
File create_partial(const File &parent, const fs::path &name);
size_t write_some(const File &file, std::string_view bytes);
void publish(const File &file, const File &parent, const fs::path &temporary, const fs::path &name,
             int64_t modified_ms);
void discard(const File &file, const File &parent, const fs::path &temporary);
} // namespace arc::files::store
