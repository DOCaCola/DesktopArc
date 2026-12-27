// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <filesystem>
#include <memory>
#include <variant>
#include <vector>

namespace arc::files {
namespace fs = std::filesystem;
using desktoparc::v1::FileList;
using desktoparc::v1::FileMessage;
using desktoparc::v1::FileRefusal;
using Paths = std::vector<fs::path>;
using Names = std::vector<std::string>;
constexpr size_t chunk_size = 65536, ack_interval = 1024 * 1024, window = 8 * ack_interval;
Names clipboard_roots(const FileList &list);
Names check_path(std::string_view path);
std::string portable_name(std::string name);
std::string numbered(std::string_view name, unsigned index);

struct Policy {
    fs::path directory;
    uint64_t max_bytes = 0;
    FileRefusal reason = desktoparc::v1::FILE_REFUSAL_OFF;
    std::string message = "file reception is disabled";
};
struct Id {
    uint64_t number;
    bool receiving;
    bool operator==(const Id &) const = default;
};
struct Started {
    Id id;
    Names names;
    uint64_t total;
    Names skipped;
    uint64_t request;
};
struct Progress {
    Id id;
    uint64_t bytes, total;
};
struct Finished {
    Id id;
    Paths paths;
};
struct Cancelled {
    Id id;
};
struct Failed {
    Id id;
    std::string message;
};
struct Unavailable {
    uint64_t request;
    std::string message;
};
using Event = std::variant<FileMessage, Started, Progress, Finished, Cancelled, Failed, Unavailable>;
using Events = std::vector<Event>;
struct Shared {
    FileList list;
    Names skipped;
};

// One instance per session. The files channel is reliable and ordered.
// Nonzero requests name a subset of a previously advertised clipboard list.
class Transfers {
    struct State;
    std::unique_ptr<State> state;

  public:
    explicit Transfers(Policy policy = {});
    ~Transfers();
    void policy(Policy policy);
    Events send(const Paths &paths);
    Shared share(const Paths &paths);
    void stop_sharing();
    Events request(uint64_t request, const FileList &list, std::span<const uint32_t> entries,
                   fs::path directory);
    Events cancel(Id id);
    Events close(std::string reason, bool notify);
    Events receive(std::string_view bytes);
    // Pull at most one chunk or entry terminator when the channel has room.
    // An empty batch means idle or waiting for the peer's acceptance or ACK.
    Events produce();
    bool active() const;
};
} // namespace arc::files
