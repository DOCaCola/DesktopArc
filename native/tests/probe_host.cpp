// SPDX-License-Identifier: MPL-2.0
// Disposable direct and brokered peer for the native command line client.
#include "audio.hpp"
#include "channels.hpp"
#include "ice.hpp"
#include "socket.hpp"
#include "signals.hpp"
#include "signin.hpp"
#include "video_source.hpp"
#include "reports.hpp"
#include "temp.hpp"
#include "sharing_peer.hpp"
#include "test_signer.hpp"
#include "link.hpp"
#include "broker_ice.hpp"
#include <boost/asio/io_context.hpp>
#include <algorithm>
#include <csignal>
#include <iostream>
#include <thread>
#include <type_traits>

namespace {
using namespace std::chrono_literals;
using namespace arc;
using namespace arc::direct;
using namespace arc::identity;
namespace pb = desktoparc::v1;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("probe host rejected session");
}
struct BrokerPeer {
    broker::Link &connection;
    std::string id;
    void send(std::string_view text) {
        connection.send(
            {{"type", "signal"}, {"session_id", id}, {"signal", wire::parse(wire::Link::Direct, text)}});
    }
    std::string receive() {
        auto body = connection.receive();
        check(body.at("type") == "signal" && body.at("session_id") == id);
        return body.at("signal").dump();
    }
};
void finish(auto &link, std::string_view expected) {
    auto signal = wire::parse(wire::Link::Direct, link.receive());
    std::cerr << "host received " << signal.at("reason") << std::endl;
    check(signal.at("type") == "bye" && signal.at("reason") == expected);
}
void check_microphone(rtc::PeerConnection &connection, const std::shared_ptr<rtc::Track> &sound,
                      auto &process, auto &send, auto &tick) {
    auto expect_mic = [&](bool on) {
        auto cmd = process();
        check(cmd.has_microphone() && cmd.microphone().on() == on);
    };
    expect_mic(true);
    expect_mic(false);
    expect_mic(true);
    pb::ControlMessage refusal;
    refusal.mutable_error()->set_code(pb::ERROR_CODE_DEVICE_UNAVAILABLE);
    refusal.mutable_error()->set_message("No cable");
    send(refusal);
    expect_mic(false);
    expect_mic(true);

    auto remote = connection.remoteDescription().value();
    uint32_t microphone_source = 0;
    for (int i = 0; i < remote.mediaCount(); ++i) {
        auto section = remote.media(i);
        auto media = std::get_if<rtc::Description::Media *>(&section);
        if (!media || (*media)->mid() != "sound")
            continue;
        check((*media)->direction() == rtc::Description::Direction::SendRecv);
        auto sources = (*media)->getSSRCs();
        check(sources.size() == 1);
        microphone_source = sources.front();
    }
    check(microphone_source && microphone_source != 200 && microphone_source != 100 &&
          microphone_source != 300);
    audio::Decoder decoder(audio::Layout::mono());
    std::optional<uint32_t> previous;
    bool audible = false;
    for (int i = 0; i < 4; ++i) {
        std::optional<rtc::message_variant> message;
        while (!(message = sound->receive()))
            tick();
        auto packet = rtp::Packet::parse(std::get<rtc::binary>(*message));
        check(packet && packet->pt == 111 && packet->ssrc == microphone_source);
        check(!previous || packet->timestamp - *previous == audio::frame_samples);
        previous = packet->timestamp;
        auto samples = decoder.decode(
            {reinterpret_cast<const uint8_t *>(packet->payload.data()), packet->payload.size()});
        check(samples.size() == audio::frame_samples);
        audible |= std::ranges::any_of(samples, [](float sample) { return sample > 0.01f; });
    }
    check(audible);
}
template <typename Link>
void exchange(Link &link, const ice::Options &settings, const Device &host, const Device &client,
              host::Access &access, std::string_view mode, const std::filesystem::path &fixtures,
              unsigned generation, bool interrupt) {
    const bool interactive = mode == "interactive";
    const bool account_login = mode == "auth-account";
    const bool attended = mode == "auth-approval";
    const bool prompted = account_login || attended || mode == "auth-pair";
    const bool sharing = mode == "sharing";
    const bool failure = mode.starts_with("display-");
    const bool multiple = failure && mode != "display-only" && mode != "display-late";
    const bool restart = mode.starts_with("agent-");
    const bool live = mode.starts_with("live-");
    const bool sparse = mode == "live-sparse";
    const bool controller = interactive || sharing || failure || restart || live;
    const bool reconnect = interrupt || generation;
    const bool headless = mode.starts_with("virtual-");
    const bool closing = mode.starts_with("stop-") || headless;
    const bool video = closing || prompted || mode == "status" || controller || reconnect || mode == "h264" ||
                       mode == "hevc" || mode == "av1" || mode == "bad-offer" || mode == "bad-codec" ||
                       mode == "no-monitor";
    auto peer = Peer::accept(link.receive(), Role::Client, client.public_key().fingerprint());
    auto offer = peer.verify(Kind::Offer, link.receive());
    const bool relay = settings.policy == ice::Policy::RelayOnly;
    auto configuration = settings.configuration();
    const bool check_receiver = failure || sparse || mode == "live-reoffer";
    if (check_receiver)
        configuration.pacedWritable = [] {}; // Send reference replies through the host's paced writer.
    rtc::PeerConnection connection(configuration);
    auto feedback = std::make_shared<rtp::FeedbackInbox>();
    const bool survivor = mode == "display-first" || mode == "display-duplicate";
    if (check_receiver) {
        std::vector<rtp::FeedbackInbox::Route> routes{{100, survivor ? 1000u : 999u}};
        if (sparse)
            routes.push_back({102, 1001});
        feedback = std::make_shared<rtp::FeedbackInbox>(std::move(routes), [] {});
    }
    if (interrupt || interactive || check_receiver || mode.starts_with("live-codec"))
        connection.setMediaHandler(feedback);
    auto control = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto input = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto pointer = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto pen = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto gamepad = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto clip = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto file = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto cursor = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto position = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto presence = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    connection.onDataChannel(
        [control, input, pointer, pen, gamepad, clip, file, cursor, position, presence](auto c) {
            if (c->label() == "cursor")
                std::atomic_store(cursor.get(), c);
            if (c->label() == "cursor-pos")
                std::atomic_store(position.get(), c);
            if (c->label() == "presence")
                std::atomic_store(presence.get(), c);
            if (c->label() == "clipboard")
                std::atomic_store(clip.get(), c);
            if (c->label() == "files")
                std::atomic_store(file.get(), c);
            if (c->label() == "gamepad")
                std::atomic_store(gamepad.get(), c);
            if (c->label() == "pen")
                std::atomic_store(pen.get(), c);
            if (c->label() == "input")
                std::atomic_store(input.get(), c);
            if (c->label() == "pointer")
                std::atomic_store(pointer.get(), c);
            if (c->label() == "control")
                std::atomic_store(control.get(), c);
        });
    auto deadline = Clock::now() + 10s;
    auto tick = [&] {
        check(Clock::now() < deadline);
        std::this_thread::sleep_for(2ms);
    };
    connection.setRemoteDescription(rtc::Description(offer, rtc::Description::Type::Offer));
    connection.setLocalDescription(rtc::Description::Type::Answer);
    auto answer = connection.localDescription().value();
    answer.extractCandidates();
    auto response = sign(host, Role::Host, Kind::Answer, std::string(answer));
    if (mode != "early")
        link.send(response);
    ice::LocalCandidates candidates;
    unsigned published = 0, finished = 0;
    auto publish = [&](std::optional<std::string> line) {
        if (line) {
            rtc::Candidate candidate(*line);
            check(candidate.resolve() && candidate.address() == settings.bind);
            if (relay)
                check(candidate.type() == rtc::Candidate::Type::Relayed);
            else if (settings.policy == ice::Policy::DirectOnly)
                check(candidate.type() == rtc::Candidate::Type::Host &&
                      candidate.port() >= ice::host_ports.first && candidate.port() <= ice::host_ports.last);
            ++published;
        } else
            ++finished;
        link.send(
            wire::Json{{"type", "candidate"}, {"candidate", line ? wire::Json(*line) : wire::Json(nullptr)}}
                .dump());
    };
    while (!candidates.poll(connection, publish))
        tick();
    check(candidates.poll(connection, publish) && published >= 1 &&
          (settings.policy == ice::Policy::Automatic || published == 1) && finished == 1);
    if (mode == "early")
        link.send(response);
    if (!generation && !account_login && !attended)
        access.pair(client.public_key().fingerprint(), {{"Test", sharing      ? pb::ROLE_OWNER
                                                                 : controller ? pb::ROLE_CONTROLLER
                                                                              : pb::ROLE_VIEWER},
                                                        "probe",
                                                        1234});
    pb::Hello hello;
    hello.set_platform(pb::PLATFORM_WINDOWS);
    hello.set_device_name("Test Host");
    hello.set_gamepad_input(interactive);
    hello.set_console_sign_in(interactive);
    hello.set_touch_input(true);
    hello.set_pen_input(true);
    hello.set_host_chooses_codec(true);
    hello.set_instance_id(generation && mode == "restarted" ? 789 : 456);
    if (account_login)
        hello.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT);
    if (attended)
        hello.add_sign_in_methods(pb::SIGN_IN_METHOD_ATTENDED_APPROVAL);
    if (!attended)
        hello.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    host::Session session(access, hello, {"00:1a:2b:3c:4d:ef"}, host.public_key().fingerprint(),
                          client.public_key(), std::nullopt);
    std::shared_ptr<rtc::DataChannel> channel;
    while (!(channel = std::atomic_load(control.get())))
        tick();
    auto send = [&](const pb::ControlMessage &message) {
        channel->sendBuffer(message.SerializeAsString());
        if (message.has_display_status()) {
            pb::ControlMessage start;
            start.mutable_video_start()->set_stream_id(message.display_status().stream_id());
            channel->sendBuffer(start.SerializeAsString());
        }
    };
    bool swift_profile = false, synchronized = false;
    unsigned prompts = 0;
    auto process = [&] {
        for (;;) {
            pb::ControlMessage dispatched;
            std::optional<rtc::message_variant> message;
            while (!(message = channel->receive()))
                tick();
            auto &data = std::get<rtc::binary>(*message);
            pb::ControlMessage command;
            check(command.ParseFromArray(data.data(), static_cast<int>(data.size())));
            if (command.has_hello()) {
                auto &client_hello = command.hello();
                if (interactive)
                    check(client_hello.platform() == pb::PLATFORM_MACOS);
                swift_profile = client_hello.preferred_codec() == pb::CODEC_HEVC;
                if (swift_profile) {
                    check(client_hello.audio_channels() == 6 && client_hello.screens_size() == 1);
                    auto &screen = client_hello.screens(0);
                    check(screen.width_px() == 2560 && screen.height_px() == 1600 && screen.x() == -2560 &&
                          screen.scale_percent() == 200 && screen.refresh_mhz() == 90000 &&
                          screen.fullscreen_height_px() == 1560 && screen.hdr_headroom_percent() == 400);
                    check(client_hello.codecs_size() == 4 &&
                          client_hello.codecs(0).codec() == pb::CODEC_HEVC &&
                          client_hello.codecs(0).chroma() == pb::CHROMA_FORMAT_444 &&
                          client_hello.codecs(0).bit_depth() == 10 &&
                          client_hello.codecs(1).codec() == pb::CODEC_AV1 &&
                          client_hello.codecs(2).codec() == pb::CODEC_HEVC &&
                          client_hello.codecs(3).codec() == pb::CODEC_H264);
                    for (int i = 1; i < 4; ++i)
                        check(client_hello.codecs(i).chroma() == pb::CHROMA_FORMAT_420 &&
                              client_hello.codecs(i).bit_depth() == 8);
                } else {
                    check(client_hello.codecs_size() == (video ? 3 : 0));
                }
            }
            if (command.has_sign_in())
                check(command.sign_in().has_resume_token() == bool(generation));
            bool probe = command.has_clock_probe();
            synchronized |= probe;
            for (auto &action : session.handle(std::move(command), {Clock::now(), 1234}))
                if (auto outbound = std::get_if<pb::ControlMessage>(&action))
                    send(*outbound);
                else if (auto request = std::get_if<host::Dispatch>(&action))
                    dispatched = std::move(request->message);
                else if (std::holds_alternative<host::LogsRead>(action))
                    dispatched.mutable_log_request();
                else if (auto prompt = std::get_if<host::Approval>(&action)) {
                    check(attended && prompt->requester == "Guest" && prompt->control);
                    auto result = ++prompts == 1
                                      ? session.answer(host::Deny::Declined, {Clock::now(), 1234})
                                      : session.answer(host::Allow{"Test", false}, {Clock::now(), 1234});
                    for (auto &reply : result)
                        if (auto message = std::get_if<pb::ControlMessage>(&reply))
                            send(*message);
                }
            if (!probe)
                return dispatched;
        }
    };
    auto disconnected = [&] {
        const bool error = mode == "expired" || mode == "restarted" || mode == "bad-offer" ||
                           mode == "bad-codec" || mode == "no-monitor" || mode == "display-only" ||
                           mode == "display-both" || mode == "display-refused" || mode == "display-unnamed";
        finish(link, error ? "error" : "ended");
    };
    process();
    check(session.stage() == host::Stage::SignIn);
    if (mode == "stop-login") {
        if constexpr (std::is_same_v<Link, BrokerPeer>)
            finish(link, "ended");
        else {
            try {
                link.receive();
                throw std::runtime_error("expected immediate setup cancellation");
            } catch (const boost::system::system_error &) {
                std::cerr << "setup socket closed" << std::endl;
            }
        }
        return;
    }
    if (relay) {
        rtc::Candidate local, remote;
        check(connection.getSelectedCandidatePair(&local, &remote) &&
              local.type() == rtc::Candidate::Type::Relayed &&
              remote.type() == rtc::Candidate::Type::Relayed);
    }
    if (generation && mode == "restarted") {
        disconnected();
        check(!channel->receive());
        return;
    }
    if (mode == "paired" || video) {
        if (!generation && (account_login || attended)) {
            process();
            check(session.stage() == host::Stage::SignIn &&
                  !access.paired(client.public_key().fingerprint()));
        }
        process();
        if (account_login)
            check(access.paired(client.public_key().fingerprint()));
        if (attended)
            check(prompts == 2 && !access.paired(client.public_key().fingerprint()));
        if (generation && mode == "expired") {
            check(session.stage() != host::Stage::Active);
            disconnected();
            return;
        }
        check(session.stage() == host::Stage::Active && session.controls() == controller);
    }
    std::shared_ptr<rtc::Track> track, sound;
    bool limited = false;
    pb::HostMonitor monitor;
    monitor.set_index(7);
    monitor.set_friendly_name("Fixture panel");
    monitor.set_width_px(320);
    monitor.set_height_px(192);
    monitor.set_refresh_mhz(60000);
    monitor.set_scale_percent(125);
    monitor.set_x(-320);
    monitor.set_primary(true);
    auto second = monitor;
    second.set_index(12);
    second.set_primary(false);
    second.set_x(0);
    second.set_friendly_name("Second panel");
    pb::ControlMessage locks;
    locks.mutable_lock_keys()->set_caps_lock(true);
    locks.mutable_lock_keys()->set_scroll_lock(true);
    auto third = second;
    third.set_index(16);
    auto notice = [&](pb::ErrorCode code, const char *why, std::initializer_list<uint32_t> ids = {}) {
        pb::ControlMessage report;
        report.mutable_error()->set_code(code);
        report.mutable_error()->set_message(why);
        for (auto id : ids)
            report.mutable_error()->add_displays(id);
        send(report);
    };
    pb::ControlMessage available;
    if (video) {
        auto settings = process();
        check(settings.has_stream_settings());
        auto &values = settings.stream_settings();
        if (interactive) {
            check(values.bandwidth_mode() == pb::BANDWIDTH_MODE_FIXED && values.bandwidth_kbps() == 12000 &&
                  values.quality() == pb::QUALITY_PREFERENCE_SHARPNESS && values.frame_rate_limit() == 60 &&
                  values.audio_endpoint_id() == "speaker-1" && values.high_audio_quality());
        } else if (values.bandwidth_mode() == pb::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT) {
            check(values.bandwidth_kbps() == 20000 && values.quality() == pb::QUALITY_PREFERENCE_SMOOTHNESS &&
                  values.frame_rate_limit() == 90 && values.audio_endpoint_id() == "speaker-1" &&
                  values.high_audio_quality());
            limited = true;
        } else {
            check(values.bandwidth_mode() == pb::BANDWIDTH_MODE_AUTOMATIC);
        }
        check(limited == swift_profile);
        if (interactive || reconnect)
            check(settings.stream_settings().audio_enabled());
        // Stream settings can arrive before the service has an inventory.
        if (mode == "agent-offer-offline")
            notice(pb::ERROR_CODE_AGENT_UNAVAILABLE, "No agent");
        if (mode == "agent-offer-monitors")
            notice(pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "No monitors");
        if (mode == "agent-offer-encoder")
            notice(pb::ERROR_CODE_ENCODER_FAILED, "No encoder");
        auto capabilities = available.mutable_display_offer();
        capabilities->add_modes(headless || mode == "no-monitor" ? pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY
                                                     : pb::DISPLAY_MODE_HOST_DISPLAYS);
        if (mode == "agent-empty") {
            capabilities->set_virtual_display_absence(pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF);
            send(available);
        }
        if (!headless)
            *capabilities->add_monitors() = monitor;
        if (interactive || failure || sparse || mode == "live-select")
            *capabilities->add_monitors() = second;
        if (sparse)
            *capabilities->add_monitors() = third;
        if (account_login || headless) {
            if (account_login)
                capabilities->add_modes(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
            capabilities->set_max_virtual_displays(1);
            capabilities->set_max_virtual_width(4096);
            capabilities->set_max_virtual_height(2160);
            capabilities->set_default_scale_percent(125);
            capabilities->set_keeps_virtual_displays(true);
        } else
            capabilities->set_virtual_display_absence(pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF);
        send(available);
        pb::ControlMessage endpoints;
        auto audio = endpoints.mutable_audio_endpoints();
        auto output = audio->add_endpoints();
        output->set_id("speaker-1");
        output->set_name("Speakers");
        output->set_is_default(true);
        audio->mutable_microphone_cable()->set_render_name("Cable in");
        audio->mutable_microphone_cable()->set_capture_name("Cable out");
        send(endpoints);
        send(locks);
        pb::ControlMessage hint;
        hint.mutable_capture_hint()->set_capture(true);
        hint.mutable_capture_hint()->set_cursor_confined(true);
        hint.mutable_capture_hint()->set_fullscreen_window(true);
        send(hint);
    }
    if (video && mode != "no-monitor") {
        auto request = process();
        auto virtual_request = [](const pb::DisplayRequest &value, bool fit, bool resized) {
            check(value.mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY &&
                  value.sizing() == pb::VIRTUAL_DISPLAY_SIZING_FIXED && value.fit_running_modes() == fit &&
                  value.keep_after_disconnect() && value.virtual_displays_size() == 1 &&
                  value.anticipated_sizes_size() == 1);
            auto &display = value.virtual_displays(0);
            check(display.width_px() == (resized ? 333u : 320u) && display.height_px() == 192 &&
                  display.refresh_mhz() == 60000 && display.scale_percent() == 125 && !display.x() &&
                  !display.y());
            auto &size = value.anticipated_sizes(0);
            check(size.width_px() == 1920 && size.height_px() == 1080 && size.refresh_mhz() == 120000 &&
                  size.scale_percent() == 150);
        };
        check(request.has_display_request() && session.controls() == controller);
        const auto &indexes = request.display_request().host_monitor_indexes();
        if (sparse)
            check(indexes.size() == 3 && indexes[0] == 7 && indexes[1] == 12 && indexes[2] == 16);
        else if (mode == "agent-empty")
            check(indexes.size() == 1 && indexes[0] == 7);
        else if (multiple)
            check(indexes.size() == 2 && indexes[0] == 7 && indexes[1] == 12);
        else
            check(indexes.empty());
        if (mode == "agent-reoffer") {
            notice(pb::ERROR_CODE_AGENT_UNAVAILABLE, "No agent");
            send(available);
            check(process().has_display_request());
        }
        if (sparse)
            notice(pb::ERROR_CODE_ENCODER_FAILED, "Encoder failed", {1});
        if (failure && mode != "display-late") {
            if (mode == "display-refused")
                notice(pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "Request refused", {0, 1});
            else if (mode == "display-unnamed")
                notice(pb::ERROR_CODE_ENCODER_FAILED, "Encoder failed");
            else {
                notice(pb::ERROR_CODE_ENCODER_FAILED, "Encoder failed", {mode == "display-last" ? 1u : 0u});
                if (mode == "display-both")
                    notice(pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "Monitor removed", {1});
                if (mode == "display-duplicate")
                    notice(pb::ERROR_CODE_ENCODER_FAILED, "Encoder failed", {0});
            }
            if (mode == "display-only" || mode == "display-both" || mode == "display-refused" ||
                mode == "display-unnamed") {
                disconnected();
                return;
            }
        }
        if (headless)
            check(request.display_request().mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY &&
                  request.display_request().virtual_displays_size() == 1);
        else if (account_login)
            virtual_request(request.display_request(), false, generation != 0);
        else
            check(request.display_request().mode() == pb::DISPLAY_MODE_HOST_DISPLAYS);
        const std::string mid = "screen";
        pb::ControlMessage status;
        auto layout = status.mutable_display_status();
        layout->set_mode(request.display_request().mode());
        auto display = layout->add_displays();
        display->set_is_virtual(account_login || headless);
        monitor.set_is_virtual(account_login || headless);
        *layout->add_monitors() = monitor;
        if (interactive || failure || sparse || mode == "live-select")
            *layout->add_monitors() = second;
        if (sparse)
            *layout->add_monitors() = third;
        layout->set_notice(limited ? "Limited layout" : "Fixture layout");
        display->set_monitor_index(survivor ? second.index() : monitor.index());
        // When the first monitor fails the second keeps its original display ID.
        display->set_display(survivor ? 1 : 0);
        display->set_encoder_name("Fixture encoder");
        display->set_refresh_mhz(60000);
        display->set_chroma(pb::CHROMA_FORMAT_420);
        display->set_bit_depth(8);
        display->set_mid(mid);
        display->set_width_px(320);
        display->set_height_px(192);
        display->set_codec(mode == "hevc" || mode == "bad-codec" ? pb::CODEC_HEVC
                           : mode == "av1"                       ? pb::CODEC_AV1
                                                                 : pb::CODEC_H264);
        if (sparse) {
            auto other = layout->add_displays();
            *other = *display;
            other->set_display(2);
            other->set_monitor_index(16);
            other->set_mid("third");
        }
        if (mode != "hevc" && mode != "bad-codec")
            send(status);
        if (account_login && !generation) {
            virtual_request(process().display_request(), true, true);
            send(status);
        }
        rtc::Description::Video desc(mid, rtc::Description::Direction::SendOnly);
        auto codec = rtp::VideoCodec::H264;
        if (mode == "hevc") {
            codec = rtp::VideoCodec::HEVC;
            desc.addH265Codec(96);
        } else if (mode == "av1") {
            codec = rtp::VideoCodec::AV1;
            desc.addAV1Codec(96);
        } else
            desc.addH264Codec(96);
        desc.addSSRC(100, mid, mid, mid);
        desc.addRtxCodec(120, 96, 90000);
        desc.addRtxSSRC(100, 300, mid);
        desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        desc.rtpMap(96)->addFeedback("transport-cc");
        track = connection.addTrack(desc);
        std::shared_ptr<rtc::Track> extra;
        if (sparse) {
            rtc::Description::Video added("third", rtc::Description::Direction::SendOnly);
            added.addH264Codec(96);
            added.addSSRC(102, "third", "third", "third");
            added.addRtxCodec(120, 96, 90000);
            added.addRtxSSRC(102, 302, "third");
            extra = connection.addTrack(added);
        }
        if (interactive || swift_profile || mode.starts_with("live-codec")) {
            rtc::Description::Audio audio("sound", rtc::Description::Direction::SendRecv);
            audio.addOpusCodec(111);
            audio.addSSRC(200, "sound", "sound", "sound");
            sound = connection.addTrack(audio);
            sound->setMediaHandler(std::make_shared<rtc::OpusRtpPacketizer>(
                std::make_shared<rtc::RtpPacketizationConfig>(200, "sound", 111, 48000)));
        }
        connection.setLocalDescription(rtc::Description::Type::Offer);
        link.send(sign(mode == "bad-offer" ? client : host, Role::Host, Kind::Offer,
                       std::string(connection.localDescription().value())));
        if (mode != "bad-offer") {
            auto answer = peer.verify(Kind::Answer, link.receive());
            connection.setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
            if (mode == "bad-codec")
                send(status);
            else {
                while (!track->isOpen())
                    tick();
                rtp::Pacer pacer;
                rtp::VideoSource source(pacer, {100, 96, rtp::VideoRoute::Repair{300, 120}}, codec, mid);
                auto frame = test::read(
                    fixtures /
                    ("frame." +
                     std::string(controller || reconnect || prompted || closing || mode == "status" ? "h264" : mode)));
                auto bytes = std::as_bytes(std::span(frame));
                auto transmit = [&](uint32_t time) {
                    source.enqueue(rtc::binary(bytes.begin(), bytes.end()), time, true);
                    while (!pacer.empty()) {
                        std::this_thread::sleep_until(pacer.due());
                        track->send(pacer.take(Clock::now()).value().second);
                    }
                };
                auto packet = [&](const auto &inbox) {
                    std::shared_ptr<rtc::DataChannel> stream;
                    while (!(stream = std::atomic_load(inbox.get())))
                        tick();
                    std::optional<rtc::message_variant> message;
                    while (!(message = stream->receive()))
                        tick();
                    return std::get<rtc::binary>(std::move(*message));
                };
                auto receive = [&](const auto &inbox) {
                    auto data = packet(inbox);
                    return Input::decode({reinterpret_cast<const uint8_t *>(data.data()), data.size()});
                };
                auto statistics = [&] {
                    pb::ControlMessage statistics;
                    auto sample = statistics.mutable_statistics();
                    sample->set_display(display->display());
                    sample->set_encoder_name("Fixture");
                    sample->set_frame_rate(60);
                    sample->set_actual_kbps(18000);
                    sample->set_round_trip_us(35000);
                    sample->set_loss_fraction(.125f);
                    send(statistics);
                };
                if (mode == "agent-start") {
                    notice(pb::ERROR_CODE_AGENT_UNAVAILABLE, "Restarting agent");
                    // Wait for the client to acknowledge the notice by pausing
                    // the track, then resume on the original negotiation.
                    auto pause = process();
                    check(pause.has_video_pause() && pause.video_pause().paused());
                    send(status);
                    auto resume = process();
                    check(resume.has_video_pause() && !resume.video_pause().paused());
                }
                auto expect_keyframe_request = [&](uint32_t ssrc, uint32_t number) {
                    const auto receiver = 999 + number;
                    bool requested = false, answered = false;
                    rtp::Reports reports(ssrc);
                    while (!requested || !answered) {
                        for (auto &item : feedback->take()) {
                            const auto &packet = item.packet;
                            if (rtp::rtcp_kind(packet) == 0x81ce && rtp::get32(packet, 8) == ssrc) {
                                if (rtp::get32(packet, 4) != receiver)
                                    throw std::runtime_error("keyframe request uses the wrong receiver SSRC");
                                requested = true;
                            }
                            if (unsigned(packet[1]) == 207 && rtp::get32(packet, 4) == receiver &&
                                reports.handle_feedback(packet, item.arrival)) {
                                auto &out = ssrc == 100 ? track : extra;
                                check(reports.flush(*out, Clock::now()));
                                answered = true;
                            }
                        }
                        tick();
                    }
                };
                transmit(9000 * (generation + 1));
                if (restart) {
                    if (mode == "agent-running" || mode == "agent-wake" || mode == "agent-wake-encoder") {
                        check(receive(input).kind == Input::KeyDown);
                        check(receive(input).kind == Input::ButtonDown);
                        notice(pb::ERROR_CODE_AGENT_UNAVAILABLE, "Restarting agent");
                        check(receive(input).kind == Input::ReleaseAll);
                        if (mode != "agent-running") {
                            if (mode == "agent-wake")
                                notice(pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "No monitors");
                            else
                                notice(pb::ERROR_CODE_ENCODER_FAILED, "No encoder", {0});
                            check(receive(input).kind == Input::KeyDown);
                            check(receive(input).kind == Input::KeyUp);
                            auto text = receive(input);
                            check(text.kind == Input::Text && text.value == 0x754c);
                        }
                        // Same MID and codec. The replacement console has a
                        // different native resolution and sends a fresh IDR.
                        display->set_width_px(640);
                        display->set_height_px(384);
                        layout->mutable_monitors(0)->set_width_px(640);
                        layout->mutable_monitors(0)->set_height_px(384);
                        send(status);
                        frame = test::read(fixtures / "frame-640x384.h264");
                        bytes = std::as_bytes(std::span(frame));
                        transmit(18000);
                    }
                    check(receive(input).kind == Input::KeyDown);
                    check(receive(input).kind == Input::KeyUp);
                    send(locks);
                }
                if (live) {
                    check(receive(input).kind == Input::KeyDown);
                    auto send_track = [&](auto &out, uint32_t ssrc, auto format, const std::string &name,
                                          const std::string &picture) {
                        while (!out->isOpen())
                            tick();
                        rtp::VideoSource next(pacer, {ssrc, 96, rtp::VideoRoute::Repair{302, 120}}, format, name);
                        auto data = std::as_bytes(std::span(picture));
                        next.enqueue(rtc::binary(data.begin(), data.end()), 18000, true);
                        while (!pacer.empty()) {
                            std::this_thread::sleep_until(pacer.due());
                            out->send(pacer.take(Clock::now()).value().second);
                        }
                    };
                    if (mode == "live-reoffer") {
                        notice(pb::ERROR_CODE_ENCODER_FAILED, "Encoder failed", {0});
                        second.set_x(-320);
                        second.set_primary(true);
                        *available.mutable_display_offer()->mutable_monitors(0) = second;
                        send(available);
                        auto selection = process();
                        const auto &ids = selection.display_request().host_monitor_indexes();
                        check(ids.size() == 1 && ids[0] == second.index());
                        *layout->mutable_monitors(0) = second;
                        display->set_monitor_index(second.index());
                        send(status);
                        // A keyframe sent before the status reached the client
                        // could be discarded while the track was retired.
                        expect_keyframe_request(100, 0);
                        transmit(18000);
                        auto point = receive(pointer);
                        check(point.display == 0 && point.x == 70 && point.y == 80);
                    } else if (mode == "live-select") {
                        auto selected = [&](uint32_t monitor) {
                            auto message = process();
                            const auto &ids = message.display_request().host_monitor_indexes();
                            check(ids.size() == 1 && ids[0] == monitor);
                        };
                        selected(12);
                        display->set_monitor_index(12);
                        send(status);
                        transmit(18000);
                        check(receive(input).kind == Input::ButtonDown);
                        selected(7);
                        // Slot zero in the refused request is also the number of
                        // the running track. The full status keeps monitor 12.
                        notice(pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "Selection refused", {0});
                        send(status);
                        transmit(27000);
                        check(receive(input).kind == Input::ButtonUp);
                        auto point = receive(pointer);
                        check(point.display == 0 && point.x == 70 && point.y == 80);
                    } else if (sparse) {
                        expect_keyframe_request(100, display->display());
                        rtp::VideoSource third_source(pacer, {102, 96, rtp::VideoRoute::Repair{302, 120}}, codec, "third");
                        auto send_third = [&](uint32_t time) {
                            third_source.enqueue(rtc::binary(bytes.begin(), bytes.end()), time, true);
                            while (!pacer.empty()) {
                                std::this_thread::sleep_until(pacer.due());
                                extra->send(pacer.take(Clock::now()).value().second);
                            }
                        };
                        send_third(18000);
                        expect_keyframe_request(102, 2);
                        send(locks);
                        auto point = receive(pointer);
                        check(point.display == 2 && point.x == 50 && point.y == 60);
                        for (bool paused : {true, false}) {
                            auto change = process();
                            check(change.has_video_pause() && change.video_pause().display() == 2 &&
                                  change.video_pause().paused() == paused);
                            if (paused)
                                send(locks);
                        }
                        // Display 2 survives in local slot 0. Its reference
                        // reports must still reach the same host sender.
                        layout->mutable_displays()->DeleteSubrange(0, 1);
                        send(status);
                        expect_keyframe_request(102, 2);
                        send_third(27000);
                        point = receive(pointer);
                        check(point.display == 2 && point.x == 70 && point.y == 80);
                    } else if (mode.starts_with("live-codec")) {
                        while (!sound->isOpen())
                            tick();
                        audio::Encoder encoder(2, 128);
                        uint32_t timestamp = 0;
                        auto tone = [&](float level) {
                            std::vector<float> samples(4 * audio::frame_samples * 2, level);
                            for (auto &packet : encoder.push(samples)) {
                                auto data = std::as_bytes(std::span(packet));
                                sound->sendFrame(rtc::binary(data.begin(), data.end()), rtc::FrameInfo(timestamp));
                                timestamp += audio::frame_samples;
                            }
                        };
                        tone(0.25f);
                        check(receive(input).kind == Input::ButtonDown);
                        // Transport sequence numbers belong to the connection.
                        // Verify feedback past 1,000 packets and again on AV1.
                        auto acknowledged = [&](uint16_t sequence) {
                            for (;;) {
                                for (auto &item : feedback->take())
                                    if (rtp::rtcp_kind(item.packet) == 0x8fcd)
                                        for (const auto &sample : rtp::decode_twcc(item.packet))
                                            if (sample.sequence == sequence && sample.received_ticks)
                                                return;
                                tick();
                            }
                        };
                        uint32_t time = 9000;
                        while (pacer.feedback_log.next_sequence() < 1000) {
                            time += 450;
                            transmit(time);
                        }
                        auto first_av1 = pacer.feedback_log.next_sequence();
                        acknowledged(uint16_t(first_av1 - 1));
                        if (mode == "live-codec") {
                            notice(pb::ERROR_CODE_AGENT_UNAVAILABLE, "Restarting agent");
                            check(receive(input).kind == Input::ReleaseAll);
                        }
                        display->set_mid("av1");
                        display->set_codec(pb::CODEC_AV1);
                        auto retired = track->description();
                        retired.markRemoved();
                        track->setDescription(std::move(retired));
                        track->close();
                        send(status);
                        rtc::Description::Video added("av1", rtc::Description::Direction::SendOnly);
                        added.addAV1Codec(96);
                        added.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
                        added.rtpMap(96)->addFeedback("transport-cc");
                        added.addSSRC(102, "av1", "av1", "av1");
                        added.addRtxCodec(120, 96, 90000);
                        added.addRtxSSRC(102, 302, "av1");
                        extra = connection.addTrack(added);
                        connection.setLocalDescription(rtc::Description::Type::Offer);
                        link.send(sign(host, Role::Host, Kind::Offer, std::string(connection.localDescription().value())));
                        auto next_answer = peer.verify(Kind::Answer, link.receive());
                        connection.setRemoteDescription(rtc::Description(next_answer, rtc::Description::Type::Answer));
                        send_track(extra, 102, rtp::VideoCodec::AV1, "av1", test::read(fixtures / "frame.av1"));
                        acknowledged(first_av1);
                        tone(-0.25f);
                        check(receive(input).kind == (mode == "live-codec" ? Input::KeyDown : Input::ButtonUp));
                    } else {
                        send(status);
                        display->set_refresh_mhz(120000);
                        *layout->add_monitors() = second;
                        send(status);
                        *layout->mutable_monitors(0) = second;
                        layout->mutable_monitors()->RemoveLast();
                        display->set_monitor_index(second.index());
                        display->set_width_px(640);
                        display->set_height_px(384);
                        layout->mutable_monitors(0)->set_width_px(640);
                        layout->mutable_monitors(0)->set_height_px(384);
                        layout->set_notice("Monitor removed, showing second panel");
                        send(status);
                        frame = test::read(fixtures / "frame-640x384.h264");
                        bytes = std::as_bytes(std::span(frame));
                        transmit(18000);
                    }
                    check(receive(input).kind == Input::KeyUp);
                    check(process().has_stream_settings());
                    send(locks);
                }
                if (failure) {
                    // The client pauses the survivor only after receiving its picture.
                    auto point = receive(pointer);
                    check(point.display == display->display() && point.x == 50 && point.y == 60);
                    statistics();
                    expect_keyframe_request(100, display->display());
                    send(locks);
                    auto pause = process();
                    check(pause.has_video_pause() && pause.video_pause().paused() &&
                          pause.video_pause().display() == display->display());
                    if (mode == "display-late") {
                        check(receive(input).kind == Input::KeyDown);
                        check(receive(input).kind == Input::ButtonDown);
                        notice(pb::ERROR_CODE_ENCODER_FAILED, "Encoder failed", {0});
                        check(receive(input).kind == Input::KeyUp);
                        check(receive(input).kind == Input::ButtonUp);
                        check(receive(pen).kind == Input::PenLeave);
                        check(receive(pen).kind == Input::TouchFrame);
                        check(receive(input).kind == Input::KeyDown);
                        check(receive(input).kind == Input::KeyUp);
                        auto text = receive(input);
                        check(text.kind == Input::Text && text.value == 0x754c);
                        check(receive(input).kind == Input::ReleaseAll);
                    }
                    auto change = process();
                    check(change.has_display_request() && change.display_request().host_monitor_indexes_size() == 1 &&
                          change.display_request().host_monitor_indexes(0) == ((mode == "display-first" || mode == "display-duplicate") ? 7u : 12u));
                    send(locks);
                }
                if (interrupt) {
                    // The client asks for a keyframe from the frame callback.
                    // Break the connection only once it has seen the picture.
                    for (;;) {
                        for (auto &item : feedback->take()) {
                            if (rtp::rtcp_kind(item.packet) != 0x81ce)
                                continue;
                            session.finish(Clock::now());
                            if (mode == "stop-resume") {
                                channel->close();
                                finish(link, "connection_lost");
                            } else if constexpr (std::is_same_v<Link, BrokerPeer>)
                                channel->close();
                            if (mode == "expired")
                                access.purge(Clock::now() + 61s);
                            return;
                        }
                        tick();
                    }
                }
                if (mode == "status") {
                    check(synchronized);
                    for (auto slot : {cursor, position, presence, pointer, input})
                        while (!std::atomic_load(slot.get()) || !std::atomic_load(slot.get())->isOpen())
                            tick();
                    pb::ControlMessage members;
                    auto list = members.mutable_participants();
                    list->set_your_id(2);
                    for (unsigned id = 1; id <= 4; ++id) {
                        auto person = list->add_participants();
                        person->set_id(id);
                        person->set_name("Guest " + std::to_string(id));
                        person->set_device_name("Screen");
                        person->set_role(id == 1 ? pb::ROLE_OWNER : pb::ROLE_VIEWER);
                        person->set_owns_input(id == 1);
                    }
                    send(members);
                    auto shared = std::atomic_load(presence.get());
                    auto read_pointer = [&] {
                        std::optional<rtc::message_variant> message;
                        while (!(message = shared->receive()))
                            tick();
                        auto &bytes = std::get<rtc::binary>(*message);
                        pb::PresencePointer point;
                        check(point.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())));
                        return point;
                    };
                    auto point = read_pointer();
                    check(point.visible() && point.display() == 0 && point.x() == 37 && point.y() == 65535);
                    statistics();
                    pb::ControlMessage warning;
                    auto end = warning.mutable_session_end_warning();
                    end->set_reason(pb::SESSION_END_REASON_IDLE_TIMEOUT);
                    end->set_seconds_left(30);
                    send(warning);
                    end->set_reason(pb::SESSION_END_REASON_TIME_LIMIT);
                    end->set_withdrawn(true);
                    send(warning);
                    pb::ControlMessage unsolicited;
                    unsolicited.mutable_host_log()->set_name("unsolicited");
                    send(unsolicited);
                    pb::ParticipantPointer partner;
                    partner.set_x(37);
                    partner.set_y(100);
                    partner.set_visible(true);
                    for (unsigned id : {2, 9, 3}) {
                        partner.set_participant(id);
                        shared->sendBuffer(partner.SerializeAsString());
                    }
                    pb::CursorPosition pos;
                    pos.set_x(555);
                    pos.set_visible(true);
                    pos.set_suppressed(true);
                    std::atomic_load(position.get())->sendBuffer(pos.SerializeAsString());
                    pb::CursorMessage image;
                    auto shape = image.mutable_shape();
                    shape->set_hash(42);
                    shape->set_width(1);
                    shape->set_height(1);
                    shape->set_scale_percent(125);
                    shape->set_argb("abcd");
                    shape->set_inversion_mask("x");
                    std::atomic_load(cursor.get())->sendBuffer(image.SerializeAsString());
                    image.set_shape_hash(42);
                    std::atomic_load(cursor.get())->sendBuffer(image.SerializeAsString());
                    check(!read_pointer().visible());
                    check(!std::atomic_load(input.get())->receive() &&
                          !std::atomic_load(pointer.get())->receive());
                    send(locks);
                }
                if (sharing) {
                    while (!std::atomic_load(clip.get()) || !std::atomic_load(file.get()))
                        tick();
                    test::sharing_peer(*std::atomic_load(clip.get()), *std::atomic_load(file.get()), tick);
                    send(locks);
                    check(process().has_log_request());
                    pb::ControlMessage logs;
                    auto tail = logs.mutable_host_log();
                    tail->set_name("../bad.log");
                    tail->set_size(100);
                    tail->set_text("tail");
                    send(logs);
                    tail->set_name("arc-host.log");
                    send(logs);
                    logs.mutable_error()->set_message("Log unavailable");
                    send(logs);
                    process();
                    check(!session.controls());
                }
                if (interactive) {
                    auto change = process();
                    auto &updated = change.stream_settings();
                    check(change.has_stream_settings() &&
                          updated.bandwidth_mode() == pb::BANDWIDTH_MODE_AUTOMATIC &&
                          updated.bandwidth_kbps() == 0 && updated.frame_rate_limit() == 30 &&
                          updated.quality() == pb::QUALITY_PREFERENCE_SMOOTHNESS &&
                          updated.audio_endpoint_id() == "speaker-1" && updated.high_audio_quality());
                    while (!sound->isOpen())
                        tick();
                    audio::Encoder encoder(2, 128);
                    std::vector<float> samples(4 * audio::frame_samples * 2, 0.25f);
                    uint32_t timestamp = 0;
                    for (auto &packet : encoder.push(samples)) {
                        auto data = std::as_bytes(std::span(packet));
                        sound->sendFrame(rtc::binary(data.begin(), data.end()), rtc::FrameInfo(timestamp));
                        timestamp += audio::frame_samples;
                    }
                    check(receive(input) == Input{1, 0, 4, 0, 0, 0, 0, 0, 1});
                    check(receive(input) == Input{2, 0, 4, 0, 0, 0, 0, 0, 2});
                    check(receive(pointer) == Input{3, 0, 0, 0, 123, 456, 0, 0, 1});
                    check(receive(input) == Input{4, 0, 1, 0, 123, 456, 1, 0, 3});
                    check(receive(input) == Input{5, 0, 1, 0, 123, 456, 0, 0, 4});
                    check(receive(input) == Input{7, 0, 0, 0, 0, 0, 0, 0, 5});
                    check_microphone(connection, sound, process, send, tick);
                    auto select = [&](bool both) {
                        auto request = process();
                        check(request.has_display_request());
                        auto &choice = request.display_request();
                        check(choice.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS);
                        auto &ids = choice.host_monitor_indexes();
                        check(both ? ids.size() == 2 && ids[0] == 7 && ids[1] == 12 : ids.empty());
                    };
                    select(true);
                    auto pair = status;
                    auto other = pair.mutable_display_status()->add_displays();
                    *other = *display;
                    other->set_display(1);
                    other->set_mid("second");
                    other->set_monitor_index(12);
                    send(pair);
                    rtc::Description::Video added("second", rtc::Description::Direction::SendOnly);
                    added.addH264Codec(96);
                    added.addSSRC(101, "second", "second", "second");
                    added.addRtxCodec(120, 96, 90000);
                    added.addRtxSSRC(101, 301, "second");
                    auto second_track = connection.addTrack(added);
                    connection.setLocalDescription(rtc::Description::Type::Offer);
                    link.send(sign(host, Role::Host, Kind::Offer,
                                   std::string(connection.localDescription().value())));
                    auto second_answer = peer.verify(Kind::Answer, link.receive());
                    connection.setRemoteDescription(
                        rtc::Description(second_answer, rtc::Description::Type::Answer));
                    while (!second_track->isOpen())
                        tick();
                    rtp::VideoSource other_source(pacer, {101, 96, rtp::VideoRoute::Repair{301, 120}}, codec,
                                                  "second");
                    auto other_frame = [&](uint32_t time) {
                        other_source.enqueue(rtc::binary(bytes.begin(), bytes.end()), time, true);
                        while (!pacer.empty()) {
                            std::this_thread::sleep_until(pacer.due());
                            second_track->send(pacer.take(Clock::now()).value().second);
                        }
                    };
                    other_frame(18000);
                    check(receive(pointer) == Input{3, 1, 0, 0, 50, 60, 0, 0, 2});
                    check(receive(input) == Input{4, 1, 1, 0, 50, 60, 1, 0, 6});
                    check(receive(input) == Input{5, 1, 1, 0, 50, 60, 0, 0, 7});
                    auto wait_for_picture_request = [&] {
                        for (;;) {
                            for (auto &item : feedback->take())
                                if (rtp::rtcp_kind(item.packet) == 0x81ce &&
                                    rtp::get32(item.packet, 8) == 101)
                                    return;
                            tick();
                        }
                    };
                    auto pause = process();
                    check(pause.has_video_pause() && pause.video_pause().display() == 1 &&
                          pause.video_pause().paused());
                    send(locks);
                    auto resume = process();
                    check(resume.has_video_pause() && resume.video_pause().display() == 1 &&
                          !resume.video_pause().paused());
                    // Deliberately omit the promised keyframe. The receiver
                    // must retry even when the resumed track is silent.
                    wait_for_picture_request();
                    send(locks);
                    select(false);
                    send(status);
                    // The client has seen the removal when it requests both
                    // monitors again. Send one stale picture during retirement.
                    select(true);
                    other_frame(22500);
                    transmit(27000);
                    check(receive(input) == Input{1, 0, 5, 0, 0, 0, 0, 0, 8});
                    check(receive(input) == Input{2, 0, 5, 0, 0, 0, 0, 0, 9});
                    send(pair);
                    wait_for_picture_request();
                    other_frame(36000);
                    check(receive(pointer) == Input{3, 1, 0, 0, 70, 80, 0, 0, 3});
                    transmit(45000);
                    check(receive(input) == Input{1, 0, 0xe0, 0, 0, 0, 0, 1, 10});
                    check(receive(input) == Input{1, 0, 6, 0, 0, 0, 0, 1, 11});
                    check(receive(input) == Input{2, 0, 6, 0, 0, 0, 0, 1, 12});
                    check(receive(input) == Input{2, 0, 0xe0, 0, 0, 0, 0, 0, 13});
                    check(receive(input) == Input{1, 0, 0xe1, 0, 0, 0, 0, 2, 14});
                    check(receive(input) == Input{1, 0, 4, 0, 0, 0, 0, 2, 15});
                    check(receive(input) == Input{2, 0, 4, 0, 0, 0, 0, 2, 16});
                    check(receive(input) == Input{2, 0, 0xe1, 0, 0, 0, 0, 0, 17});
                    check(receive(input) == Input{8, 0, 0, 0x754c, 0, 0, 0, 0, 18});
                    check(receive(input) == Input{8, 0, 0, 0x1f642, 0, 0, 0, 0, 19});
                    check(receive(input) == Input{6, 1, 1, -120, 0, 0, 0, 0, 20});
                    check(receive(pointer) == Input{9, 1, 1, 0, 65532, 8, 0, 0, 4});
                    check(receive(pen) == Input{10, 1, 1024, int32_t(0xfd09010e), 120, 255, 13, 0, 1});
                    check(receive(pen) == Input{11, 1, 0, 0, 0, 0, 0, 0, 2});
                    auto touch = packet(pen);
                    auto batch =
                        InputBatch::decode({reinterpret_cast<const uint8_t *>(touch.data()), touch.size()});
                    auto records = batch.records();
                    check(records.size() == 3 && records[0] == Input{12, 0, 2, 0, 20, 30, 0, 0, 3} &&
                          records[1] == Input{12, 1, 3, 0, 22, 32, 0, 0, 4} &&
                          records[2] == Input{13, 0, 0, 0, 0, 0, 0, 0, 5});
                    check(receive(pen) == Input{13, 0, 0, 0, 0, 0, 0, 0, 6});
                    auto console = process();
                    check(console.has_console_sign_in() &&
                          console.console_sign_in().user_name() == "Fixture" &&
                          console.console_sign_in().password() == "sample");
                    pb::ControlMessage result;
                    result.mutable_console_sign_in_result()->set_signed_in(true);
                    result.mutable_console_sign_in_result()->set_message("Unlocked");
                    send(result);
                    check(process().has_secure_attention());
                    check(process().focus_lock_keys().caps_lock());
                    for (auto &action : session.input(false))
                        if (auto msg = std::get_if<pb::ControlMessage>(&action))
                            send(*msg);
                    check(!session.controls());
                    auto check_pads = [&] {
                        for (auto index : {1u, 3u}) {
                            auto message = process();
                            auto &pad = message.gamepad_arrived();
                            check(message.has_gamepad_arrived() && pad.index() == index &&
                                  pad.kind() == pb::GAMEPAD_KIND_PLAYSTATION && pad.motion() &&
                                  pad.touchpad() && pad.rumble() && pad.trigger_rumble() && pad.light() &&
                                  pad.name() == (index == 1 ? "Second pad" : "Motion pad"));
                        }
                        pb::ControlMessage status;
                        auto pad_status = status.mutable_gamepad_status();
                        pad_status->set_index(3);
                        pad_status->set_attached(true);
                        pad_status->set_emulated(pb::GAMEPAD_KIND_XBOX);
                        send(status);
                        send(status);
                        std::array<unsigned, 4> count{}, newest{};
                        while (count[1] < 2 || count[3] < 2) {
                            auto bytes = packet(gamepad);
                            pb::GamepadMessage msg;
                            check(msg.ParseFromArray(bytes.data(), int(bytes.size())) && msg.has_state());
                            auto &state = msg.state();
                            auto index = state.index();
                            check(index == 1 || index == 3);
                            if (index == 1)
                                check(!state.buttons() && !state.has_motion() && state.touches_size() == 0);
                            else
                                check(state.buttons() == 129 && state.left_x() == -32768 &&
                                      state.left_y() == 32767 && state.right_x() == 45 &&
                                      state.right_y() == -32 && state.left_trigger() == 32768 &&
                                      state.right_trigger() == 65535 && state.motion().gyro_z() == 3 &&
                                      state.motion().accel_y() == 5 && state.touches_size() == 2 &&
                                      state.touches(0).y() == 500 && state.touches(1).finger() == 1 &&
                                      state.touches(1).y() == 65535);
                            if (state.sequence() > newest[index]) {
                                newest[index] = state.sequence();
                                ++count[index];
                            }
                        }
                        pb::GamepadMessage response;
                        auto rumble = response.mutable_feedback();
                        rumble->set_index(3);
                        rumble->set_sequence(77);
                        rumble->set_low_frequency(70000);
                        rumble->set_high_frequency(211);
                        rumble->set_left_trigger(19);
                        rumble->set_right_trigger(23);
                        rumble->set_light(0x5020a0);
                        auto pad_stream = std::atomic_load(gamepad.get());
                        pad_stream->sendBuffer(response.SerializeAsString());
                        pad_stream->sendBuffer(response.SerializeAsString());
                    };
                    other_frame(54000);
                    process();
                    check(session.controls());
                    check_pads();
                    check(receive(input) == Input{1, 0, 4, 0, 0, 0, 0, 0, 21});
                    check(receive(input) == Input{2, 0, 4, 0, 0, 0, 0, 0, 22});
                    check(receive(input) == Input{1, 0, 0xe1, 0, 0, 0, 0, 2, 23});
                    send(locks);
                    process();
                    check(!session.controls());
                    process();
                    check(session.controls());
                    check_pads();
                    check(receive(input) == Input{1, 0, 5, 0, 0, 0, 0, 0, 24});
                    check(receive(input) == Input{2, 0, 5, 0, 0, 0, 0, 0, 25});
                    check(process().gamepad_removed().index() == 3);
                    send(locks);
                    process();
                    check(!session.controls());
                }
                // Signaling, media and display status travel independently.
                if (mode == "hevc") {
                    std::this_thread::sleep_for(30ms);
                    send(status);
                }
            }
        }
    }
    if (mode == "stop-unread")
        std::this_thread::sleep_for(1500ms);
    disconnected();
}
void serve(Tcp::acceptor &acceptor, Listener &listener, const Device &host, host::Access &access,
           const std::filesystem::path &root, std::string_view mode, const std::filesystem::path &fixtures,
           unsigned generation, bool interrupt) {
    const auto address = acceptor.local_endpoint().address();
    auto tcp = acceptor.accept();
    if (mode == "tls" || (generation && mode == "changed-resume")) {
        try {
            auto unexpected = Socket::accept(listener, std::move(tcp));
        } catch (const boost::system::system_error &) {
            return;
        }
        throw std::runtime_error("unapproved connection sent a WebSocket upgrade");
    }
    auto link = Socket::accept(listener, std::move(tcp));
    auto client = Device::load_or_create(root / "client.key");
    ice::Options settings{ice::Policy::DirectOnly, ice::host_ports, address.to_string(), {}};
    exchange(link, settings, host, client, access, mode, fixtures, generation, interrupt);
}
void broker_test(const std::filesystem::path &root, const std::filesystem::path &fixtures, const Device &host,
                 const broker::Address &address, bool resume, bool endings) {
    std::string token;
    check(bool(std::getline(std::cin, token)));
    broker::Profile profile{host, wire::DeviceRole::Host, "Probe Host", "windows"};
    auto id = broker::enroll(address, profile, token).at("device_id").get<std::string>();
    broker::Link link(address, profile);
    check(link.registration().at("device_id") == id);
    std::cout << id << " " << host.public_key().fingerprint().hex() << std::endl;
    for (std::string_view mode : {"automatic", "direct_only", "relay_only"}) {
        auto incoming = link.receive();
        check(incoming.at("type") == "incoming" && incoming.at("mode") == mode);
        // This fixture pairs only the test key in its disposable directory.
        auto client = Device::load_or_create(root / "client.key");
        check(incoming.at("client").at("key") == client.public_key().encode());
        BrokerPeer peer{link, incoming.at("session_id").get<std::string>()};
        if (mode == "relay_only" && incoming.at("relays").at("urls").empty()) {
            finish(peer, "error");
            std::cout << "relay_only setup cancelled" << std::endl;
            break;
        }
        host::Access access(
            [](auto, auto) -> host::Failure { throw std::runtime_error("unexpected account sign-in"); });
        link.send({{"type", "presence"},
                   {"users", wire::Json::array({mode == "automatic" ? "first" : "demo"})},
                   {"user_count", 1u}});
        auto requested = mode == "relay_only"  ? broker::Mode::Relay
                         : mode == "automatic" ? broker::Mode::Automatic
                                               : broker::Mode::Direct;
        const unsigned interruptions = resume && mode == "direct_only" ? 2 : 0;
        for (unsigned generation = 0; generation <= interruptions; ++generation) {
            if (generation) {
                incoming = link.receive();
                check(incoming.at("type") == "incoming" && incoming.at("mode") == mode &&
                      incoming.at("client").at("key") == client.public_key().encode() &&
                      incoming.at("session_id") != peer.id);
                peer.id = incoming.at("session_id").get<std::string>();
            }
            auto policy =
                broker::ice_settings(broker::Mode::Automatic, requested, incoming.at("relays"), {}, false);
            auto settings = broker::ice_options(policy.value(), ice::host_ports, "127.0.0.1");
            bool drop = generation < interruptions;
            exchange(peer, settings, host, client, access, mode == "automatic" ? "paired" : "h264", fixtures,
                     generation, drop);
            if (drop)
                finish(peer, "connection_lost");
        }
        std::cout << mode << " session ended" << std::endl;
        if (endings && mode == "direct_only") {
            for (std::string_view test : {"stop-end", "stop-resume", "bad-offer", "stop-unread", "stop-login"}) {
                host::Access paired([](auto, auto) -> host::Failure { throw std::logic_error("unexpected login"); });
                unsigned drops = test == "stop-resume";
                for (unsigned generation = 0; generation <= drops; ++generation) {
                    auto start = link.receive();
                    check(start.at("type") == "incoming" && start.at("mode") == "direct_only" &&
                          start.at("client").at("key") == client.public_key().encode());
                    BrokerPeer next{link, start.at("session_id").get<std::string>()};
                    ice::Options direct{ice::Policy::DirectOnly, ice::host_ports, "127.0.0.1", {}};
                    exchange(next, direct, host, client, paired, test, fixtures, generation, generation < drops);
                }
                std::cout << test << " passed" << std::endl;
            }
        }
    }
    static_cast<void>(link.close());
}
void run(const std::filesystem::path &root, std::string_view mode, const std::filesystem::path &fixtures,
         const Device &host) {
    Listener listener(host, "localhost");
    boost::asio::io_context loop;
    const auto address = boost::asio::ip::make_address(mode == "ipv6" ? "::1" : "127.0.0.1");
    Tcp::acceptor acceptor(loop, {address, 0});
    std::cout << acceptor.local_endpoint().port() << ' ' << host.public_key().fingerprint().hex()
              << std::endl;
    host::Access access([&](auto user, auto password) -> std::variant<host::Account, host::Failure> {
        check(mode == "auth-account" && user == "demo");
        if (password == "incorrect")
            return host::Failure{pb::SIGN_IN_FAILURE_WRONG_CREDENTIALS, "Wrong password"};
        check(password == "fixture");
        return host::Account{"Test", pb::ROLE_VIEWER};
    });
    if (mode == "auth-account" || mode == "auth-swap" || mode == "auth-cancel") {
        serve(acceptor, listener, host, access, root, "tls", fixtures, 0, false);
        if (mode == "auth-cancel")
            return;
        if (mode == "auth-swap") {
            auto other = Device::generate();
            Listener changed(other, "localhost");
            serve(acceptor, changed, other, access, root, "tls", fixtures, 0, false);
            return;
        }
    }
    unsigned drops = mode == "stop-resume" ? 1 : (mode == "resume" || mode == "auth-account")
                         ? 2
                         : mode == "restarted" || mode == "expired" || mode == "changed-resume";
    for (unsigned generation = 0; generation <= drops; ++generation) {
        if (generation && mode == "changed-resume") {
            auto other = Device::generate();
            Listener changed(other, "localhost");
            serve(acceptor, changed, other, access, root, mode, fixtures, generation, false);
        } else
            serve(acceptor, listener, host, access, root, mode, fixtures, generation, generation < drops);
    }
}
} // namespace
int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    bool resume = argc == 5 && std::string_view(argv[2]) == "broker-resume";
    bool endings = argc == 5 && std::string_view(argv[2]) == "broker-close";
    bool brokered = endings || resume || (argc == 5 && std::string_view(argv[2]) == "broker");
    check(brokered || argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--platform"));
    configure_sctp();
    auto host = argc == 5 ? platform_device(std::make_shared<arc::test::TestKey>())
                          : Device::load_or_create(std::filesystem::path(argv[1]) / "host.key");
    if (brokered)
        broker_test(argv[1], argv[3], host, broker::Address::parse(argv[4]), resume, endings);
    else
        run(argv[1], argv[2], argv[3], host);
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
