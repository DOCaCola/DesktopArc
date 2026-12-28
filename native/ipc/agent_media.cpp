// SPDX-License-Identifier: MPL-2.0
#include "agent_media.hpp"
#include "worker_channel.hpp"
#include <algorithm>
#include <deque>
#include <utility>

namespace arc::host {
using arc::ipc::Kind;
struct AgentMedia::Reader {
    std::bitset<256> video;
    bool audio;
    FrameRef format;
    std::mutex mutex;
    std::deque<FrameRef> queue;
    size_t bytes = 0;
    MediaWake wake;
    std::optional<MediaEnd> end;

    Reader(std::bitset<256> displays, bool sound) : video(displays), audio(sound) {}
    MediaRead take(MediaWake notify, bool sound_only = false) {
        std::lock_guard lock(mutex);
        if (end)
            return *end;
        auto next = queue.begin();
        if (sound_only)
            next = std::find_if(next, queue.end(), [](const auto &frame) { return frame->kind != Kind::Video; });
        if (next == queue.end()) {
            wake = std::move(notify);
            return FrameRef{};
        }
        auto item = std::move(*next);
        queue.erase(next);
        bytes -= item->data.size();
        return item;
    }
    MediaWake finish(MediaEnd reason) {
        end = reason;
        queue.clear();
        bytes = 0;
        return std::exchange(wake, {});
    }
    MediaWake deliver(const FrameRef &item) {
        if (item->kind == Kind::Video && !video.test(item->display))
            return {};
        std::lock_guard lock(mutex);
        if (end)
            return {};
        if (item->kind == Kind::AudioFormat)
            format = item;
        if (item->kind != Kind::Video && !audio)
            return {};
        return append(item);
    }
    MediaWake listen(bool enabled) {
        std::lock_guard lock(mutex);
        if (end || audio == enabled)
            return {};
        audio = enabled;
        if (enabled)
            return format ? append(format) : MediaWake{};
        std::erase_if(queue, [&](const FrameRef &item) {
            if (item->kind == Kind::Video)
                return false;
            bytes -= item->data.size();
            return true;
        });
        return {};
    }
    MediaWake append(const FrameRef &item) {
        // Stop only this viewer on overload. Dropping an arbitrary access
        // unit could break dependent pictures or lose an audio layout.
        if (queue.size() == 512 || item->data.size() > arc::ipc::media_window - bytes)
            return finish(MediaEnd::Overrun);
        queue.push_back(item);
        bytes += item->data.size();
        return std::exchange(wake, {});
    }
};

MediaFeed AgentMedia::attach(std::bitset<256> video, bool audio) {
    auto reader = std::make_shared<Reader>(video, audio);
    std::lock_guard lock(mutex);
    if (stopped)
        throw std::logic_error("console media generation has ended");
    if (format)
        reader->deliver(format);
    std::erase_if(readers, [](auto &entry) { return entry.expired(); });
    readers.push_back(reader);
    MediaFeed feed{video, audio, [reader](MediaWake notify) { return reader->take(std::move(notify)); }};
    if (audio) {
        feed.take_audio = [reader](MediaWake notify) { return reader->take(std::move(notify), true); };
        feed.listen = [reader](bool enabled) {
            if (auto notify = reader->listen(enabled))
                notify();
        };
    }
    return feed;
}
void AgentMedia::publish(arc::ipc::Frame record) {
    if (record.kind < Kind::Video || record.kind > Kind::AudioFormat || record.data.empty() ||
        record.data.size() > arc::ipc::media_window)
        throw std::invalid_argument("invalid console media record");
    auto item = std::make_shared<const arc::ipc::Frame>(std::move(record));
    std::vector<MediaWake> ready;
    {
        std::lock_guard lock(mutex);
        if (stopped)
            throw std::logic_error("console media generation has ended");
        if (item->kind == Kind::AudioFormat)
            format = item;
        if (item->kind == Kind::Video)
            video_bytes[item->display] += item->data.size();
        for (auto &entry : readers)
            if (auto reader = entry.lock())
                if (auto wake = reader->deliver(item))
                    ready.push_back(std::move(wake));
    }
    for (auto &wake : ready)
        wake();
}
uint64_t AgentMedia::take_video_bytes(uint8_t display) {
    std::lock_guard lock(mutex);
    return std::exchange(video_bytes[display], 0);
}
// The old producer has joined. Drop its queued pictures and audio format
// without cancelling an armed read on the negotiated track.
void AgentMedia::detach() {
    std::lock_guard lock(mutex);
    format.reset();
    video_bytes.fill(0);
    for (auto &entry : readers) {
        if (auto reader = entry.lock()) {
            std::lock_guard guard(reader->mutex);
            reader->queue.clear();
            reader->bytes = 0;
            reader->format.reset();
        }
    }
}
void AgentMedia::stop() {
    std::vector<MediaWake> ready;
    {
        std::lock_guard lock(mutex);
        stopped = true;
        format.reset();
        for (auto &entry : readers) {
            if (auto reader = entry.lock()) {
                std::lock_guard guard(reader->mutex);
                if (!reader->end)
                    if (auto wake = reader->finish(MediaEnd::AgentStopped))
                        ready.push_back(std::move(wake));
            }
        }
        readers.clear();
    }
    for (auto &wake : ready)
        wake();
}
} // namespace arc::host
