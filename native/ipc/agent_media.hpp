// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "ring.hpp"
#include <array>
#include <bitset>
#include <functional>
#include <memory>
#include <mutex>
#include <variant>

namespace arc::host {
using FrameRef = std::shared_ptr<const arc::ipc::Frame>;
using MediaWake = std::function<void()>;
enum class MediaEnd { AgentStopped, Overrun };
using MediaRead = std::variant<FrameRef, MediaEnd>;

// An empty read arms a single notification atomically with observing the
// empty queue. Drain until empty before sleeping. Only the service reads.
struct MediaFeed {
    std::bitset<256> video;
    bool audio = false;
    std::function<MediaRead(MediaWake)> take;
    // The service can mute and restore a permitted audio subscription.
    std::function<void(bool)> listen{};
    // Drain an existing sound track while new video awaits confirmation.
    std::function<MediaRead(MediaWake)> take_audio{};
};

// Feeds live with the session across console launches. Replacing a feed releases its
// queue. Viewers share one immutable copy of each encoded picture.
class AgentMedia {
    struct Reader;
    std::mutex mutex;
    std::vector<std::weak_ptr<Reader>> readers;
    FrameRef format;
    std::array<uint64_t, 256> video_bytes{};
    bool stopped = false;

  public:
    MediaFeed attach(std::bitset<256> video, bool audio);
    void publish(arc::ipc::Frame);
    uint64_t take_video_bytes(uint8_t display);
    void detach();
    void stop();
};
} // namespace arc::host
