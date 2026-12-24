// SPDX-License-Identifier: MPL-2.0
// Check wire-format invariants against generated messages. No sockets,
// identity keys, persistent storage or operating system IPC are used.
#include "signals.hpp"
#include "worker.pb.h"
#include <cstdlib>

namespace {
using namespace arc;
using wire::Json;
using wire::Link;
namespace ipc = desktoparc::worker::v1;

void require(bool valid) {
    if (!valid)
        std::abort();
}
template <typename F> void reject(F decode) {
    try {
        decode();
    } catch (const std::invalid_argument &) {
        return;
    } catch (const std::length_error &) {
        return;
    } catch (const Json::exception &) {
        return;
    }
    std::abort();
}

void signal(unsigned selector, std::string name) {
    for (auto &c : name)
        c = char(uint8_t(c) & 127);
    Json message;
    const char *required;
    switch (selector % 5) {
    case 0:
        message = {
            {"type", "hello"}, {"device_key", "test"}, {"device_name", name}, {"protocol_major", selector}};
        required = "device_name";
        break;
    case 1:
    case 2:
        message = {{"type", selector % 5 == 1 ? "offer" : "answer"}, {"sdp", name}, {"signature", "test"}};
        required = "sdp";
        break;
    case 3:
        message = {{"type", "candidate"}, {"candidate", selector & 1 ? Json(name) : Json(nullptr)}};
        required = "type";
        break;
    default:
        message = {{"type", "bye"}, {"reason", "ended"}, {"message", name}};
        required = "message";
    }
    auto encoded = message.dump();
    require(wire::parse(Link::Direct, encoded) == message);
    auto envelope = wire::broker_signal(name, message);
    for (auto link : {Link::ToBroker, Link::FromBroker}) {
        auto body = wire::parse(link, envelope);
        require(body.at("session_id") == name && body.at("signal") == message);
    }
    message.erase(required);
    reject([&] { wire::parse(Link::Direct, message.dump()); });
    encoded.pop_back();
    reject([&] { wire::parse(Link::Direct, encoded); });
}

void framing(unsigned selector, std::string_view bytes) {
    ipc::Request request;
    auto header = request.mutable_header();
    header->set_version(1);
    header->set_generation(selector);
    header->set_request(bytes.size());
    header->set_connection(1);
    switch (selector % 14) {
    case 0:
        request.set_input(bytes.data(), bytes.size());
        break;
    case 1:
        request.set_control(bytes.data(), bytes.size());
        break;
    case 2:
        request.set_media_consumed(bytes.size());
        break;
    case 3:
        request.mutable_close();
        break;
    case 4:
        request.mutable_direct_read();
        break;
    case 5:
        request.set_direct_write(bytes.data(), bytes.size());
        break;
    case 6:
        request.mutable_upgraded();
        break;
    case 7: {
        auto key = request.mutable_identify()->mutable_public_key();
        for (auto c : bytes)
            key->push_back(char(uint8_t(c) & 127));
        break;
    }
    case 8:
        request.mutable_confirm()->set_negotiation(bytes.size() + 1);
        break;
    case 9:
        request.mutable_read_media();
        break;
    case 10:
        request.set_microphone_packet(bytes.data(), bytes.size());
        break;
    case 11:
        request.set_presence(bytes.data(), bytes.size());
        break;
    case 12:
        request.set_gamepad_state(bytes.data(), bytes.size());
        break;
    default:
        request.mutable_answer()->set_negotiation(bytes.size());
    }
    auto packet = frame(request);
    require(frame_size(packet) + 4 == packet.size());
    auto decoded = unframe<ipc::Request>(packet);
    require(frame(decoded) == packet && decoded.operation_case() == request.operation_case());
    require(unframe<ipc::Reply>(packet).decision_case() == ipc::Reply::DECISION_NOT_SET);
    ipc::Reply reply;
    *reply.mutable_header() = *header;
    switch (selector % 12) {
    case 0:
        reply.mutable_control()->add_messages(bytes.data(), bytes.size());
        reply.mutable_control()->mutable_offer()->set_negotiation(bytes.size() + 1);
        break;
    case 1:
        reply.set_direct_data(bytes.data(), bytes.size());
        break;
    case 2:
        reply.mutable_header()->set_request(0);
        reply.mutable_direct_open();
        break;
    case 3:
        reply.mutable_media()->set_payload(bytes.data(), bytes.size());
        reply.mutable_media()->set_total(bytes.size());
        break;
    case 4:
        reply.set_gamepad_feedback(bytes.data(), bytes.size());
        break;
    case 5:
        reply.set_participant_pointer(bytes.data(), bytes.size());
        break;
    case 6:
        reply.mutable_media_ready();
        break;
    case 7:
        reply.set_media_failure(ipc::MEDIA_OVERRUN);
        break;
    case 8:
        reply.set_departure(ipc::REPLACED);
        break;
    case 9:
        reply.set_accepted(false);
        break;
    case 10:
        reply.mutable_closed();
        break;
    default:
        reply.mutable_header()->set_request(0);
        reply.mutable_permit()->set_negotiation(bytes.size() + 1);
    }
    require(frame(unframe<ipc::Reply>(frame(reply))) == frame(reply));
    require(unframe<ipc::Request>(frame(reply)).operation_case() == ipc::Request::OPERATION_NOT_SET);
    reject([&] { unframe<ipc::Request>(std::string_view(packet).substr(0, selector % packet.size())); });
    packet[selector % 4] ^= char(1 << (selector / 4 % 8));
    reject([&] { unframe<ipc::Request>(packet); });
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size || size > 4096)
        return 0;
    std::string_view bytes(reinterpret_cast<const char *>(data + 1), size - 1);
    if (*data & 0x80)
        framing(*data, bytes);
    else
        signal(*data, std::string(bytes));
    return 0;
}
