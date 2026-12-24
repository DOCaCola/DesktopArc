// SPDX-License-Identifier: MPL-2.0
#include "file_storage.hpp"
#include <map>
#include <set>
#include <openssl/rand.h>

namespace arc::files::store {
std::string filename_utf8(const fs::path &path) {
    auto name = path.filename().u8string();
    return {reinterpret_cast<const char *>(name.data()), name.size()};
}
namespace {
fs::path component(std::string_view name) {
    return fs::path(std::u8string(name.begin(), name.end()));
}
std::string folded(std::string s) {
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return s;
}
std::string unique_name(const fs::path &path, std::set<std::string> &taken) {
    auto name = portable_name(filename_utf8(path));
    for (unsigned n = 1;; n++) {
        auto candidate = numbered(name, n);
        if (taken.insert(folded(candidate)).second)
            return candidate;
    }
}
void add(Listing &listing, const File *parent, const fs::path &path, const std::string &relative) {
    auto source = describe(parent, path);
    if (!source) {
        listing.skipped.push_back(relative);
        return;
    }
    source->entry.set_path(relative);
    bool folder = source->entry.directory();
    listing.files.push_back(std::move(*source));
    if (folder) {
        auto contents = children(parent, path, listing.files.back().identity);
        std::ranges::sort(contents.names);
        std::set<std::string> taken;
        for (auto &child : contents.names)
            add(listing, &contents.file, path / child, relative + "/" + unique_name(child, taken));
    }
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
        add(listing, nullptr, path, unique_name(path, taken));
    if (listing.files.empty())
        throw std::invalid_argument("no transferable files");
    return listing;
}
struct Reader::Handle {
    File file;
    explicit Handle(const Source &source) : file(open_source(source)) {}
};
Reader::Reader(const Source &source) : handle(std::make_unique<Handle>(source)) {}
Reader::~Reader() = default;
std::string Reader::read(size_t size) {
    std::string data(size, '\0');
    size_t pos = 0;
    while (pos < size) {
        auto n = read_some(handle->file, std::span(data).subspan(pos));
        if (!n)
            throw std::runtime_error("short file");
        pos += n;
    }
    return data;
}

struct Destination::Handle {
    File root;
    Paths roots, relative;
    std::vector<std::pair<fs::path, FileId>> created;
    bool complete = false;
    struct Partial {
        File parent;
        fs::path name;
        File file;
        bool published = false;
        explicit Partial(File directory)
            : parent(std::move(directory)), name(temporary()), file(create_partial(parent, name)) {}
        ~Partial() {
            if (!published)
                discard(file, parent, name);
        }
    };
    std::unique_ptr<Partial> partial;
    explicit Handle(const fs::path &folder) : root(open_root(folder)) {}
    ~Handle() {
        partial.reset();
        if (complete)
            return;
        for (auto i = created.rbegin(); i != created.rend(); i++) {
            try {
                auto parent = directory(root, i->first.parent_path());
                remove_empty(parent, i->first.filename(), i->second);
            } catch (const std::system_error &) {
                // A directory may be gone, replaced or no longer empty.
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
                    for (unsigned n = 1; exists_at(root, component(target)) || taken.contains(folded(target));)
                        target = numbered(parts.front(), ++n);
                }
                taken.insert(folded(target));
                roots.push_back(folder / component(target));
            }
            auto path = component(target);
            for (size_t i = 1; i < parts.size(); i++)
                path /= component(parts[i]);
            relative.push_back(path);
            if (!entry.directory())
                path = path.parent_path();
            while (!path.empty() && directories.insert(path).second)
                path = path.parent_path();
        }
        for (auto &path : directories) {
            auto parent = directory(root, path.parent_path());
            bool merge = offer.request() || !path.parent_path().empty();
            if (auto id = make_directory(parent, path.filename(), merge))
                created.emplace_back(path, *id);
        }
    }
    Partial &writing(unsigned index) {
        if (!partial)
            partial = std::make_unique<Partial>(directory(root, relative.at(index).parent_path()));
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
        auto n = write_some(p.file, bytes);
        if (!n)
            throw std::runtime_error("short write");
        bytes.remove_prefix(n);
    }
}
void Destination::finish(unsigned index, int64_t ms) {
    auto &p = handle->writing(index);
    publish(p.file, p.parent, p.name, handle->relative.at(index).filename(), ms);
    p.published = true;
    handle->partial.reset();
}
void Destination::commit() {
    handle->complete = true;
}
} // namespace arc::files::store
