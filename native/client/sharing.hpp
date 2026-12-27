// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "transfers.hpp"
#include "session_wake.hpp"

namespace arc::client {
struct LocalCopy {
    enum class Kind { Changed, Once, Types, Read };
    Kind kind;
    uint64_t sequence;
    clipboard::Content content;
    files::Paths paths;
};
struct FileOptions {
    bool send = false, receive = false;
    files::fs::path directory;
};
struct HostFiles {
    uint64_t sequence, list, total;
    uint32_t entries;
    files::Names names;
};
struct SharingError {
    std::string message;
};
using SharingEvent =
    std::variant<clipboard::Action, files::Event, HostFiles, SharingError, clipboard::Sending>;
struct SharingSink {
    virtual ~SharingSink() = default;
    virtual void sharing_event(const SharingEvent &) = 0;
    virtual void sending_cancelled(uint64_t sequence) = 0;
};
class SharingRun;

// Settings and sequence counters survive a reconnect. Only the newest local
// clipboard change can wait for initial control on a new connection.
class Sharing {
    struct State;
    std::unique_ptr<State> state;
    friend class SharingRun;

  public:
    Sharing();
    ~Sharing();
    void configure(clipboard::Settings options);
    void configure(FileOptions options);
    void suspend();
    bool copy(LocalCopy copy);
    bool need(uint64_t sequence, std::string mime);
    bool get();
    bool send(files::Paths paths);
    bool cancel(files::Id id);
    uint64_t fetch(uint64_t list, std::vector<uint32_t> entries, files::fs::path directory);
};

// The session thread owns SCTP admission and all callbacks. Disk I/O, hashing
// and protocol state run on a serial worker, with one outstanding reply.
class SharingRun {
    struct Worker;
    std::unique_ptr<Worker> worker;

  public:
    SharingRun(Sharing &, ChannelWriter &, const Channels &, SharingSink *, std::shared_ptr<SessionWake>);
    ~SharingRun();
    void control(bool granted);
    // True while a file is active in either direction.
    bool poll();
};
} // namespace arc::client
