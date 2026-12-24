// SPDX-License-Identifier: MPL-2.0
#include "annex_b.hpp"
#include <fstream>
#include <iostream>

namespace {
using namespace arc::rtp;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("packetization contract");
}
void compare(VideoCodec codec, const binary &data) {
    auto config = std::make_shared<rtc::RtpPacketizationConfig>(321, "display", 105, 90000);
    config->sequenceNumber = 65534;
    config->timestamp = 0xff012345;
    auto actual = packetize_annex_b(codec, data, config->ssrc, config->payloadType, config->sequenceNumber,
                                    config->timestamp, 4000);
    using Separator = rtc::NalUnit::Separator;
    std::unique_ptr<rtc::RtpPacketizer> reference;
    if (codec == VideoCodec::H264)
        reference = std::make_unique<rtc::H264RtpPacketizer>(Separator::LongStartSequence, config,
                                                             video_payload_limit);
    else
        reference = std::make_unique<rtc::H265RtpPacketizer>(Separator::LongStartSequence, config,
                                                             video_payload_limit);
    rtc::message_vector expected{rtc::make_message(binary(data))};
    reference->outgoing(expected, [](auto) {});
    check(expected.size() == actual.size());
    std::vector<Bytes> payloads;
    for (size_t i = 0; i < actual.size(); ++i) {
        check(std::ranges::equal(*expected[i], actual[i]));
        auto p = Packet::parse(actual[i]);
        check(p && p->marker == (i + 1 == actual.size()) && p->payload.size() <= video_payload_limit);
        payloads.push_back(p->payload);
    }
    auto frame = assemble(codec, config->timestamp, payloads);
    check(frame && frame->data == data);
    try {
        packetize_annex_b(codec, data, 321, 105, 65534, 9000, actual.size() - 1);
    } catch (const std::length_error &) {
        return;
    }
    throw std::runtime_error("packet capacity ignored");
}
binary sample(VideoCodec codec, size_t n) {
    binary data{byte{}, byte{}, byte{}, byte{1}, codec == VideoCodec::H264 ? byte{0x65} : byte{0x26}};
    if (codec == VideoCodec::HEVC)
        data.push_back(byte{1});
    data.resize(4 + n, byte{0x55});
    if (n > 10) {
        data[8] = data[9] = byte{};
        data[10] = byte{3};
        data[11] = byte{1};
    }
    return data;
}
void reject(VideoCodec codec, binary data) {
    try {
        packetize_annex_b(codec, data, 321, 105, 1, 9000, 4000);
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("invalid Annex B frame accepted");
}
void mixed_prefixes(VideoCodec codec) {
    bool hevc = codec == VideoCodec::HEVC;
    binary canonical = sample(codec, 2239);
    auto tail = sample(codec, 15);
    canonical.insert(canonical.end(), tail.begin(), tail.end());
    for (unsigned end = 0; end < 2; ++end) {
        canonical.insert(canonical.end(),
                         {byte{}, byte{}, byte{}, byte{1}, byte(hevc ? (36 + end) * 2 : 10 + end)});
        if (hevc)
            canonical.push_back(byte{1});
    }
    auto expected = packetize_annex_b(codec, canonical, 321, 105, 65534, 9000, 4000);
    auto first = expected.size() - 2;
    check(expected[first].size() == (hevc ? 14 : 13));
    for (unsigned mask = 0; mask < 16; ++mask) {
        binary mixed;
        unsigned index = 0;
        for (size_t i = 0; i < canonical.size(); ++i) {
            if (i + 4 <= canonical.size() && get32(canonical, i) == 1 && (mask & (1u << index++)))
                continue;
            mixed.push_back(canonical[i]);
        }
        check(index == 4);
        auto actual = packetize_annex_b(codec, mixed, 321, 105, 65534, 9000, 4000);
        check(actual == expected);
        std::vector<Bytes> payloads;
        for (auto &packet : actual)
            payloads.push_back(Bytes(packet).subspan(12));
        auto frame = assemble(codec, 9000, payloads);
        check(frame && frame->data == canonical);
    }
    binary truncated = sample(codec, hevc ? 2 : 1);
    reject(codec, truncated);
    std::array<Bytes, 1> payloads{Bytes(truncated).subspan(4)};
    check(!assemble(codec, 9000, payloads));
}
void test(VideoCodec codec, std::string path) {
    mixed_prefixes(codec);
    std::ifstream file(path, std::ios::binary);
    check(file.good());
    binary fixture;
    for (char c; file.get(c);)
        fixture.push_back(byte(c));
    compare(codec, fixture);
    for (size_t n : {3, 5, 1119, 1120, 1121, 1122, 2236, 2239, 2240, 2241, 65535, 300000}) {
        auto data = sample(codec, n);
        auto required = nal_packets(codec == VideoCodec::HEVC, n);
        check(packetize_annex_b(codec, data, 321, 105, 0, 0, required).size() == required);
        compare(codec, data);
        data.insert(data.end(), fixture.begin(), fixture.end());
        compare(codec, data);
    }
    reject(codec, {});
    reject(codec, {byte{}, byte{}, byte{}, byte{1}});
    auto bad = sample(codec, 128);
    bad[4] = byte{0x80};
    reject(codec, bad);
    bad = sample(codec, 128);
    bad.insert(bad.end(), {byte{}, byte{}, byte{}, byte{1}});
    reject(codec, bad);
}
} // namespace
int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    try {
        test(VideoCodec::H264, std::string(argv[1]) + "/frame.h264");
        test(VideoCodec::HEVC, std::string(argv[1]) + "/frame.hevc");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
