// SPDX-License-Identifier: MPL-2.0
#include "direct_input.hpp"
#include "preferences.hpp"
#include "client_login.hpp"
#include "session_end.hpp"
#include <iostream>

namespace {
using namespace std::chrono_literals;
using namespace arc;
using namespace arc::client;
namespace pb = desktoparc::v1;

void require(bool ok) {
    if (!ok)
        throw std::runtime_error("session status assertion");
}
void authentication() {
    struct Result {
        bool ready = false, locked = false;
    } result;
    ArcSignInCallbacks callbacks{};
    callbacks.context = &result;
    callbacks.ready = [](void *context, const ArcHostKey *key, const char *name, bool mac,
                         const ArcSignInOption *options, size_t count) {
        auto &value = *static_cast<Result *>(context);
        value.ready = std::string_view(name) == "Host" && *key->display && mac && count == 1 &&
                      options[0] == ARC_HOST_ACCOUNT;
    };
    callbacks.failed = [](void *context, ArcSignInFailure failure, const char *message, uint32_t retry) {
        auto &value = *static_cast<Result *>(context);
        value.locked =
            failure == ARC_TOO_MANY_ATTEMPTS && std::string_view(message) == "Locked" && retry == 120;
    };
    auto wake = std::make_shared<SessionWake>();
    ClientLogin login(callbacks);
    pb::Hello hello;
    hello.set_device_name("Host");
    hello.set_platform(pb::PLATFORM_MACOS);
    hello.add_sign_in_methods(pb::SIGN_IN_METHOD_UNSPECIFIED);
    hello.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT);
    pb::ControlMessage request;
    auto user = request.mutable_sign_in()->mutable_host_account();
    user->set_user_name("Test");
    require(!login.submit(request));
    login.begin({}, hello, wake);
    require(result.ready);
    user->set_password(std::string(65536, 'x'));
    require(!login.submit(request));
    user->set_password("fixture");
    require(login.submit(request) && !login.submit(request) && wake->wait(Clock::now()));
    user->clear_password();
    auto accepted = login.take();
    require(accepted && accepted->sign_in().host_account().password() == "fixture" && !login.take());
    pb::SignInResult failed;
    failed.set_failure(pb::SIGN_IN_FAILURE_TOO_MANY_ATTEMPTS);
    failed.set_retry_after_seconds(120);
    failed.set_message("Locked");
    login.failed(failed);
    require(result.locked && !login.submit(request));
    login.close();
    require(!login.submit(request));
}
void displays() {
    Preferences prefs;
    pb::DisplayOffer offer;
    offer.add_modes(pb::DISPLAY_MODE_HOST_DISPLAYS);
    offer.add_modes(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    offer.set_max_virtual_displays(2);
    prefs.offer(offer);
    pb::DisplayRequest request;
    request.set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    request.set_sizing(pb::VIRTUAL_DISPLAY_SIZING_FIXED);
    auto panel = request.add_virtual_displays();
    panel->set_width_px(1280);
    panel->set_height_px(720);
    auto left = request.add_virtual_displays();
    *left = *panel;
    left->set_x(-1280);
    left->set_y(150);
    require(prefs.virtual_displays(request));
    request.set_fit_running_modes(true);
    require(!prefs.virtual_displays(request));
    require(prefs.displays_pending());
    auto pair = prefs.take_displays(true);
    require(pair.virtual_displays_size() == 2 && pair.virtual_displays(1).x() == -1280 &&
            pair.virtual_displays(1).y() == 150 && !pair.fit_running_modes());
    pb::DisplayStatus status;
    status.set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    prefs.layout(status);
    request.mutable_virtual_displays()->RemoveLast();
    require(prefs.virtual_displays(request));
    require(prefs.take_displays(false).fit_running_modes());
    require(!prefs.take_displays(true).fit_running_modes());
    status.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    status.add_displays()->set_monitor_index(5);
    status.add_monitors()->set_index(5);
    prefs.layout(status);
    auto restored = prefs.take_displays(true);
    require(!prefs.displays_pending() && restored.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS &&
            restored.host_monitor_indexes_size() == 1 && restored.host_monitor_indexes(0) == 5 &&
            !restored.virtual_displays_size());
    request.mutable_virtual_displays(0)->set_width_px(1);
    require(!prefs.virtual_displays(request) && !prefs.displays_pending());
}
void clocks() {
    Clock::time_point start{};
    Reception received(start);
    received.keyframe(0, start);
    received.picture(1, 0, 1000, start);
    pb::ClockReply reply;
    reply.set_host_receive_us(10);
    reply.set_host_send_us(10);
    require(!received.reply(reply, start + 1ms)); // No matching probe.
    received.picture(1, 0, 1000, start + 2ms);
    reply.set_client_send_us(received.probe(start + 5ms).clock_probe().client_send_us());
    constexpr uint64_t host = 48000000000ULL; // Past the first 90 kHz wrap.
    reply.set_host_receive_us(host + 6000);
    reply.set_host_send_us(host + 5000); // Reversed timestamps must not consume the probe.
    received.reply(reply, start + 6ms);
    reply.set_host_send_us(host + 6000);
    require(received.reply(reply, start + 7ms) == start + 5ms);
    reply.set_host_receive_us(6000);
    reply.set_host_send_us(6000);
    received.reply(reply, start + 7ms); // A duplicate must not change the estimate.
    require(received.next_probe(false) == start + 1005ms && received.next_probe(true) == start + 105ms);
    auto probe = received.probe(start + 8ms).clock_probe();
    require(probe.host_send_us() == host + 6000 && probe.client_receive_us() == 7000);
    reply.set_client_send_us(probe.client_send_us());
    received.reply(reply, start + 28ms); // Slower sample.
    for (unsigned delay : {50, 20, 10}) {
        auto ticks = uint32_t(host / 100 * 9 + (100 - delay) * 90);
        received.picture(0, ticks, 1000, start + 100ms);
    }
    pb::HostStatistics stats;
    auto first = received.report(stats, start + 1s);
    require(first.received_fps == 3 && first.received_kbps == 24 && first.requests == 1);
    require(first.median_us == 20000 && first.max_us == 50000);
    auto empty = received.report(stats, start + 2s);
    require(!empty.requests && !empty.received_fps && !empty.received_kbps && !empty.max_us);
    stats.set_display(1);
    auto second = received.report(stats, start + 1s);
    require(second.received_fps == 2 && !second.median_us && !second.max_us);
    HostActivity activity(start);
    require(activity.deadline() == start + 2s && !activity.change(start + 1999ms));
    require(activity.change(start + 2s).value().silent && !activity.change(start + 3s));
    require(activity.deadline() == start + 6s && !activity.lost(start + 5999ms) && activity.lost(start + 6s));
    activity.received(start + 4s);
    activity.received(start + 1s);
    require(!activity.change(start + 4s).value().silent && activity.deadline() == start + 6s);
}
void participants() {
    Participants people;
    pb::Participants list;
    list.set_your_id(1);
    for (unsigned i = 1; i <= 4; ++i)
        list.add_participants()->set_id(i);
    people.replace(list);
    require(people.shared() && !people.includes(1) && people.includes(4));
    auto rejected = [&] {
        try {
            people.replace(list);
        } catch (const std::invalid_argument &) {
            return true;
        }
        return false;
    };
    list.add_participants()->set_id(5);
    require(rejected());
    list.mutable_participants()->RemoveLast();
    list.mutable_participants(1)->set_id(3);
    require(rejected());
    list.clear_participants();
    list.add_participants()->set_id(4);
    require(rejected());
    list.set_your_id(4);
    people.replace(list);
    require(!people.shared());
    Clock::time_point now{};
    Presence updates;
    updates.point(0, 1, 2, true);
    require(updates.take(now).has_value());
    updates.point(0, 3, 4, true);
    updates.point(0, 5, 6, true);
    require(updates.deadline() == now + 33ms && !updates.take(now + 32ms));
    pb::PresencePointer point;
    require(point.ParseFromString(updates.take(now + 33ms).value()) && point.x() == 5 && point.y() == 6);
    updates.point(0, 0, 0, false);
    require(updates.take(now + 34ms).value().empty());
    DirectInput input(keys::Platform::Mac);
    input.attach(std::make_shared<SessionWake>());
    input.access(pb::ROLE_VIEWER);
    input.displays({0});
    input.pictures(1);
    input.ownership(false, DirectInput::Mode::Display);
    require(!input.request_logs() && !input.pointer({0, 1, 2}));
    input.participants(true);
    require(input.pointer({0, 1, 2}) && input.pointer_left(0) && !input.key(4, true));
    try {
        input.ownership(true, DirectInput::Mode::Display);
        require(false);
    } catch (const std::invalid_argument &) {
    }
    input.access(pb::ROLE_OWNER);
    input.ownership(true, DirectInput::Mode::Display);
    require(!input.pointer_left(0));
    require(input.request_logs());
    input.detach();
    require(!input.request_logs() && !input.pointer_left(0));
}
void pause_transitions() {
    configure_sctp();
    rtc::Configuration settings;
    settings.bindAddress = "127.0.0.1";
    settings.disableAutoNegotiation = true;
    rtc::PeerConnection connection(settings);
    ChannelWriter writer(connection, open_channels(connection));
    DirectInput input(keys::Platform::Mac);
    input.attach(std::make_shared<SessionWake>());
    input.displays({0, 1});
    require(input.pause(1, true));
    require(input.drain(writer).changed_pauses.to_ulong() == 2);
    input.detach();
    input.attach(std::make_shared<SessionWake>());
    require(input.drain(writer).changed_pauses.none());
    input.displays({0, 1});
    auto resumed = input.drain(writer);
    require(resumed.changed_pauses.to_ulong() == 2 && resumed.paused.to_ulong() == 2);
    require(input.drain(writer).changed_pauses.none());
    input.displays({0});
    auto removed = input.drain(writer);
    require(removed.changed_pauses.none() && removed.paused.none());
    input.displays({0, 1});
    require(input.drain(writer).paused.none());
    require(input.pause(1, true));
    require(input.drain(writer).paused.test(1));
    input.detach();
    require(input.pause(1, false));
    input.attach(std::make_shared<SessionWake>());
    input.displays({0, 1});
    require(input.drain(writer).changed_pauses.none());
    input.detach();
}
void validation() {
    pb::CursorShape shape;
    shape.set_width(9);
    shape.set_height(2);
    shape.set_scale_percent(100);
    shape.set_argb(std::string(72, 'x'));
    require(valid_shape(shape));
    shape.set_inversion_mask("xxx");
    require(!valid_shape(shape));
    shape.set_inversion_mask("xxxx");
    require(valid_shape(shape));
    shape.set_width(UINT32_MAX);
    shape.set_height(UINT32_MAX);
    require(!valid_shape(shape));
    pb::HostLogTail tail;
    for (auto name : {"", "..", ".", "../foo", "a\\b", "A:test", "/x"}) {
        tail.set_name(name);
        require(!valid_log(tail));
    }
    tail.set_name("log\0.txt", 8);
    require(!valid_log(tail));
    tail.set_name("desktop.log");
    tail.set_text("text");
    require(!valid_log(tail));
    tail.set_size(99999);
    require(valid_log(tail));
    LogRequest request;
    require(!request.accept(tail));
    request.begin();
    require(!request.accept(tail));
    tail.set_name("arc-host.log.2026-10-24");
    require(request.accept(tail) && !request.accept(tail));
    tail.set_name("arc-agent.log");
    require(request.accept(tail) && !request.accept(tail));
    request.begin();
    require(request.accept(tail));
    tail.set_text(std::string(65537, 'x'));
    require(!valid_log(tail));
}
} // namespace
int main() try {
    require(end_reason("ended") == ARC_ENDED_BY_HOST && end_reason("busy") == ARC_HOST_BUSY &&
            end_reason("replaced") == ARC_REPLACED && end_reason("shutdown") == ARC_HOST_SHUTDOWN &&
            end_reason("connection_lost") == ARC_CONNECTION_LOST &&
            end_reason("client_outdated") == ARC_CLIENT_OUTDATED &&
            end_reason("host_outdated") == ARC_HOST_OUTDATED &&
            end_reason("access_removed") == ARC_ACCESS_REMOVED &&
            end_reason("idle_timeout") == ARC_SESSION_IDLE_TIMEOUT &&
            end_reason("time_limit") == ARC_SESSION_TIME_LIMIT && end_reason("error") == ARC_SESSION_FAILED);
    authentication();
    displays();
    clocks();
    participants();
    pause_transitions();
    validation();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
