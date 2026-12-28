// SPDX-License-Identifier: MPL-2.0
#include "ring.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace arc::ipc {
namespace {
static_assert(std::endian::native == std::endian::little);
constexpr uint32_t magic = 0x44415232;
size_t rounded(size_t n) {
    return (record_size + n + 7) & ~size_t(7);
}
void check(bool valid) {
    if (!valid)
        throw std::invalid_argument("invalid media ring");
}
Header *address(Bytes mapping) {
    check(mapping.size() >= sizeof(Header) + 2 * record_size &&
          uintptr_t(mapping.data()) % alignof(Header) == 0);
    return reinterpret_cast<Header *>(mapping.data());
}
template <class T> void put(uint8_t *out, T value) {
    std::memcpy(out, &value, sizeof value);
}
template <class T> T get(const uint8_t *in) {
    T value;
    std::memcpy(&value, in, sizeof value);
    return value;
}
} // namespace
Ring Ring::initialize(Bytes mapping) {
    auto *where = address(mapping);
    auto capacity = mapping.size() - sizeof(Header);
    check(capacity <= UINT32_MAX && capacity % 8 == 0);
    auto *h = std::construct_at(where);
    h->capacity.store(uint32_t(capacity), std::memory_order_relaxed);
    h->magic.store(magic, std::memory_order_release);
    return Ring(*h, mapping.subspan(sizeof(Header)));
}
Ring Ring::attach(Bytes mapping) {
    auto &h = *address(mapping);
    check(h.magic.load(std::memory_order_acquire) == magic);
    auto capacity = h.capacity.load(std::memory_order_relaxed);
    check(capacity >= 2 * record_size && capacity % 8 == 0 && capacity <= mapping.size() - sizeof(Header));
    return Ring(h, mapping.subspan(sizeof(Header), capacity));
}
void Ring::validate(uint64_t read, uint64_t write) const {
    check(read % 8 == 0 && write % 8 == 0 && write >= read && write - read <= data.size());
}
WriteResult Ring::push(const Frame &frame) {
    check(frame.kind >= Kind::Video && frame.kind <= Kind::AudioFormat);
    if (frame.data.size() > data.size() / 2 || rounded(frame.data.size()) > data.size() / 2)
        return WriteResult::TooLarge;
    auto total = rounded(frame.data.size());
    auto write = header.write.load(std::memory_order_relaxed);
    auto read = header.read.load(std::memory_order_acquire);
    validate(read, write);
    auto pos = write % data.size(), tail = data.size() - pos;
    size_t skip = tail < total ? tail : 0;
    if (write - read + skip + total > data.size())
        return WriteResult::Full;
    check(write <= UINT64_MAX - skip - total);
    if (skip >= record_size) {
        auto marker = data.data() + pos;
        std::memset(marker, 0, record_size);
        put(marker, uint32_t(skip));
    }
    write += skip;
    auto dst = data.data() + write % data.size();
    std::memset(dst, 0, record_size);
    put(dst, uint32_t(total));
    put(dst + 4, uint32_t(frame.data.size()));
    dst[8] = uint8_t(frame.kind);
    dst[9] = frame.display;
    dst[10] = frame.keyframe;
    dst[11] = frame.codec;
    put(dst + 16, frame.capture_us);
    put(dst + 24, frame.encode_start_us);
    put(dst + 32, frame.encode_end_us);
    put(dst + 40, frame.stream_id);
    if (!frame.data.empty())
        std::memcpy(dst + record_size, frame.data.data(), frame.data.size());
    header.write.store(write + total, std::memory_order_release);
    return WriteResult::Written;
}
std::optional<Frame> Ring::pop() {
    auto read = header.read.load(std::memory_order_relaxed);
    auto write = header.write.load(std::memory_order_acquire);
    validate(read, write);
    if (read == write)
        return {};
    // A skip, including a short tail without a marker, is published in the
    // same release as its following frame. Only one skip is possible.
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        auto pos = read % data.size(), tail = data.size() - pos;
        auto src = data.data() + pos;
        if (tail < record_size) {
            check(write - read >= tail + record_size);
            read += tail;
            continue;
        }
        check(write - read >= record_size);
        std::array<uint8_t, record_size> local;
        std::memcpy(local.data(), src, local.size());
        auto total = get<uint32_t>(local.data()), length = get<uint32_t>(local.data() + 4);
        if (!local[8]) {
            check(!length && total == tail && write - read >= tail + record_size);
            read += tail;
            continue;
        }
        check(local[8] <= uint8_t(Kind::AudioFormat) && local[10] <= 1 && total <= tail &&
              total <= data.size() / 2 && total <= write - read && total == rounded(length));
        Frame frame{Kind(local[8]),
                    local[9],
                    bool(local[10]),
                    local[11],
                    get<uint64_t>(local.data() + 16),
                    get<uint64_t>(local.data() + 24),
                    get<uint64_t>(local.data() + 32),
                    std::vector<uint8_t>(src + record_size, src + record_size + length),
                    get<uint64_t>(local.data() + 40)};
        header.read.store(read + total, std::memory_order_release);
        return frame;
    }
    throw std::invalid_argument("repeated media wrap");
}
} // namespace arc::ipc
