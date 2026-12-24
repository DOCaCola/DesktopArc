// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <bit>
#include <cstdint>

namespace arc::sim {
// Reproduce the rand 0.8 StdRng sequence for deterministic frame-size fixtures.
// Simulation only. The session itself uses the peer library's random source.
class SceneRandom {
    std::array<uint32_t, 16> state{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    std::array<uint32_t, 16> block{};
    unsigned index = 16;
    static void quarter(uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) {
        a += b;
        d = std::rotl(d ^ a, 16);
        c += d;
        b = std::rotl(b ^ c, 12);
        a += b;
        d = std::rotl(d ^ a, 8);
        c += d;
        b = std::rotl(b ^ c, 7);
    }
    void refill() {
        block = state;
        for (int round = 0; round < 6; round++) {
            for (int j = 0; j < 4; j++)
                quarter(block[j], block[j + 4], block[j + 8], block[j + 12]);
            for (int j = 0; j < 4; j++)
                quarter(block[j], block[4 + (j + 1) % 4], block[8 + (j + 2) % 4], block[12 + (j + 3) % 4]);
        }
        for (unsigned j = 0; j < 16; j++)
            block[j] += state[j];
        if (++state[12] == 0)
            ++state[13];
        index = 0;
    }

  public:
    explicit SceneRandom(uint64_t seed) {
        for (int j = 4; j < 12; j++) {
            seed = seed * 6364136223846793005ULL + 11634580027462260723ULL;
            state[j] = std::rotr(uint32_t(((seed >> 18) ^ seed) >> 27), int(seed >> 59));
        }
    }
    uint64_t operator()() {
        if (index == 16)
            refill();
        auto lo = block[index++];
        return lo | (uint64_t(block[index++]) << 32);
    }
};
} // namespace arc::sim
