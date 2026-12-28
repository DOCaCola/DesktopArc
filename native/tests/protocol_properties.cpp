// SPDX-License-Identifier: MPL-2.0
// Deterministic generated-input tests. Run under the same sanitizers as
// the fixture suite. No network, credentials or application data required.
#include "feedback.hpp"
#include "ring.hpp"
#include "signals.hpp"
#include "worker.pb.h"
#include <iostream>
#include <random>
#include <source_location>
namespace {
using namespace arc;
using namespace arc::rtp;
using namespace std::chrono_literals;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("protocol property at line " + std::to_string(where.line()));
}
template <typename Operation> void reject(Operation operation) {
    try {
        operation();
    } catch (const std::invalid_argument &) {
        return;
    } catch (const std::length_error &) {
        return;
    } catch (const wire::Json::exception &) {
        return;
    }
    throw std::runtime_error("unexpected acceptance");
}
struct Trials {
    std::mt19937 rng;
    alignas(64) std::array<uint8_t, sizeof(ipc::Header) + 2048> storage{};
    ipc::Ring writer = ipc::Ring::initialize(storage);
    ipc::Ring reader = ipc::Ring::attach(storage);
    uint32_t number(uint32_t limit) { return uint32_t(rng()) % limit; }
    void messages() {
        // Event frames and worker envelopes have different schemas and the same framing.
        Input record{uint8_t(1 + number(13)), uint8_t(rng()),  uint16_t(rng()),
                     int32_t(rng()),          uint16_t(rng()), uint16_t(rng()),
                     uint16_t(rng()),         uint16_t(rng()), uint32_t(rng())};
        auto bytes = record.encode();
        check(Input::decode(bytes) == record);
        reject([&] { Input::decode(std::span(bytes).first(number(20))); });
        using Request = desktoparc::worker::v1::Request;
        Request request;
        auto h = request.mutable_header();
        h->set_version(1);
        h->set_generation(rng());
        h->set_connection(rng());
        h->set_request(rng());
        request.set_input(bytes.data(), bytes.size());
        auto encoded = frame(request);
        check(unframe<Request>(encoded).SerializeAsString() == request.SerializeAsString());
        encoded[number(4)] ^= char(1 << number(8));
        reject([&] { unframe<Request>(encoded); });
        auto name = std::to_string(rng());
        auto packet = wire::broker_signal(name, {{"type", "candidate"}, {"candidate", "candidate:" + name}});
        for (auto link : {wire::Link::ToBroker, wire::Link::FromBroker}) {
            auto parsed = wire::parse(link, packet);
            check(parsed.at("session_id") == name &&
                  parsed.at("signal").at("candidate") == "candidate:" + name);
            reject([&] { wire::parse(link, std::string_view(packet).substr(0, number(packet.size()))); });
        }
        wire::Json hello = {{"type", "hello"},
                            {"protocol_major", uint32_t(rng())},
                            {"device_name", name},
                            {"device_key", name}};
        check(wire::parse(wire::Link::Direct, hello.dump()) == hello);
        hello.erase("device_key");
        reject([&] { wire::parse(wire::Link::Direct, hello.dump()); });
    }
    void records() {
        ipc::Frame sent{ipc::Kind(1 + number(3)),
                        uint8_t(rng()),
                        bool(number(2)),
                        uint8_t(rng()),
                        rng(),
                        rng(),
                        rng(),
                        std::vector<uint8_t>(number(970)),
                        rng()};
        for (auto &b : sent.data)
            b = uint8_t(rng());
        check(writer.push(sent) == ipc::WriteResult::Written);
        check(reader.pop() == sent && !reader.pop());
    }
    void media() {
        auto seq = uint16_t(rng());
        auto timestamp = uint32_t(rng());
        binary data(12 + 1 + number(1150));
        data[0] = byte(0x80);
        data[1] = byte(0x80 | 96);
        put16(data, 2, seq);
        put32(data, 4, timestamp);
        put32(data, 8, 7);
        for (size_t i = 12; i < data.size(); ++i)
            data[i] = byte(rng());
        auto packet = Packet::parse(data);
        check(packet && packet->sequence == seq && packet->timestamp == timestamp && packet->marker &&
              packet->payload.size() == data.size() - 12);
        check(!Packet::parse(Bytes(data).first(number(12))));
        auto parts = packet->payload;
        size_t cut = number(parts.size() + 1);
        std::array<Bytes, 2> group{parts.first(cut), parts.subspan(cut)};
        for (auto codec : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
            if (auto decoded = assemble(codec, timestamp, group))
                check(decoded->timestamp == timestamp && !decoded->data.empty() &&
                      decoded->data.size() <= 8 * 1024 * 1024);
        }
        ArrivalLog log;
        auto start = Time{} + std::chrono::milliseconds(rng());
        size_t count = 2 + number(120);
        std::vector<bool> received(count);
        for (size_t i = 0; i < count; ++i) {
            received[i] = !i || i == count - 1 || number(4) > 0;
            if (received[i])
                log.add(uint16_t(seq + i), start + std::chrono::microseconds(250 * i));
        }
        auto report = log.report(7);
        auto samples = decode_twcc(report);
        check(samples.size() == count);
        for (size_t i = 0; i < count; ++i) {
            check(samples[i].sequence == uint16_t(seq + i) &&
                  samples[i].received_ticks.has_value() == received[i]);
            if (received[i])
                check(*samples[i].received_ticks - *samples[0].received_ticks == int64_t(i));
        }
        report.resize(number(report.size()));
        check(decode_twcc(report).empty());
    }
};
} // namespace
int main(int argc, char **argv) try {
    auto seed = argc > 1 ? std::stoul(argv[1]) : 71527;
    auto iterations = argc > 2 ? std::stoul(argv[2]) : 2000;
    Trials tests;
    tests.rng.seed(seed);
    for (size_t i = 0; i < iterations; ++i) {
        tests.messages();
        tests.records();
        tests.media();
    }
    std::cout << "Protocol properties passed for " << iterations << " iterations with seed " << seed << '\n';
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
