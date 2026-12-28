// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "framing.hpp"
#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <utility>

namespace arc::ipc {
using Deadline = std::chrono::steady_clock::time_point;
inline constexpr size_t media_window = max_frame;
inline constexpr size_t media_chunk_limit = 64 * 1024;
// Matches the encoded packet buffer in audio::Encoder.
inline constexpr size_t microphone_packet_limit = 1500;
inline constexpr size_t plaintext_limit = 16 * 1024;
inline constexpr size_t worker_request_limit = 256 * 1024 + 1024; // file offer and IPC header

// Each side has one reader and one writer. Budgets include the four-byte
// header. Reject the declared length before reserving any payload memory.
class WorkerChannel {
    const size_t outgoing, incoming;
    virtual void write(std::span<const char>, Deadline) = 0;
    virtual void read(std::span<char>, Deadline) = 0;

  public:
    enum class Side { Service, Transport };
    explicit WorkerChannel(Side side)
        : outgoing(side == Side::Service ? max_frame + 4 : worker_request_limit),
          incoming(side == Side::Service ? worker_request_limit : max_frame + 4) {}
    virtual ~WorkerChannel() = default;
    WorkerChannel(const WorkerChannel &) = delete;
    // Unblock a pending transfer at generation shutdown. Keep buffers and
    // endpoints alive until the owning IO threads have returned.
    virtual void interrupt() noexcept = 0;
    void send(std::string_view frame, Deadline deadline) {
        if (frame.size() > outgoing || frame.size() != frame_size(frame) + 4)
            throw std::invalid_argument("invalid outgoing worker frame");
        write(frame, deadline);
    }
    std::string receive(Deadline deadline) {
        std::string frame(4, '\0');
        read(frame, deadline);
        return finish(std::move(frame), deadline);
    }
    // Long-lived sessions can be silent indefinitely. Once a frame starts,
    // a single budget covers the rest of the header and the whole payload.
    std::string receive_next(std::chrono::milliseconds budget) {
        std::string frame(4, '\0');
        read(std::span<char>(frame).first(1), Deadline::max());
        auto until = std::chrono::steady_clock::now() + budget;
        read(std::span<char>(frame).subspan(1), until);
        return finish(std::move(frame), until);
    }

  private:
    std::string finish(std::string frame, Deadline deadline) {
        auto length = frame_size(frame);
        if (length > incoming - 4)
            throw std::length_error("incoming worker frame exceeds direction limit");
        frame.resize(4 + length);
        read(std::span<char>(frame).subspan(4), deadline);
        return frame;
    }
};
} // namespace arc::ipc
