// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "file_store.hpp"
#include <openssl/evp.h>
#include <deque>
#include <map>
#include <set>

namespace arc::files {
using namespace desktoparc::v1;
namespace {
class Digest {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash{EVP_MD_CTX_new(), EVP_MD_CTX_free};
    void reset() {
        if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("cannot initialize file digest");
    }

  public:
    Digest() { reset(); }
    void add(std::string_view bytes) {
        if (EVP_DigestUpdate(hash.get(), bytes.data(), bytes.size()) != 1)
            throw std::runtime_error("file digest update");
    }
    std::string finish() {
        unsigned char bytes[EVP_MAX_MD_SIZE];
        unsigned count;
        if (EVP_DigestFinal_ex(hash.get(), bytes, &count) != 1)
            throw std::runtime_error("file digest finish");
        reset();
        return std::string(reinterpret_cast<char *>(bytes), count);
    }
};
FileMessage cancellation(Id id, const std::string &reason) {
    FileMessage m;
    auto &cancel = *m.mutable_cancel();
    cancel.set_transfer(id.number);
    cancel.set_by_receiver(id.receiving);
    cancel.set_message(reason);
    return m;
}
uint64_t total(const auto &entries) {
    uint64_t bytes = 0;
    std::set<std::string> paths;
    for (auto &entry : entries) {
        if ((entry.directory() && entry.size()) || entry.size() > UINT64_MAX - bytes ||
            !paths.insert(entry.path()).second)
            throw std::invalid_argument("invalid file list");
        check_path(entry.path());
        bytes += entry.size();
    }
    if (paths.empty())
        throw std::invalid_argument("empty transfer");
    return bytes;
}
struct Pending {
    fs::path directory;
    std::vector<FileEntry> entries;
};
struct Outgoing {
    Id id;
    store::Listing listing;
    FileMessage offer;
    uint64_t sent = 0, ack = 0, offset = 0;
    unsigned index = 0;
    bool accepted = false;
    Digest digest;
    std::unique_ptr<store::Reader> reader;
    Outgoing(uint64_t number, store::Listing list, uint64_t request)
        : id{number, false}, listing(std::move(list)) {
        auto &body = *offer.mutable_offer();
        body.set_transfer(number);
        body.set_request(request);
        for (auto &file : listing.files)
            *body.add_entries() = file.entry;
        body.set_total_size(total(body.entries()));
        if (offer.ByteSizeLong() > max_channel_message)
            throw std::length_error("file offer exceeds message limit");
    }
    Started started() const {
        Names names;
        std::set<std::string> seen;
        for (auto &file : listing.files) {
            auto &path = file.entry.path();
            auto top = path.substr(0, path.find('/'));
            if (seen.insert(top).second)
                names.push_back(top);
        }
        return {id, std::move(names), offer.offer().total_size(), listing.skipped, offer.offer().request()};
    }
    void skip_directories() {
        while (index < listing.files.size() && listing.files[index].entry.directory())
            ++index;
    }
    void produce(Events &out) {
        if (!accepted || sent - ack >= window || index == listing.files.size())
            return;
        auto &file = listing.files[index];
        if (!reader)
            reader = std::make_unique<store::Reader>(file);
        FileMessage m;
        if (offset == file.entry.size()) {
            auto &end = *m.mutable_entry_done();
            end.set_transfer(id.number);
            end.set_entry(index++);
            skip_directories();
            end.set_sha256(digest.finish());
            reader.reset();
            offset = 0;
        } else {
            auto &chunk = *m.mutable_chunk();
            chunk.set_transfer(id.number);
            chunk.set_entry(index);
            chunk.set_offset(offset);
            auto size = std::min<uint64_t>({chunk_size, file.entry.size() - offset, window - (sent - ack)});
            chunk.set_data(reader->read(size));
            digest.add(chunk.data());
            offset += size;
            sent += size;
        }
        out.emplace_back(std::move(m));
    }
};
struct Incoming {
    Id id;
    FileOffer offer;
    store::Destination directory;
    uint64_t written = 0, ack = 0, offset = 0;
    unsigned index = 0;
    Digest digest;
    Incoming(const fs::path &path, const FileOffer &files)
        : id{files.transfer(), true}, offer(files), directory(path, files) {
        skip();
    }
    bool complete() const { return index == unsigned(offer.entries_size()); }
    void skip() {
        while (!complete() && offer.entries(index).directory())
            index++;
    }
    Started started() const {
        Names names;
        for (auto &path : directory.roots())
            names.push_back(store::filename_utf8(path));
        return {id, std::move(names), offer.total_size(), {}, offer.request()};
    }
    void write(const FileChunk &chunk) {
        auto n = chunk.data().size();
        if (chunk.entry() != index || chunk.offset() != offset || !n || n > chunk_size ||
            n > offer.entries(index).size() - offset)
            throw std::invalid_argument("file chunk out of order or out of bounds");
        directory.write(index, chunk.data());
        digest.add(chunk.data());
        written += n;
        offset += n;
    }
    void finish(const FileEntryDone &end) {
        auto &file = offer.entries(index);
        if (end.entry() != index || offset != file.size() || digest.finish() != end.sha256())
            throw std::invalid_argument("incomplete or damaged file");
        directory.finish(index, file.modified_ms());
        offset = 0;
        index++;
        skip();
    }
};
} // namespace
Names clipboard_roots(const FileList &list) {
    if (!list.list() || total(list.entries()) != list.total_size())
        throw std::invalid_argument("invalid clipboard file list");
    Names names;
    std::set<std::string> seen;
    for (auto &entry : list.entries()) {
        auto name = entry.path().substr(0, entry.path().find('/'));
        if (seen.insert(name).second)
            names.push_back(std::move(name));
    }
    return names;
}
struct Transfers::State {
    Policy policy;
    uint64_t next = 1, list = 0;
    std::optional<store::Listing> shared;
    std::map<uint64_t, Pending> requests;
    std::deque<Outgoing> outgoing;
    std::unique_ptr<Incoming> incoming;
    Events queue(store::Listing listing, uint64_t request = 0) {
        auto &tx = outgoing.emplace_back(next++, std::move(listing), request);
        Events out{tx.started()};
        if (outgoing.size() == 1)
            out.emplace_back(tx.offer);
        return out;
    }
    Events end(Event event) {
        outgoing.pop_front();
        Events out{std::move(event)};
        if (!outgoing.empty())
            out.emplace_back(outgoing.front().offer);
        return out;
    }
    Events requested(const FileRequest &request) {
        auto unavailable = [&](const std::string &text) {
            FileMessage message;
            auto &body = *message.mutable_unavailable();
            body.set_request(request.request());
            body.set_message(text);
            return Events{std::move(message)};
        };
        if (!shared || request.list() != list)
            return unavailable("the files are no longer on the clipboard");
        if (!request.request() || !request.entries_size())
            return unavailable("invalid file request");
        std::set<uint32_t> seen;
        store::Listing selection;
        for (auto i : request.entries()) {
            if (i >= shared->files.size() || !seen.insert(i).second)
                return unavailable("invalid file selection");
            selection.files.push_back(shared->files[i]);
        }
        try {
            return queue(std::move(selection), request.request());
        } catch (const std::length_error &error) {
            return unavailable(arc::diagnostic(error));
        }
    }
    void progress(Events &out) {
        auto &rx = *incoming;
        if (!rx.complete() && rx.written / ack_interval == rx.ack / ack_interval)
            return;
        FileMessage ack;
        ack.mutable_ack()->set_transfer(rx.id.number);
        ack.mutable_ack()->set_bytes(rx.written);
        rx.ack = rx.written;
        out.emplace_back(std::move(ack));
        if (rx.complete()) {
            FileMessage message;
            message.mutable_complete()->set_transfer(rx.id.number);
            out.emplace_back(std::move(message));
            out.emplace_back(Finished{rx.id, rx.directory.roots()});
            rx.directory.commit();
            incoming.reset();
        } else
            out.emplace_back(Progress{rx.id, rx.written, rx.offer.total_size()});
    }
    Events offered(const FileOffer &offer) {
        auto pending = requests.extract(offer.request());
        auto refuse = [&](FileRefusal reason, const std::string &text) {
            FileMessage message;
            auto &body = *message.mutable_refuse();
            body.set_transfer(offer.transfer());
            body.set_reason(reason);
            body.set_message(text);
            Events out{std::move(message)};
            if (pending)
                out.emplace_back(Unavailable{offer.request(), text});
            return out;
        };
        if (incoming || !offer.transfer())
            return refuse(FILE_REFUSAL_UNSPECIFIED, "invalid or overlapping transfer");
        auto directory = policy.directory;
        if (offer.request()) {
            if (!pending)
                return refuse(FILE_REFUSAL_UNSPECIFIED, "unknown request");
            auto &expected = pending.mapped().entries;
            if (expected.size() != size_t(offer.entries_size()))
                return refuse(FILE_REFUSAL_BAD_PATH, "unexpected file count");
            for (size_t i = 0; i < expected.size(); i++) {
                auto &a = offer.entries(int(i));
                auto &b = expected[i];
                if (a.path() != b.path() || a.size() != b.size() || a.directory() != b.directory())
                    return refuse(FILE_REFUSAL_BAD_PATH, "unexpected file");
            }
            directory = pending.mapped().directory;
        } else {
            if (directory.empty())
                return refuse(policy.reason, policy.message);
            if (policy.max_bytes && offer.total_size() > policy.max_bytes)
                return refuse(FILE_REFUSAL_TOO_LARGE, "transfer exceeds the configured limit");
        }
        try {
            if (total(offer.entries()) != offer.total_size())
                return refuse(FILE_REFUSAL_TOO_LARGE, "incorrect transfer size");
            incoming = std::make_unique<Incoming>(directory, offer);
        } catch (const std::invalid_argument &e) {
            return refuse(FILE_REFUSAL_BAD_PATH, arc::diagnostic(e));
        } catch (const std::system_error &e) {
            return refuse(e.code() == std::errc::no_space_on_device ? FILE_REFUSAL_NO_SPACE
                                                                    : FILE_REFUSAL_NO_DESTINATION,
                          "cannot prepare destination");
        }
        FileMessage accept;
        accept.mutable_accept()->set_transfer(offer.transfer());
        Events out{incoming->started(), std::move(accept)};
        progress(out);
        return out;
    }
    Events receive(const FileMessage &m) {
        if (m.has_offer())
            return offered(m.offer());
        if (m.has_request())
            return requested(m.request());
        if (m.has_unavailable() && requests.erase(m.unavailable().request()))
            return {Unavailable{m.unavailable().request(), m.unavailable().message()}};
        if (incoming) {
            auto id = incoming->id;
            if (m.has_cancel() && !m.cancel().by_receiver() && m.cancel().transfer() == id.number) {
                incoming.reset();
                return {Failed{id, m.cancel().message()}};
            }
            if ((m.has_chunk() && m.chunk().transfer() == id.number) ||
                (m.has_entry_done() && m.entry_done().transfer() == id.number)) {
                try {
                    if (m.has_chunk())
                        incoming->write(m.chunk());
                    else
                        incoming->finish(m.entry_done());
                } catch (const std::exception &e) {
                    incoming.reset();
                    return {cancellation(id, "file reception failed"), Failed{id, arc::diagnostic(e)}};
                }
                Events out;
                progress(out);
                return out;
            }
        }
        if (outgoing.empty())
            return {};
        auto &tx = outgoing.front();
        auto id = tx.id;
        Events out;
        if (m.has_cancel() && m.cancel().by_receiver() && m.cancel().transfer() == id.number)
            return end(Failed{id, m.cancel().message()});
        if (m.has_refuse() && m.refuse().transfer() == id.number)
            return end(Failed{id, m.refuse().message()});
        if (m.has_complete() && m.complete().transfer() == id.number && tx.accepted &&
            tx.index == tx.listing.files.size())
            return end(Finished{id, {}});
        if (m.has_accept() && m.accept().transfer() == id.number && !tx.accepted) {
            tx.accepted = true;
            tx.skip_directories();
        } else if (m.has_ack() && tx.accepted && m.ack().transfer() == id.number &&
                   m.ack().bytes() >= tx.ack && m.ack().bytes() <= tx.sent) {
            tx.ack = m.ack().bytes();
            out.emplace_back(Progress{id, tx.ack, tx.offer.offer().total_size()});
        } else
            return {};
        return out;
    }
    Events produce() {
        if (outgoing.empty())
            return {};
        Events out;
        auto id = outgoing.front().id;
        try {
            outgoing.front().produce(out);
        } catch (const std::exception &e) {
            out = end(Failed{id, arc::diagnostic(e)});
            out.insert(out.begin(), cancellation(id, "file read failed"));
        }
        return out;
    }
};

Transfers::Transfers(Policy policy) : state(std::make_unique<State>()) {
    state->policy = std::move(policy);
}
Transfers::~Transfers() = default;
void Transfers::policy(Policy policy) {
    state->policy = std::move(policy);
}
bool Transfers::active() const {
    return state->incoming || !state->outgoing.empty();
}
Events Transfers::produce() {
    return state->produce();
}
Events Transfers::send(const Paths &paths) {
    return state->queue(store::list(paths));
}
Shared Transfers::share(const Paths &paths) {
    auto listing = store::list(paths);
    FileList list;
    for (auto &file : listing.files)
        *list.add_entries() = file.entry;
    list.set_total_size(total(list.entries()));
    list.set_list(++state->list);
    state->shared = std::move(listing);
    return {std::move(list), state->shared->skipped};
}
void Transfers::stop_sharing() {
    state->shared.reset();
}
Events Transfers::request(uint64_t id, const FileList &list, std::span<const uint32_t> entries,
                          fs::path directory) {
    if (!id || entries.empty() || directory.empty() || state->requests.contains(id))
        throw std::invalid_argument("file request");
    Pending pending{std::move(directory), {}};
    FileMessage m;
    auto &body = *m.mutable_request();
    body.set_request(id);
    body.set_list(list.list());
    std::set<uint32_t> seen;
    for (auto i : entries) {
        if (i >= unsigned(list.entries_size()) || !seen.insert(i).second)
            throw std::invalid_argument("invalid file selection");
        body.add_entries(i);
        pending.entries.push_back(list.entries(int(i)));
    }
    if (m.ByteSizeLong() > max_channel_message)
        throw std::length_error("file selection exceeds message limit");
    state->requests.emplace(id, std::move(pending));
    return {std::move(m)};
}
Events Transfers::receive(std::string_view bytes) {
    FileMessage m;
    if (bytes.size() > max_channel_message || !m.ParseFromArray(bytes.data(), int(bytes.size())))
        throw std::invalid_argument("file message");
    return state->receive(m);
}
Events Transfers::cancel(Id id) {
    if (id.receiving) {
        if (!state->incoming || state->incoming->id != id)
            return {};
        state->incoming.reset();
        return {cancellation(id, "receiver cancelled"), Cancelled{id}};
    }
    auto &queue = state->outgoing;
    auto found = std::ranges::find(queue, id, &Outgoing::id);
    if (found == queue.end())
        return {};
    if (found != queue.begin()) {
        queue.erase(found);
        return {Cancelled{id}};
    }
    auto out = state->end(Cancelled{id});
    out.insert(out.begin(), cancellation(id, "sender cancelled"));
    return out;
}
Events Transfers::close(std::string reason, bool notify) {
    Events out;
    for (auto &tx : state->outgoing) {
        if (notify && &tx == &state->outgoing.front())
            out.emplace_back(cancellation(tx.id, reason));
        out.emplace_back(Failed{tx.id, reason});
    }
    if (auto &rx = state->incoming) {
        if (notify)
            out.emplace_back(cancellation(rx->id, reason));
        out.emplace_back(Failed{rx->id, reason});
    }
    for (auto &[id, request] : state->requests)
        out.emplace_back(Unavailable{id, reason});
    state->requests.clear();
    state->incoming.reset();
    state->outgoing.clear();
    stop_sharing();
    return out;
}
} // namespace arc::files
