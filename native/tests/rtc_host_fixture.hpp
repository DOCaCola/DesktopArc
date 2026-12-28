// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker_fixture.hpp"
#include "temp.hpp"
#include <atomic>
#include <set>

namespace worker_test {
struct Events : ServiceEvents {
    std::atomic_uint successful = 0, released = 0, reads = 0;
    Fingerprint owner_key{};
    AgentMedia source;
    std::set<ConnectionId> offered;
    ServiceResponse dispatch(ConnectionId id, pb::ControlMessage command) override {
        pb::ControlMessage reply;
        if (command.has_stream_settings()) {
            if (!offered.insert(id).second)
                return {};
            auto offer = reply.mutable_display_offer();
            offer->add_modes(pb::DISPLAY_MODE_HOST_DISPLAYS);
            auto monitor = offer->add_monitors();
            monitor->set_primary(true);
            monitor->set_width_px(320);
            monitor->set_height_px(192);
            return {{std::move(reply)}, {}};
        }
        require(command.has_display_request() &&
                command.display_request().mode() == pb::DISPLAY_MODE_HOST_DISPLAYS);
        auto layout = reply.mutable_display_status();
        layout->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        auto display = layout->add_displays();
        display->set_mid("screen");
        display->set_width_px(320);
        display->set_height_px(192);
        display->set_codec(pb::CODEC_H264);
        auto data = arc::test::read("frame.h264");
        auto feed = source.attach(1, true);
        arc::ipc::Frame key{arc::ipc::Kind::Video, 0, true, 1, 100000, 100050, 100800,
                            {data.begin(), data.end()}};
        feed.take = [read = std::move(feed.take), key = std::move(key)](MediaWake wake) mutable -> MediaRead {
            if (!key.data.empty())
                return std::make_shared<const arc::ipc::Frame>(std::exchange(key, {}));
            return read(std::move(wake));
        };
        ServiceResponse response{{std::move(reply)}, std::move(feed)};
        response.input_displays.set(0);
        response.feedback = [](const ipc::VideoFeedback &) {};
        response.stream_id = 1;
        return response;
    }
    void action(ConnectionId, Action action) override {
        if (auto audit = std::get_if<LogsRead>(&action)) {
            require(audit->device == owner_key && audit->account == "Controller");
            ++reads;
        }
        if (std::holds_alternative<SignedIn>(action))
            ++successful;
    }
    void input(ConnectionId, std::span<const arc::Input>) override {
        throw std::runtime_error("unexpected probe input");
    }
    void release(ConnectionId) noexcept override { ++released; }
};
struct Capture {
    std::string expected = arc::test::read("frame.h264");
    std::atomic_uint matches{0};
    static void receive(void *context, uint32_t display, uint32_t codec, bool key, uint64_t time,
                        const uint8_t *bytes, size_t count) {
        auto &capture = *static_cast<Capture *>(context);
        if (!display && codec == 1 && key && time == 100000 &&
            std::string_view(reinterpret_cast<const char *>(bytes), count) == capture.expected)
            ++capture.matches;
    }
};
} // namespace worker_test
