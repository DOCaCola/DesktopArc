// SPDX-License-Identifier: MPL-2.0
#include "audio.hpp"
#include "random.hpp"
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>

namespace arc::sim {
// The two peers read the same file. Encode and check uniqueness before the
// clock starts so neither transport pays for audio encoding in its timings.
void prepare_media(const std::filesystem::path &fixtures, unsigned seconds, uint64_t seed, const char *path) {
    if (seconds < 1 || seconds > 42)
        throw std::invalid_argument("duration must be 1 to 42 seconds");
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path, std::ios::binary);
    out.put(char(seconds));
    auto write = [&](const audio::Packet &data) {
        if (data.empty() || data.size() > 8192)
            throw std::runtime_error("invalid media fixture length");
        out.put(char(data.size() >> 8)).put(char(data.size()));
        out.write(reinterpret_cast<const char *>(data.data()), data.size());
    };
    for (auto codec : {"h264", "hevc", "av1"}) {
        std::ifstream in(fixtures / ("frame." + std::string(codec)), std::ios::binary);
        write(audio::Packet(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
    }
    SceneRandom random(seed);
    for (unsigned channels : {2, 1}) {
        audio::Encoder encoder(channels, channels == 1 ? 32 : 128);
        std::vector<float> samples(audio::frame_samples * channels);
        std::set<audio::Packet> unique;
        for (unsigned n = 0; n < seconds * 100; ++n) {
            for (float &value : samples)
                value = (int(random() >> 48) - 32768) / 131072.f;
            auto packets = encoder.push(samples);
            if (packets.size() != 1 || !unique.insert(packets.front()).second)
                throw std::runtime_error("ambiguous Opus fixture");
            write(packets.front());
        }
    }
    out.close();
}
} // namespace arc::sim
