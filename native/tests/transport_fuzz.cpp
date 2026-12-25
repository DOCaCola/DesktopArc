// SPDX-License-Identifier: MPL-2.0
// The input supplies frame bytes, fragmentation points and a delivery trace.
// Compare each reconstructed message with the synthetic source of truth.
#include "video_receiver.hpp"
#include "pacer.hpp"
#include "annex_b.hpp"
#include <cstdlib>
namespace {
using namespace arc::rtp;
void require(bool condition) {
    if (!condition)
        std::abort();
}
void transport(Bytes data, uint16_t seq) {
    ArrivalLog arrivals;
    std::vector<std::optional<int64_t>> ticks;
    size_t i = 0;
    for (auto b : data.first(std::min<size_t>(data.size(), 256))) {
        bool present = !i || i == std::min<size_t>(data.size(), 256) - 1 || (unsigned(b) & 3);
        if (present) {
            int64_t tick = 1024 + int64_t(i * 16) + unsigned(b) * 2;
            arrivals.add(uint16_t(seq + i), Time{} + 250us * tick);
            ticks.push_back(tick);
        } else
            ticks.push_back({});
        ++i;
    }
    auto report = arrivals.report(100);
    auto samples = decode_twcc(report);
    require(samples.size() == ticks.size());
    for (size_t j = 0; j < ticks.size(); ++j)
        require(samples[j].sequence == uint16_t(seq + j) && samples[j].received_ticks == ticks[j]);
    require(decode_twcc(Bytes(report).first(seq % report.size())).empty());
    report[0] |= byte{0x20};
    report.resize(report.size() + 4);
    put16(report, 2, report.size() / 4 - 1);
    report.back() = byte{4};
    auto padded = decode_twcc(report);
    require(padded.size() == samples.size());
    for (size_t j = 0; j < samples.size(); ++j)
        require(padded[j].sequence == samples[j].sequence &&
                padded[j].received_ticks == samples[j].received_ticks);
    report.back() = byte{0};
    require(decode_twcc(report).empty());
}
void annex_b(VideoCodec codec, Bytes data, uint16_t sequence) {
    binary input{byte{}, byte{}, byte{}, byte{1}};
    input.insert(input.end(), data.begin(), data.end());
    try {
        auto packets = packetize_annex_b(codec, input, 321, 105, sequence, 9000, 4000);
        std::vector<Bytes> payloads;
        for (const auto &packet : packets) {
            auto p = Packet::parse(packet);
            require(p && p->sequence == sequence++ && p->payload.size() <= video_payload_limit);
            payloads.push_back(p->payload);
        }
        auto frame = assemble(codec, 9000, payloads);
        require(frame.has_value());
        // The receiver normalizes short start codes to four bytes.
        auto normalized =
            packetize_annex_b(codec, frame->data, 321, 105, uint16_t(sequence - packets.size()), 9000, 4000);
        require(normalized == packets);
    } catch (const std::invalid_argument &) {
        // Arbitrary bytes include forbidden types and incomplete units.
    }
}
void fragment(VideoCodec codec, Bytes data, size_t cut, uint16_t sequence) {
    binary first, last, expected;
    if (codec == VideoCodec::AV1) {
        first = {byte{0x58}, byte{0x30}};
        last = {byte{0x90}};
        expected = {byte{0x32}};
        size_t n = data.size();
        do {
            expected.push_back(byte((n & 127) | (n > 127 ? 128 : 0)));
            n >>= 7;
        } while (n);
    } else {
        expected = {byte{0}, byte{0}, byte{0}, byte{1}};
        if (codec == VideoCodec::H264) {
            first = {byte{0x7c}, byte{0x85}};
            last = {byte{0x7c}, byte{0x45}};
            expected.push_back(byte{0x65});
        } else {
            first = {byte{0x62}, byte{1}, byte{0x93}};
            last = {byte{0x62}, byte{1}, byte{0x53}};
            expected.insert(expected.end(), {byte{0x26}, byte{1}});
        }
    }
    first.insert(first.end(), data.begin(), data.begin() + cut);
    last.insert(last.end(), data.begin() + cut, data.end());
    expected.insert(expected.end(), data.begin(), data.end());
    std::array<Bytes, 2> parts{first, last};
    const uint32_t timestamp = uint32_t(sequence) * 90000u;
    auto decoded = assemble(codec, timestamp, parts);
    require(decoded && decoded->data == expected && decoded->timestamp == timestamp && decoded->key);
    for (auto part : parts)
        require(!assemble(codec, timestamp, std::span(&part, 1)));

    // Establish the first sequence number, then vary delivery order across
    // frame boundaries. All gaps are filled before their retry deadline. A
    // keyframe skips earlier ones once it is complete, if its start is known.
    ArrivalLog arrivals;
    std::vector<uint32_t> shown, expected_frames;
    const bool skips = codec == VideoCodec::AV1 || (unsigned(data[0]) & 128);
    VideoReceiver queue(
        {100, 96, VideoRoute::Repair{200, 120}}, codec, 999, arrivals, Time{},
        [](binary report) {
            require(!rtcp_content(report).empty() && rtcp_kind(report) == 0x81cd && get32(report, 8) == 100 &&
                    report.size() <= 1120);
        },
        [&](Frame frame) {
            require(frame.key && frame.data == expected);
            shown.push_back(frame.timestamp);
        });
    queue.lost = [] { std::abort(); };
    std::array<unsigned, 8> order{0, 1, 2, 3, 4, 5, 6, 7};
    for (size_t i = order.size() - 1; i > 1; --i)
        std::swap(order[i], order[1 + unsigned(data[i % data.size()]) % i]);
    auto arrival = Time{};
    std::array<unsigned, 4> received{};
    unsigned next = 0;
    for (auto i : order) {
        Packet packet{uint16_t(sequence + i),
                      timestamp + (i / 2) * 1500,
                      100,
                      96,
                      bool(i % 2),
                      uint16_t(sequence + i),
                      parts[i % 2]};
        binary repaired;
        if ((unsigned(data[i % data.size()]) & 1) != 0) {
            repaired.resize(2);
            put16(repaired, 0, packet.sequence);
            repaired.insert(repaired.end(), packet.payload.begin(), packet.payload.end());
            packet.sequence = uint16_t(i);
            packet.pt = 120;
            packet.ssrc = 200;
            packet.payload = repaired;
        }
        queue.receive(packet, arrival);
        queue.poll(arrival);
        arrival += 1ms;
        ++received[i / 2];
        for (auto frame = next; frame < 4 && (frame == next || skips); ++frame)
            if (received[frame] == 2) {
                expected_frames.push_back(timestamp + frame * 1500);
                next = frame + 1;
            }
        require(shown == expected_frames);
    }
    require(next == 4 && !queue.pending() && arrivals.size() == order.size());

    Pacer pacer(arrival);
    pacer.add(100, 200, 120);
    std::array<binary, 2> frame;
    for (size_t i = 0; i < parts.size(); ++i) {
        auto &media = frame[i];
        media.resize(12);
        media[0] = byte{0x80};
        media[1] = byte(i == 1 ? 224 : 96);
        put16(media, 2, sequence + i);
        put32(media, 4, timestamp);
        put32(media, 8, 100);
        media.insert(media.end(), parts[i].begin(), parts[i].end());
    }
    pacer.keyframe(100, frame);
    for (auto &media : frame) {
        pacer.enqueue(std::move(media));
        auto released = pacer.take(arrival).value();
        require(get32(released.second, 8) == 100);
    }
    auto nack = feedback(1, 205, 100, 16);
    put16(nack, 12, sequence);
    put16(nack, 14, 1);
    require(!pacer.nack(nack, arrival, 10ms) && !pacer.nack(nack, arrival, 10ms));
    require(pacer.queued_bytes() == first.size() + last.size() + 4);
    auto check_repair = [&](Bytes repair, size_t index) {
        auto rtx = Packet::parse(repair);
        require(rtx && rtx->pt == 120 && rtx->ssrc == 200 && rtx->marker == (index == 1) &&
                rtx->timestamp == timestamp && rtx->sequence == index && rtx->twcc == 2 + index);
        require(rtx->payload.size() >= 2 && get16(rtx->payload, 0) == uint16_t(sequence + index) &&
                std::ranges::equal(rtx->payload.subspan(2), parts[index]));
    };
    for (size_t i = 0; i < parts.size(); ++i)
        check_repair(pacer.take(arrival).value().second, i);
    const auto stats = pacer.repair_totals();
    require(pacer.empty() && !pacer.queued_bytes() && !stats.pending_bytes && !stats.discarded_packets &&
            stats.retransmitted == stats.original);
}
} // namespace
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *input, size_t size) {
    if (size < 6 || size > 4096)
        return 0;
    auto bytes = std::as_bytes(std::span(input, size));
    auto data = bytes.subspan(4);
    uint16_t sequence = get16(bytes, 0);
    transport(data, sequence);
    auto codec = static_cast<VideoCodec>(input[2] % 3);
    if (codec != VideoCodec::AV1)
        annex_b(codec, data, sequence);
    fragment(codec, data, 1 + get16(bytes, 2) % (data.size() - 1), sequence);
    return 0;
}
