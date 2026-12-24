// SPDX-License-Identifier: MPL-2.0
#include "file_store.hpp"
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <map>
#include <set>
#include <utility>
#include <openssl/rand.h>

namespace arc::files::store {
namespace {
int checked(int result) {
    if (result < 0)
        throw std::system_error(errno, std::generic_category(), "file transfer");
    return result;
}
struct File {
    int fd;
    explicit File(int fd) : fd(checked(fd)) {}
    File(File &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
    File &operator=(File &&other) noexcept {
        std::swap(fd, other.fd);
        return *this;
    }
    ~File() {
        if (fd >= 0)
            ::close(fd);
    }
};
constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
File directory(int root, const fs::path &path) {
    File dir(openat(root, ".", directory_flags));
    for (const auto &part : path)
        dir = File(openat(dir.fd, part.c_str(), directory_flags));
    return dir;
}
std::string folded(std::string s) {
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return s;
}
std::string unique_name(const fs::path &path, std::set<std::string> &taken) {
    auto name = portable_name(path.filename().string());
    for (unsigned n = 1;; n++) {
        auto candidate = numbered(name, n);
        if (taken.insert(folded(candidate)).second)
            return candidate;
    }
}
void add(Listing &listing, const fs::path &path, const std::string &relative) {
    struct stat status;
    checked(lstat(path.c_str(), &status));
    if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode)) {
        listing.skipped.push_back(relative);
        return;
    }
    desktoparc::v1::FileEntry entry;
    entry.set_directory(S_ISDIR(status.st_mode));
    entry.set_path(relative);
    if (!entry.directory())
        entry.set_size(status.st_size);
#ifdef __APPLE__
    auto time = status.st_mtimespec;
#else
    auto time = status.st_mtim;
#endif
    entry.set_modified_ms(int64_t(time.tv_sec) * 1000 + time.tv_nsec / 1000000);
    listing.files.push_back({entry, path, uint64_t(status.st_dev), uint64_t(status.st_ino)});
    if (entry.directory()) {
        Paths children;
        for (auto &child : fs::directory_iterator(path))
            children.push_back(child.path());
        std::ranges::sort(children);
        std::set<std::string> taken;
        for (auto &child : children)
            add(listing, child, relative + "/" + unique_name(child, taken));
    }
}
bool exists_at(int dir, const std::string &name) {
    struct stat status;
    if (fstatat(dir, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0)
        return true;
    if (errno != ENOENT)
        checked(-1);
    return false;
}
std::string temporary() {
    unsigned char salt[16];
    if (RAND_bytes(salt, sizeof salt) != 1)
        throw std::runtime_error("temporary name generation");
    std::string name = ".desktoparc-";
    for (unsigned n : salt) {
        constexpr char digits[] = "0123456789abcdef";
        name += digits[n >> 4];
        name += digits[n & 15];
    }
    return name + ".desktoparc-partial";
}
} // namespace
Listing list(const Paths &paths) {
    Listing listing;
    std::set<std::string> taken;
    for (auto &path : paths)
        add(listing, path, unique_name(path, taken));
    if (listing.files.empty())
        throw std::invalid_argument("no transferable files");
    return listing;
}
struct Reader::Handle {
    File file;
    explicit Handle(const Source &source)
        : file(open(source.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)) {
        struct stat status;
        checked(fstat(file.fd, &status));
        if (!S_ISREG(status.st_mode) || uint64_t(status.st_ino) != source.id ||
            uint64_t(status.st_dev) != source.volume || uint64_t(status.st_size) != source.entry.size())
            throw std::runtime_error("source changed");
    }
};
Reader::Reader(const Source &source) : handle(std::make_unique<Handle>(source)) {}
Reader::~Reader() = default;
std::string Reader::read(size_t size) {
    std::string data(size, '\0');
    size_t pos = 0;
    while (pos < size) {
        auto n = ::read(handle->file.fd, data.data() + pos, size - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (!n)
            throw std::runtime_error("short file");
        pos += checked(int(n));
    }
    return data;
}

struct Destination::Handle {
    File root;
    Paths roots, relative, created;
    bool complete = false;
    struct Partial {
        File parent;
        std::string name;
        File file;
        explicit Partial(File directory)
            : parent(std::move(directory)), name(temporary()),
              file(openat(parent.fd, name.c_str(), O_CLOEXEC | O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW,
                          0600)) {}
        ~Partial() { unlinkat(parent.fd, name.c_str(), 0); }
    };
    std::unique_ptr<Partial> partial;
    explicit Handle(const fs::path &folder) : root(open(folder.c_str(), directory_flags)) {}
    ~Handle() {
        partial.reset();
        if (complete)
            return;
        for (auto i = created.rbegin(); i != created.rend(); i++) {
            try {
                auto parent = directory(root.fd, i->parent_path());
                unlinkat(parent.fd, i->filename().c_str(), AT_REMOVEDIR);
            } catch (const std::system_error &) {
                // An ancestor may have been removed or replaced. Never follow it.
            }
        }
    }
    void prepare(const fs::path &folder, const desktoparc::v1::FileOffer &offer) {
        std::map<std::string, std::string> renamed;
        std::set<std::string> taken;
        std::set<fs::path> directories;
        for (auto &entry : offer.entries()) {
            auto parts = check_path(entry.path());
            auto [it, inserted] = renamed.try_emplace(parts.front(), parts.front());
            auto &target = it->second;
            if (inserted) {
                if (!offer.request()) {
                    for (unsigned n = 1; exists_at(root.fd, target) || taken.contains(folded(target));)
                        target = numbered(parts.front(), ++n);
                }
                taken.insert(folded(target));
                roots.push_back(folder / target);
            }
            fs::path path(target);
            for (size_t i = 1; i < parts.size(); i++)
                path /= parts[i];
            relative.push_back(path);
            if (!entry.directory())
                path = path.parent_path();
            while (!path.empty() && directories.insert(path).second)
                path = path.parent_path();
        }
        for (auto &path : directories) {
            auto parent = directory(root.fd, path.parent_path());
            auto name = path.filename();
            if (mkdirat(parent.fd, name.c_str(), 0700) == 0)
                created.push_back(path);
            else if (errno != EEXIST || (!offer.request() && path.parent_path().empty()))
                checked(-1);
            File verify(openat(parent.fd, name.c_str(), directory_flags));
        }
    }
    Partial &writing(unsigned index) {
        if (!partial)
            partial = std::make_unique<Partial>(directory(root.fd, relative.at(index).parent_path()));
        return *partial;
    }
};
Destination::Destination(const fs::path &folder, const desktoparc::v1::FileOffer &offer) {
    fs::create_directories(folder);
    handle = std::make_unique<Handle>(folder);
    handle->prepare(folder, offer);
}
Destination::~Destination() = default;
const Paths &Destination::roots() const {
    return handle->roots;
}
void Destination::write(unsigned index, std::string_view bytes) {
    auto &p = handle->writing(index);
    while (!bytes.empty()) {
        auto n = ::write(p.file.fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (!n)
            throw std::runtime_error("short write");
        bytes.remove_prefix(checked(int(n)));
    }
}
void Destination::finish(unsigned index, int64_t ms) {
    auto &p = handle->writing(index);
    if (ms > 0) {
        timespec times[2] = {{0, UTIME_OMIT}, {time_t(ms / 1000), long(ms % 1000) * 1000000}};
        checked(futimens(p.file.fd, times));
    }
    checked(fsync(p.file.fd));
    // Publish without overwriting an existing file or following a destination link.
    auto name = handle->relative.at(index).filename();
    checked(linkat(p.parent.fd, p.name.c_str(), p.parent.fd, name.c_str(), 0));
    handle->partial.reset();
}
void Destination::commit() {
    handle->complete = true;
}
} // namespace arc::files::store
