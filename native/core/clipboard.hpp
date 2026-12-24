// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <variant>

namespace arc::clipboard {
inline constexpr size_t chunk_size = 64 * 1024;
inline constexpr auto text = "text/plain", html = "text/html", rtf = "text/rtf", png = "image/png",
                      files = "application/x-desktoparc-file-list";

std::string to_wire(std::string_view input);
std::string to_crlf(std::string_view input);
std::string to_cf_html(std::string_view input);
std::optional<std::string> from_cf_html(std::string_view document);

using Message = desktoparc::v1::ClipboardMessage;
using Formats = std::map<std::string, std::string>;
using Mimes = std::vector<std::string>;

struct Settings {
    bool send, receive;
    uint64_t max_bytes = 32 * 1024 * 1024;
    bool sensitive = false;
    bool restricts(const Settings &previous) const {
        return (!send && previous.send) || (!receive && previous.receive) ||
               (!sensitive && previous.sensitive) || max_bytes < previous.max_bytes;
    }
};
struct Content {
    Formats formats;
    bool sensitive = false;
};
struct PlaceDelayed {
    uint64_t sequence;
    Mimes mimes;
    bool sensitive;
};
struct FormatReady {
    uint64_t sequence;
    std::string mime, data;
};
struct Receiving {
    uint64_t sequence;
    Mimes mimes;
    uint64_t bytes, total;
};
struct Sending {
    uint64_t sequence;
    Mimes mimes;
    uint64_t bytes, total;
    bool last;
};
struct TransferFinished {
    uint64_t sequence;
};
struct TransferCancelled {
    uint64_t sequence;
};
struct ReadLocal {
    uint64_t sequence;
    Mimes mimes;
};
using Action = std::variant<Message, PlaceDelayed, FormatReady, Receiving, TransferFinished,
                            TransferCancelled, ReadLocal>;
using Actions = std::vector<Action>;

class Sync {
    struct Incoming {
        std::optional<uint64_t> expected;
        std::string data;
        size_t received = 0;
        bool requested = false, complete = false;
    };
    struct Transfer {
        uint64_t sequence;
        std::map<std::string, Incoming> formats;
    };
    struct Outgoing {
        uint64_t sequence;
        bool on_demand;
        Formats data;
        std::set<std::string> pending;
        std::deque<std::string> ready;
        size_t offset = 0;
        Mimes sent = {};
        uint64_t bytes = 0;
    };
    Settings settings;
    uint64_t next = 1;
    std::optional<Transfer> incoming;
    std::optional<Outgoing> outgoing;
    std::optional<desktoparc::v1::ClipboardOffer> held;
    Formats remote_holds;

    Actions offer(Content content, bool on_demand);
    void cancel(Actions &out, bool notify);
    void place(const desktoparc::v1::ClipboardOffer &offer, Actions &out);
    Actions request(const desktoparc::v1::ClipboardRequest &request);
    Actions chunk(const desktoparc::v1::ClipboardChunk &chunk);

  public:
    explicit Sync(Settings initial) : settings(initial) {}
    Actions configure(Settings updated);
    Actions reset();
    Actions changed(Content content);
    Actions send_once(Content content);
    Actions offered(Mimes names, bool sensitive);
    Actions accept_held();
    Actions needed(uint64_t sequence, const std::string &mime);
    Actions read(uint64_t sequence, Content content);
    Actions receive(const Message &message);
    std::optional<Message> produce(Sending *progress = nullptr);
    bool awaiting(uint64_t sequence, const std::string &mime) const;
    bool advertises(const std::string &mime) const;
    std::optional<uint64_t> offer_number() const {
        return outgoing ? std::optional{outgoing->sequence} : std::nullopt;
    }
};
} // namespace arc::clipboard
