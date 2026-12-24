// SPDX-License-Identifier: MPL-2.0
#include "media.hpp"
#include "session_wake.hpp"
extern "C" {
#include "swift_bridge.h"
}
void exercise_media(void (*install)(uint64_t), void (*detach)(uint64_t)) {
    arc::client::Media session(2);
    session.microphone(std::make_shared<arc::SessionWake>());
    install(session.id());
    auto packets = session.drain();
    if (packets.size() != 1 || packets.front().capture_us != 0)
        std::abort();
    std::array<uint8_t, 5> bytes{0, 0, 0, 1, 0x65};
    if (!session.video(3, 1, true, 720, bytes))
        std::abort();
    arc::audio::Encoder sound(2, 128);
    auto host = sound.push(std::vector<float>(1920, 0.2f));
    for (auto &packet : host)
        session.receive(true, packet);
    detach(session.id());
    if (session.video(3, 1, true, 820, bytes))
        std::abort();
}
