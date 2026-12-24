// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "files.hpp"

namespace arc::files::store {
struct FileId {
    uint64_t volume, low, high = 0;
    bool operator==(const FileId &) const = default;
};
struct Source {
    desktoparc::v1::FileEntry entry;
    fs::path path;
    FileId identity;
};
struct Listing {
    std::vector<Source> files;
    Names skipped;
};
Listing list(const Paths &paths);
std::string filename_utf8(const fs::path &path);
class Reader {
    struct Handle;
    std::unique_ptr<Handle> handle;

  public:
    explicit Reader(const Source &);
    ~Reader();
    std::string read(size_t bytes);
};
class Destination {
    struct Handle;
    std::unique_ptr<Handle> handle;

  public:
    Destination(const fs::path &directory, const desktoparc::v1::FileOffer &offer);
    ~Destination();
    const Paths &roots() const;
    void write(unsigned index, std::string_view bytes);
    void finish(unsigned index, int64_t modified_ms);
    void commit();
};
} // namespace arc::files::store
