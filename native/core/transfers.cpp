// SPDX-License-Identifier: MPL-2.0
#include "transfers.hpp"
namespace arc {
files::Events TransferQueue::stage(files::Events events) {
    if (!ready())
        throw std::logic_error("undelivered transfer reply");
    std::erase_if(events, [&](const auto &event) {
        auto *m = std::get_if<files::FileMessage>(&event);
        if (m)
            replies.push_back({"files", m->SerializeAsString()});
        return m != nullptr;
    });
    return events;
}
clipboard::Actions TransferQueue::stage(clipboard::Actions actions) {
    if (!ready())
        throw std::logic_error("undelivered transfer reply");
    std::erase_if(actions, [&](const auto &action) {
        auto *m = std::get_if<clipboard::Message>(&action);
        if (m)
            replies.push_back({"clipboard", m->SerializeAsString()});
        return m != nullptr;
    });
    return actions;
}
bool TransferQueue::next_file(files::Events &events) {
    auto batch = file.produce();
    if (batch.empty())
        return false;
    for (auto &event : stage(std::move(batch)))
        events.push_back(std::move(event));
    file_first = false;
    return true;
}
bool TransferQueue::next_clipboard() {
    clipboard::Sending progress;
    auto message = clip.produce(&progress);
    if (!message)
        return false;
    replies.push_back({"clipboard", message->SerializeAsString(), std::move(progress)});
    file_first = true;
    return true;
}
std::optional<TransferQueue::Packet> TransferQueue::pull(files::Events &events) {
    if (replies.empty()) {
        bool produced =
            file_first ? next_file(events) || next_clipboard() : next_clipboard() || next_file(events);
        if (!produced || replies.empty())
            return {};
    }
    auto packet = std::move(replies.front());
    replies.pop_front();
    return packet;
}
files::Events TransferPump::pump(Clock::time_point now) {
    files::Events events;
    constexpr auto reserve = std::max(files::chunk_size, clipboard::chunk_size) + 256;
    while (!ready() || writer.bulk_room() >= reserve) {
        auto packet = pull(events);
        if (!packet)
            break;
        if (writer.submit(packet->label, packet->bytes, now) == Admission::Backpressure) {
            retry(std::move(*packet));
            break;
        }
    }
    return events;
}
} // namespace arc
