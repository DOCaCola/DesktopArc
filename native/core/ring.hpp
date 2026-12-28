// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace arc::ipc {
using Bytes = std::span<uint8_t>;
inline constexpr size_t default_capacity = 16 * 1024 * 1024, record_size = 48;
struct alignas(64) Header {
    std::atomic_uint32_t magic{}, capacity{};
    alignas(64) std::atomic_uint64_t write{};
    alignas(64) std::atomic_uint64_t read{};
};
static_assert(sizeof(Header) == 192 && alignof(Header) == 64 && offsetof(Header, capacity) == 4 &&
              offsetof(Header, write) == 64 && offsetof(Header, read) == 128);
static_assert(std::atomic_uint64_t::is_always_lock_free && std::atomic_uint32_t::is_always_lock_free);
enum class Kind : uint8_t { Video = 1, Audio = 2, AudioFormat = 3 };
struct Frame {
    Kind kind;
    uint8_t display;
    bool keyframe;
    uint8_t codec;
    uint64_t capture_us, encode_start_us, encode_end_us;
    std::vector<uint8_t> data;
    // The StartStream command that produced this picture. Zero for sound.
    uint64_t stream_id = 0;
    bool operator==(const Frame &) const = default;
};
enum class WriteResult { Written, Full, TooLarge };

// The mapping owner guarantees that both views live for the entire transfer.
// Exactly one producer calls push and one consumer calls pop.
class Ring {
    Header &header;
    Bytes data;
    Ring(Header &h, Bytes b) : header(h), data(b) {}
    void validate(uint64_t read, uint64_t write) const;

  public:
    static Ring initialize(Bytes mapping);
    static Ring attach(Bytes mapping);
    WriteResult push(const Frame &);
    std::optional<Frame> pop();
};
} // namespace arc::ipc
