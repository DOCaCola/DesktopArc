// SPDX-License-Identifier: MPL-2.0
#include "sharing.hpp"
#include <thread>
#include <utility>

namespace arc::client {
namespace {
struct Need {
    uint64_t sequence;
    std::string mime;
};
struct Get {};
struct Fetch {
    uint64_t id, list;
    std::vector<uint32_t> entries;
    files::fs::path directory;
};
struct Packet {
    bool files;
    rtc::binary bytes;
};
using Command = std::variant<LocalCopy, Need, Get, Fetch, files::Paths, files::Id, Packet>;
struct Batch {
    uint64_t generation;
    std::optional<TransferQueue::Packet> packet;
    std::vector<SharingEvent> events;
    std::optional<uint64_t> superseded = {};
    bool transferring = false;
};
} // namespace

struct Sharing::State {
    std::mutex mutex;
    std::condition_variable changed;
    std::weak_ptr<SessionWake> wake;
    clipboard::Settings options{false, false};
    FileOptions file_options;
    bool permitted = false, initial = true, dirty = true;
    uint64_t next = 1, generation = 1;
    std::deque<Command> commands;
    std::optional<LocalCopy> latest;
    std::optional<Packet> incoming;
    std::optional<Batch> output;
    std::vector<uint64_t> abandoned;

    // Only the serial worker touches the protocol engines.
    clipboard::Sync clip{{false, false}};
    files::Transfers file;

    void invalidate() {
        ++generation;
        incoming.reset();
        latest.reset();
        for (auto &command : commands)
            if (auto *fetch = std::get_if<Fetch>(&command))
                abandoned.push_back(fetch->id);
        commands.clear();
        changed.notify_one();
        if (auto session = wake.lock())
            session->notify();
    }
    void suspend() {
        initial = false;
        latest.reset();
        if (permitted) {
            permitted = false;
            invalidate();
        }
    }
    bool push(Command command) {
        if (!permitted)
            return false;
        commands.push_back(std::move(command));
        changed.notify_one();
        return true;
    }
};
Sharing::Sharing() : state(std::make_unique<State>()) {
}
Sharing::~Sharing() = default;
void Sharing::configure(clipboard::Settings options) {
    auto &s = *state;
    std::lock_guard lock(s.mutex);
    if (options.restricts(s.options))
        s.invalidate();
    s.options = options;
    s.dirty = true;
    s.changed.notify_one();
}
void Sharing::configure(FileOptions options) {
    auto &s = *state;
    std::lock_guard lock(s.mutex);
    if ((s.file_options.send && !options.send) || (s.file_options.receive && !options.receive))
        s.invalidate();
    s.file_options = std::move(options);
    s.dirty = true;
    s.changed.notify_one();
}
void Sharing::suspend() {
    std::lock_guard lock(state->mutex);
    state->suspend();
}
bool Sharing::copy(LocalCopy copy) {
    auto &s = *state;
    std::lock_guard lock(s.mutex);
    if (copy.kind == LocalCopy::Kind::Read)
        return s.push(std::move(copy));
    if (!s.initial && !s.permitted)
        return false;
    // A copy clears prior content even if the new content cannot cross.
    // Do not retain disabled formats or secrets until control is granted.
    if ((!s.options.send && copy.kind != LocalCopy::Kind::Once) ||
        (copy.content.sensitive && !s.options.sensitive)) {
        copy.content.formats.clear();
        copy.paths.clear();
    }
    if (!s.file_options.send) {
        copy.paths.clear();
        copy.content.formats.erase(clipboard::files);
    }
    s.latest = std::move(copy);
    s.changed.notify_one();
    return true;
}
bool Sharing::get() {
    std::lock_guard lock(state->mutex);
    return state->push(Get{});
}
bool Sharing::need(uint64_t sequence, std::string mime) {
    std::lock_guard lock(state->mutex);
    return state->push(Need{sequence, std::move(mime)});
}
bool Sharing::send(files::Paths paths) {
    std::lock_guard lock(state->mutex);
    return state->file_options.send && state->push(std::move(paths));
}
bool Sharing::cancel(files::Id id) {
    std::lock_guard lock(state->mutex);
    return state->push(id);
}
uint64_t Sharing::fetch(uint64_t list, std::vector<uint32_t> entries, files::fs::path directory) {
    std::lock_guard lock(state->mutex);
    if (!state->file_options.receive)
        return 0;
    auto id = state->next++;
    return state->push(Fetch{id, list, std::move(entries), std::move(directory)}) ? id : 0;
}

struct SharingRun::Worker {
    Sharing::State &s;
    ChannelWriter &writer;
    std::array<std::shared_ptr<rtc::DataChannel>, 2> streams;
    SharingSink *sink;
    std::shared_ptr<SessionWake> wake;
    size_t cursor = 0;
    uint64_t admitted = 0;
    bool transferring = false;
    std::optional<clipboard::Sending> sending;
    std::optional<uint64_t> active;
    TransferQueue queue;
    std::optional<files::FileList> remote;
    clipboard::Settings options{false, false};
    FileOptions file_options;
    std::jthread thread;

    Worker(Sharing::State &s, ChannelWriter &writer, const Channels &channels, SharingSink *sink,
           std::shared_ptr<SessionWake> wake)
        : s(s), writer(writer), streams{channels[7], channels[9]}, sink(sink), wake(wake),
          queue(s.file, s.clip) {
        std::lock_guard lock(s.mutex);
        s.wake = wake;
        s.dirty = true;
        admitted = s.generation;
        thread = std::jthread([this, initial = admitted](std::stop_token stop) {
            try {
                run(stop, initial);
            } catch (...) {
                this->wake->fail(std::current_exception());
            }
        });
    }

    void publish(const SharingEvent &event) {
        if (sink)
            sink->sharing_event(event);
    }
    void cancel_sending() {
        if (active && sink)
            sink->sending_cancelled(*active);
        active.reset();
        sending.reset();
    }
    void deliver(std::vector<SharingEvent> &events, bool valid) {
        for (auto &event : events) {
            // Terminal file events also settle pending requests on a revoked connection.
            if (valid || std::holds_alternative<files::Event>(event) ||
                (std::holds_alternative<clipboard::Action>(event) &&
                 std::holds_alternative<clipboard::TransferCancelled>(std::get<clipboard::Action>(event))))
                publish(event);
        }
    }
    ~Worker() {
        thread.request_stop();
        {
            std::lock_guard lock(s.mutex);
            s.permitted = false;
            s.initial = true;
            s.wake.reset();
            s.invalidate();
        }
        thread.join();
        if (s.output) {
            deliver(s.output->events, false);
            s.output.reset();
        }
        cancel_sending();
        for (auto &action : s.clip.reset())
            publish(action);
        for (auto &event : s.file.close("connection lost", false))
            publish(event);
        for (auto id : s.abandoned)
            publish(files::Event{files::Unavailable{id, "connection lost"}});
        s.abandoned.clear();
    }

    void poll() {
        std::unique_lock lock(s.mutex);
        if (admitted != s.generation) {
            admitted = s.generation;
            transferring = false;
            writer.discard_transfers();
            lock.unlock();
            cancel_sending();
            lock.lock();
        }
        if (sending && !writer.pending_transfer("clipboard") && !streams[0]->bufferedAmount()) {
            auto sent = std::move(*sending);
            sending.reset();
            if (sent.last)
                active.reset();
            lock.unlock();
            publish(sent);
            lock.lock();
        }
        if (!s.incoming && !s.initial) {
            for (size_t n = 0; n < streams.size(); ++n) {
                size_t index = (cursor + n) % streams.size();
                if (auto packet = streams[index]->receive()) {
                    cursor = 1 - index;
                    if (s.permitted) {
                        s.incoming.emplace(Packet{index == 1, std::get<rtc::binary>(std::move(*packet))});
                        s.changed.notify_one();
                    } else
                        wake->notify();
                    break;
                }
            }
        }
        if (!s.output)
            return;
        auto &batch = *s.output;
        bool valid = batch.generation == s.generation;
        transferring = valid && batch.transferring;
        if (valid && batch.packet) {
            auto &item = *batch.packet;
            if (writer.pending_transfer(item.label) || (item.label == "clipboard" && sending))
                return;
            auto &channel = streams[item.label == "files"];
            if (!channel->isOpen()) {
                if (channel->isClosed())
                    throw std::runtime_error("transfer channel closed");
                return;
            }
            if (writer.submit(item.label, item.bytes, Clock::now()) == Admission::Backpressure)
                return;
            if (item.progress) {
                sending = std::move(item.progress);
                active = sending->sequence;
            }
        }
        auto superseded = batch.superseded;
        auto events = std::move(batch.events);
        s.output.reset();
        s.changed.notify_one();
        lock.unlock();
        if (superseded && active == superseded)
            cancel_sending();
        deliver(events, valid);
    }

    void collect(Batch &batch, files::Events events) {
        for (auto &event : events)
            batch.events.emplace_back(std::move(event));
    }
    void collect(Batch &batch, clipboard::Actions actions) {
        for (auto &action : actions) {
            if (std::holds_alternative<clipboard::PlaceDelayed>(action) ||
                std::holds_alternative<clipboard::TransferCancelled>(action))
                remote.reset();
            auto *format = std::get_if<clipboard::FormatReady>(&action);
            if (!format || format->mime != clipboard::files) {
                batch.events.emplace_back(std::move(action));
                continue;
            }
            files::FileList list;
            try {
                if (!file_options.receive || !list.ParseFromString(format->data))
                    throw std::invalid_argument("invalid clipboard file list");
                auto names = files::clipboard_roots(list);
                batch.events.emplace_back(HostFiles{format->sequence, list.list(), list.total_size(),
                                                    static_cast<uint32_t>(list.entries_size()),
                                                    std::move(names)});
                remote = std::move(list);
            } catch (const std::invalid_argument &error) {
                batch.events.emplace_back(SharingError{error.what()});
                batch.events.emplace_back(clipboard::Action{clipboard::TransferCancelled{format->sequence}});
            }
        }
    }

    void execute(Batch &batch, LocalCopy request) {
        using Kind = LocalCopy::Kind;
        auto &content = request.content;
        auto &clip = s.clip;
        bool read = request.kind == Kind::Read;
        if (!read)
            s.file.stop_sharing();
        if (request.kind == Kind::Types) {
            clipboard::Mimes names;
            for (auto &[mime, data] : content.formats)
                if (mime != clipboard::files || file_options.send)
                    names.push_back(mime);
            collect(batch, queue.stage(clip.offered(std::move(names), content.sensitive)));
            return;
        }
        if (auto text = content.formats.find(clipboard::text); text != content.formats.end())
            text->second = clipboard::to_wire(text->second);
        bool list = false;
        if (!request.paths.empty() && file_options.send && (!content.sensitive || options.sensitive) &&
            (read ? clip.awaiting(request.sequence, clipboard::files)
                  : options.send || request.kind == Kind::Once)) {
            try {
                auto shared = s.file.share(request.paths);
                auto bytes = shared.list.SerializeAsString();
                // Directory enumeration can outlive a copy or a control grant.
                bool stale;
                {
                    std::lock_guard lock(s.mutex);
                    stale = s.latest.has_value() || s.generation != batch.generation;
                }
                if (stale) {
                    s.file.stop_sharing();
                    return;
                }
                if (bytes.size() > options.max_bytes)
                    throw std::length_error("clipboard file list exceeds size limit");
                content.formats.emplace(clipboard::files, std::move(bytes));
                list = true;
            } catch (const std::exception &error) {
                s.file.stop_sharing();
                batch.events.emplace_back(SharingError{error.what()});
            }
        }
        auto actions = read                         ? clip.read(request.sequence, std::move(content))
                       : request.kind == Kind::Once ? clip.send_once(std::move(content))
                                                    : clip.changed(std::move(content));
        if (list && !clip.advertises(clipboard::files))
            s.file.stop_sharing();
        collect(batch, queue.stage(std::move(actions)));
    }
    void execute(Batch &batch, Need request) {
        collect(batch, queue.stage(s.clip.needed(request.sequence, request.mime)));
    }
    void execute(Batch &batch, Get) { collect(batch, queue.stage(s.clip.accept_held())); }
    void execute(Batch &batch, files::Paths paths) {
        try {
            collect(batch, queue.stage(s.file.send(paths)));
        } catch (const std::exception &error) {
            batch.events.emplace_back(SharingError{error.what()});
        }
    }
    void execute(Batch &batch, files::Id id) { collect(batch, queue.stage(s.file.cancel(id))); }
    void execute(Batch &batch, Fetch request) {
        try {
            if (!remote || remote->list() != request.list)
                throw std::invalid_argument("host clipboard changed");
            collect(batch, queue.stage(s.file.request(request.id, *remote, request.entries,
                                                      std::move(request.directory))));
        } catch (const std::exception &error) {
            batch.events.emplace_back(files::Event{files::Unavailable{request.id, error.what()}});
        }
    }
    void execute(Batch &batch, Packet packet) {
        auto &bytes = packet.bytes;
        if (packet.files) {
            collect(batch, queue.stage(
                               s.file.receive({reinterpret_cast<const char *>(bytes.data()), bytes.size()})));
            return;
        }
        clipboard::Message message;
        if (!message.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
            throw std::runtime_error("invalid clipboard message");
        if (message.has_offer()) {
            auto formats = message.mutable_offer()->mutable_formats();
            auto end = std::remove_if(formats->begin(), formats->end(), [&](const auto &format) {
                auto &name = format.mime();
                return name != clipboard::text && name != clipboard::html && name != clipboard::rtf &&
                       name != clipboard::png && !(name == clipboard::files && file_options.receive);
            });
            formats->erase(end, formats->end());
            remote.reset();
        }
        collect(batch, queue.stage(s.clip.receive(message)));
    }
    void run(std::stop_token stop, uint64_t generation) {
        std::unique_lock lock(s.mutex);
        bool producing = false, prefer_peer = false;
        while (true) {
            s.changed.wait(lock, [&] {
                return stop.stop_requested() ||
                       (!s.output &&
                        (generation != s.generation || s.dirty ||
                         (s.permitted && (producing || s.incoming || s.latest || !s.commands.empty()))));
            });
            if (stop.stop_requested())
                return;
            bool reset = generation != s.generation;
            generation = s.generation;
            bool permitted = s.permitted;
            bool configure = reset || s.dirty;
            if (configure) {
                options = s.options;
                file_options = s.file_options;
                s.dirty = false;
            }
            auto lost = std::exchange(s.abandoned, {});
            std::optional<Command> command;
            if (!reset && permitted && queue.ready()) {
                if (s.latest) {
                    command = std::move(*s.latest);
                    s.latest.reset();
                    prefer_peer = true;
                } else if (s.incoming && (prefer_peer || s.commands.empty())) {
                    command = std::move(*s.incoming);
                    s.incoming.reset();
                    prefer_peer = false;
                    wake->notify();
                } else if (!s.commands.empty()) {
                    command = std::move(s.commands.front());
                    s.commands.pop_front();
                    prefer_peer = true;
                }
            }
            lock.unlock();
            Batch batch{generation, {}, {}};
            if (reset) {
                queue.discard();
                remote.reset();
                collect(batch, s.clip.reset());
                collect(batch, queue.stage(s.file.close("sharing permission changed", permitted)));
                for (auto id : lost)
                    batch.events.emplace_back(
                        files::Event{files::Unavailable{id, "sharing permission changed"}});
            }
            if (configure) {
                collect(batch, s.clip.configure(options));
                files::Policy policy;
                if (file_options.receive)
                    policy.directory = file_options.directory;
                s.file.policy(std::move(policy));
            }
            if (command) {
                auto before = s.clip.offer_number();
                std::visit([&](auto &value) { execute(batch, std::move(value)); }, *command);
                if (before != s.clip.offer_number())
                    batch.superseded = before;
            }
            files::Events events;
            batch.packet = queue.pull(events);
            collect(batch, std::move(events));
            batch.transferring = s.file.active();
            producing = batch.packet.has_value() || !queue.ready();
            lock.lock();
            if (batch.packet || !batch.events.empty() || batch.superseded) {
                s.output = std::move(batch);
                wake->notify();
            }
        }
    }
};
SharingRun::SharingRun(Sharing &sharing, ChannelWriter &writer, const Channels &channels, SharingSink *sink,
                       std::shared_ptr<SessionWake> wake)
    : worker(std::make_unique<Worker>(*sharing.state, writer, channels, sink, std::move(wake))) {
}
SharingRun::~SharingRun() = default;
void SharingRun::control(bool granted) {
    auto &s = worker->s;
    std::lock_guard lock(s.mutex);
    if (!granted) {
        s.suspend();
        return;
    }
    s.initial = false;
    s.permitted = true;
    s.changed.notify_one();
}
bool SharingRun::poll() {
    worker->poll();
    return worker->transferring;
}
} // namespace arc::client
