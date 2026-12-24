// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "channels.hpp"
#include "clipboard.hpp"
#include "files.hpp"
namespace arc {
// Run on the transfer executor. Stage one protocol transition at a time.
// The consumer retains each pulled packet until admitted to the writer.
class TransferQueue {
    files::Transfers &file;
    clipboard::Sync &clip;

  public:
    struct Packet {
        std::string_view label;
        std::string bytes;
        std::optional<clipboard::Sending> progress = {};
    };

  private:
    std::deque<Packet> replies;
    bool file_first = true;
    bool next_file(files::Events &events);
    bool next_clipboard();

  protected:
    void retry(Packet packet) { replies.push_front(std::move(packet)); }

  public:
    TransferQueue(files::Transfers &file, clipboard::Sync &clip) : file(file), clip(clip) {}
    void discard() { replies.clear(); }
    bool ready() const { return replies.empty(); }
    files::Events stage(files::Events events);
    clipboard::Actions stage(clipboard::Actions actions);
    std::optional<Packet> pull(files::Events &events);
};

// Inline consumer for a connection whose owner is also the transfer executor.
class TransferPump : public TransferQueue {
    ChannelWriter &writer;

  public:
    TransferPump(ChannelWriter &writer, files::Transfers &file, clipboard::Sync &clip)
        : TransferQueue(file, clip), writer(writer) {}
    files::Events pump(Clock::time_point now);
};
} // namespace arc
