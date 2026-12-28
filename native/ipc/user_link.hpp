// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include "worker.pb.h"
#include "win_pipe.hpp"

namespace arc::ipc::win {
using Packet = desktoparc::worker::v1::UserPacket;
inline std::wstring user_pipe(uint64_t nonce) {
    return LR"(\\.\pipe\DesktopArc-User-)" + std::to_wstring(nonce);
}
inline Packet receive_user(Pipe &pipe, HANDLE cancelled, Deadline until = Deadline::max()) {
    std::string data(4, 0);
    pipe.transfer(std::span(data).first(1), until, cancelled);
    until = std::min(until, steady_clock::now() + seconds(10));
    pipe.transfer(std::span(data).subspan(1), until, cancelled);
    data.resize(4 + frame_size(data));
    pipe.transfer(std::span(data).subspan(4), until, cancelled);
    return unframe<Packet>(data);
}
inline void send_user(Pipe &pipe, const Packet &packet, HANDLE cancelled) {
    const auto bytes = frame(packet);
    pipe.transfer(std::span(bytes), steady_clock::now() + seconds(10), cancelled);
}
} // namespace arc::ipc::win
