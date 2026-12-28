// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include "framing.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <vector>
#include <chrono>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

namespace arc {
inline constexpr size_t max_channel_message = 256 * 1024;
// The largest shape has four bytes and at most one mask byte for each pixel.
inline constexpr size_t max_cursor_pixels = 256 * 256;
inline constexpr size_t max_cursor_message = 5 * max_cursor_pixels + 256;
struct Channel {
    std::string_view label;
    bool unreliable;
    size_t max_message = max_channel_message;
};
inline constexpr std::array<Channel, 10> channels{{{"control", false},
                                                   {"input", false},
                                                   {"pointer", true},
                                                   {"gamepad", true},
                                                   {"cursor", false, max_cursor_message},
                                                   {"cursor-pos", true},
                                                   {"presence", true},
                                                   {"clipboard", false},
                                                   {"pen", false},
                                                   {"files", false}}};

inline constexpr unsigned protocol_major = 2, protocol_minor = 0;
inline std::optional<desktoparc::v1::ErrorReport> check_version(unsigned major, unsigned minor) {
    if (major == protocol_major)
        return {};
    desktoparc::v1::ErrorReport error;
    error.set_code(desktoparc::v1::ERROR_CODE_VERSION_MISMATCH);
    error.set_message("protocol " + std::to_string(major) + "." + std::to_string(minor) +
                      " does not match the host's " + std::to_string(protocol_major) + "." +
                      std::to_string(protocol_minor));
    error.set_update_side(major < protocol_major ? "client" : "host");
    return error;
}
inline std::string refusal(const desktoparc::v1::ErrorReport &report) {
    return report.message() + " (update the " + report.update_side() + ")";
}

// Both sides apply this, so they count the same shapes.
inline bool valid_shape(const desktoparc::v1::CursorShape &shape) {
    const auto w = uint64_t(shape.width()), h = uint64_t(shape.height());
    if (!w || !h || !shape.scale_percent() || w * h > max_cursor_pixels || shape.argb().size() != w * h * 4)
        return false;
    return shape.inversion_mask().empty() || shape.inversion_mask().size() == ((w + 7) / 8) * h;
}

inline std::string frame(const google::protobuf::MessageLite &message) {
    auto len = message.ByteSizeLong();
    if (len > max_frame)
        throw std::length_error("IPC message exceeds 4 MiB");
    std::string out(len + 4, '\0');
    for (unsigned i = 0; i < 4; i++)
        out[i] = static_cast<char>(len >> (8 * i));
    if (!message.SerializeToArray(out.data() + 4, static_cast<int>(len)))
        throw std::runtime_error("invalid message");
    return out;
}

template <class T> T unframe(std::string_view data) {
    auto len = frame_size(data);
    T message;
    if (data.size() != len + 4 || !message.ParseFromArray(data.data() + 4, static_cast<int>(len)))
        throw std::invalid_argument("invalid IPC body");
    return message;
}

inline constexpr int max_displays = 4;
inline constexpr int max_participants = 4;
inline constexpr size_t max_gamepads = 4;

struct Input {
    enum Kind : uint8_t {
        KeyDown = 1,
        KeyUp,
        PointerMove,
        ButtonDown,
        ButtonUp,
        Wheel,
        ReleaseAll,
        Text,
        RelativeMove,
        PenMove,
        PenLeave,
        Touch,
        TouchFrame
    };
    static constexpr size_t wire_size = 20;
    static constexpr size_t max_contacts = 10;
    uint8_t kind, display;
    uint16_t code;
    int32_t value;
    uint16_t x, y, buttons, modifiers;
    uint32_t sequence;
    bool operator==(const Input &) const = default;
    std::array<uint8_t, wire_size> encode() const {
        std::array<uint8_t, wire_size> b{};
        size_t pos = 0;
        auto put = [&](uint32_t field, int n) {
            while (n)
                b[pos++] = uint8_t(field >> (8 * --n));
        };
        put(kind, 1);
        put(display, 1);
        put(code, 2);
        put(value, 4);
        put(x, 2);
        put(y, 2);
        put(buttons, 2);
        put(modifiers, 2);
        put(sequence, 4);
        return b;
    }
    static bool valid_kind(uint8_t kind) { return kind >= KeyDown && kind <= TouchFrame; }
    static Input decode(std::span<const uint8_t> data) {
        if (data.size() != wire_size || !valid_kind(data[0]))
            throw std::invalid_argument("invalid input record");
        auto word = [&](int i) { return uint16_t((data[i] << 8) | data[i + 1]); };
        auto dword = [&](int i) { return (uint32_t(word(i)) << 16) | word(i + 2); };
        return {data[0],  data[1],  word(2),  int32_t(dword(4)), word(8),
                word(10), word(12), word(14), dword(16)};
    }
};

// One data-channel message is one admission decision. Decode the whole
// message before exposing any records to the desktop agent.
class InputBatch {
    Input single{};
    std::vector<Input> multiple;
    InputBatch() = default;

  public:
    static InputBatch decode(std::span<const uint8_t> bytes) {
        InputBatch result;
        if (bytes.size() == Input::wire_size) {
            result.single = Input::decode(bytes);
            if (result.single.kind == Input::Touch)
                throw std::invalid_argument("missing touch frame boundary");
            return result;
        }
        if (bytes.empty() || bytes.size() % Input::wire_size)
            throw std::invalid_argument("invalid input message length");
        result.multiple.reserve(bytes.size() / Input::wire_size);
        std::bitset<Input::max_contacts> contacts;
        while (!bytes.empty()) {
            auto record = Input::decode(bytes.first(Input::wire_size));
            bytes = bytes.subspan(Input::wire_size);
            if (record.kind == Input::Touch) {
                if (record.code >= contacts.size() || contacts.test(record.code))
                    throw std::invalid_argument("invalid touch contact");
                contacts.set(record.code);
            } else if (record.kind == Input::TouchFrame) {
                contacts.reset();
            } else if (contacts.any()) {
                throw std::invalid_argument("interrupted touch frame");
            }
            result.multiple.push_back(record);
        }
        if (contacts.any())
            throw std::invalid_argument("missing touch frame boundary");
        return result;
    }

    // A button release remains valid after its display grant ends, but
    // must not move the pointer to a position on an ungranted monitor.
    void restrict_releases(const std::bitset<256> &displays) {
        auto records = multiple.empty() ? std::span<Input>(&single, 1) : std::span<Input>(multiple);
        for (auto &record : records)
            if (record.kind == Input::ButtonUp && !displays.test(record.display))
                record.display = max_displays;
    }
    std::span<const Input> records() const & {
        if (multiple.empty())
            return {&single, 1};
        return multiple;
    }
    std::span<const Input> records() const && = delete;
};

// RESERVE is the part of the estimate that video leaves free.
inline unsigned session_target(const desktoparc::v1::StreamSettings &settings, unsigned estimate,
                               double reserve) {
    unsigned automatic = std::clamp(unsigned(estimate * (1 - reserve)), 300u, 50000u);
    auto limit = std::max(settings.bandwidth_kbps(), 1000u);
    switch (settings.bandwidth_mode()) {
    case desktoparc::v1::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT:
        return std::min(automatic, limit);
    case desktoparc::v1::BANDWIDTH_MODE_FIXED:
        return limit;
    default:
        return automatic;
    }
}
inline unsigned desired_kbps(const desktoparc::v1::StreamSettings &settings) {
    auto mode = settings.bandwidth_mode();
    if (mode == desktoparc::v1::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT ||
        mode == desktoparc::v1::BANDWIDTH_MODE_FIXED)
        return std::max(settings.bandwidth_kbps(), 1000u);
    return 50000;
}
inline unsigned display_target(unsigned session, unsigned audio, unsigned displays) {
    return std::max(150u, session - std::min(session, audio)) / std::max(displays, 1u);
}

using Clock = std::chrono::steady_clock;

// The client echoes the last valid reply in its next probe. Each timestamp
// stays on its own clock, so either sender can measure changes in one-way delay.
struct ClockEcho {
    uint64_t host_send_us = 0, client_receive_us = 0;

    static constexpr std::chrono::milliseconds interval(bool transferring) {
        return std::chrono::milliseconds(transferring ? 100 : 1000);
    }
    desktoparc::v1::ControlMessage probe(uint64_t sent_us) const {
        desktoparc::v1::ControlMessage message;
        auto probe = message.mutable_clock_probe();
        probe->set_client_send_us(sent_us);
        probe->set_host_send_us(host_send_us);
        probe->set_client_receive_us(client_receive_us);
        return message;
    }
};

class SendBudget {
    Clock::time_point last;
    double rate, credit = 0;
    bool paused = false;
    bool blocked = false;
    double pause_threshold() const { return rate * 0.05; }
    void refill(Clock::time_point now) {
        // The sender cannot use its estimated bandwidth while its local
        // socket is full. Keep spending already accrued credit on capture.
        if (!blocked)
            credit = std::min(credit + std::chrono::duration<double>(now - last).count() * rate, rate * 0.1);
        last = now;
    }

  public:
    SendBudget(unsigned kbps, Clock::time_point now) : last(now), rate(kbps * 125.0) {}
    void set_rate(unsigned kbps, Clock::time_point now) {
        refill(now);
        rate = kbps * 125.0;
    }
    void set_blocked(bool value, Clock::time_point now) {
        refill(now);
        blocked = value;
    }
    void spend(size_t bytes, Clock::time_point now) {
        refill(now);
        credit -= bytes;
        if (credit < -pause_threshold())
            paused = true;
    }
    // Bytes that were spent and then dropped before they were sent.
    void refund(size_t bytes, Clock::time_point now) {
        refill(now);
        credit = std::min(credit + bytes, rate * 0.1);
    }
    bool poll(Clock::time_point now) {
        refill(now);
        if (credit >= 0)
            paused = false;
        return paused;
    }
    std::optional<Clock::time_point> resume_at() const {
        if (!paused || blocked || rate == 0)
            return {};
        return last + std::chrono::ceil<Clock::duration>(
                          std::chrono::duration<double>(std::max(0.0, -credit) / rate));
    }
};
// One budget for all monitors. The target accounts for audio once per
// session while video frames spend their actual encoded byte counts.
class Capture {
    desktoparc::v1::StreamSettings settings;
    unsigned estimate, audio = 0, displays = 1;
    double reserve = 0.1;
    SendBudget budget;

  public:
    Capture(unsigned kbps, Clock::time_point now) : estimate(kbps), budget(kbps, now) {}
    void configure(const desktoparc::v1::StreamSettings &value, unsigned audio_kbps, unsigned count) {
        settings = value;
        audio = audio_kbps;
        displays = count;
    }
    void set_rate(unsigned kbps, double part, Clock::time_point now) {
        budget.set_rate(kbps, now);
        estimate = kbps;
        reserve = part;
    }
    unsigned target() const {
        return display_target(session_target(settings, estimate, reserve), audio, displays);
    }
    unsigned desired() const { return desired_kbps(settings); }
    void spend(size_t bytes, Clock::time_point now) { budget.spend(bytes, now); }
    void refund(size_t bytes, Clock::time_point now) { budget.refund(bytes, now); }
    void set_blocked(bool blocked, Clock::time_point now) { budget.set_blocked(blocked, now); }
    bool paused(Clock::time_point now) { return budget.poll(now); }
    auto resume_at() const { return budget.resume_at(); }
};
} // namespace arc
