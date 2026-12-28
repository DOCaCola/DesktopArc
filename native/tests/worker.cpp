// SPDX-License-Identifier: MPL-2.0
#include "control_secrets.hpp"
#include "worker.hpp"
#include "protocol.hpp"
#include "worker_channel.hpp"
#include "test_signer.hpp"
#include <algorithm>
#include <iostream>
#include <source_location>
#include <utility>
#include <set>
using namespace arc::host;
using namespace arc::identity;
namespace {
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("worker contract assertion at line " + std::to_string(where.line()));
}
struct Service : ServiceEvents {
    std::shared_ptr<arc::test::TestKey> signer = std::make_shared<arc::test::TestKey>();
    Device key = platform_device(signer), client = Device::generate();
    Access access{[](auto name, auto password) -> Account {
        check(password == "fixture");
        return {std::string(name), name == "owner" ? pb::ROLE_OWNER : pb::ROLE_VIEWER};
    }};
    pb::Hello policy;
    Context context{arc::Clock::now(), 100};
    std::vector<ConnectionId> released, revoked;
    std::vector<ApprovalId> prompts;
    std::string requester;
    std::vector<MicrophoneStarted> microphones;
    std::vector<arc::Input> inputs;
    unsigned authenticated = 0;
    uint64_t request = 0;
    Service() { policy.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT); }
    std::shared_ptr<const arc::ipc::Frame> sample;
    MediaWake pending_media;
    uint64_t stream_id = 0;
    unsigned started = 0;
    std::optional<pb::DisplayStatus> stream_started(ConnectionId, const pb::StreamStarted &) override {
        ++started;
        return std::nullopt;
    }
    std::vector<ipc::VideoFeedback> feedback;
    std::optional<pb::HostStatistics> statistics(ConnectionId, const pb::EncoderStatistics &sample,
                                                  Time) override {
        pb::HostStatistics report;
        report.set_frame_rate(sample.frames());
        return report;
    }
    pb::Hello client_hello;
    std::optional<MediaEnd> media_end;
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage command) override {
        if (command.has_stream_settings())
            return {};
        check(command.has_display_request());
        pb::ControlMessage response;
        response.mutable_display_status()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        MediaFeed feed{1, false, [this](MediaWake wake) -> MediaRead {
            if (media_end)
                return *media_end;
            if (!sample)
                pending_media = std::move(wake);
            return std::exchange(sample, {});
        }};
        return {{std::move(response)}, std::move(feed), 1,
                [this](const auto &report) { feedback.push_back(report); }, ++stream_id};
    }
    void action(ConnectionId id, Action value) override {
        if (auto start = std::get_if<MicrophoneStarted>(&value))
            microphones.push_back(*start);
        if (auto prompt = std::get_if<Approval>(&value)) {
            prompts.push_back(prompt->id);
            requester = prompt->requester;
        }
        if (std::holds_alternative<InputReleased>(value))
            revoked.push_back(id);
        if (auto login = std::get_if<SignedIn>(&value)) {
            ++authenticated;
            client_hello = login->client_hello;
        }
    }
    void input(ConnectionId, std::span<const arc::Input> record) override {
        inputs.insert(inputs.end(), record.begin(), record.end());
    }
    void release(ConnectionId id) noexcept override { released.push_back(id); }
    ipc::Request next(ConnectionId id, uint64_t generation = 7) {
        ipc::Request command;
        auto header = command.mutable_header();
        header->set_version(1);
        header->set_generation(generation);
        header->set_connection(id);
        header->set_request(++request);
        return command;
    }
    ipc::Reply send(Worker &worker, const ipc::Request &command) {
        auto result = arc::unframe<ipc::Reply>(worker.receive(arc::frame(command), context).value());
        check(result.header().SerializeAsString() == command.header().SerializeAsString());
        return result;
    }
    ipc::Request proof(Worker &worker, ConnectionId id) { return proof(id, worker.permit_answer(id)); }
    ipc::Request proof(ConnectionId id, uint64_t negotiation) { return proof(id, negotiation, client); }
    ipc::Request proof(ConnectionId id, uint64_t negotiation, const Device &device) {
        auto command = next(id);
        auto answer = command.mutable_answer();
        answer->set_negotiation(negotiation);
        std::string fp = "sha-256 01";
        for (unsigned n = 1; n < 32; ++n)
            fp += ":AB";
        answer->set_peer_fingerprint(fp);
        answer->set_peer_signature(device.sign(Proof::description(Role::Client, "a=fingerprint:" + fp)));
        fp.back() = 'D';
        answer->set_local_fingerprint(fp);
        return command;
    }
    void verify(Worker &worker, ConnectionId id) { verify(worker, id, client); }
    void verify(Worker &worker, ConnectionId id, const Device &device) {
        auto command = proof(id, worker.permit_answer(id), device);
        auto calls = signer->calls.load();
        auto reply = send(worker, command);
        check(signer->calls == calls + 1);
        check(key.public_key().verify(
            Proof::description(Role::Host, "a=fingerprint:" + command.answer().local_fingerprint()),
            reply.answer_signature()));
    }
    bool click(Worker &worker, ConnectionId id, uint8_t display) {
        auto command = next(id);
        auto value = arc::Input{4, display, 1, 1, 20, 30, 1, 0, 42}.encode();
        command.set_input(value.data(), value.size());
        return send(worker, command).accepted();
    }
    void login(Worker &worker, ConnectionId id, std::string name) {
        auto command = next(id);
        pb::ControlMessage hello;
        hello.mutable_hello()->set_protocol_major(arc::protocol_major);
        hello.mutable_hello()->set_preferred_codec(pb::CODEC_HEVC);
        command.set_control(hello.SerializeAsString());
        check(send(worker, command).control().messages_size() == 2);
        pb::ControlMessage login;
        auto creds = login.mutable_sign_in()->mutable_host_account();
        creds->set_user_name(name);
        creds->set_password("fixture");
        command = next(id);
        command.set_control(login.SerializeAsString());
        pb::ControlMessage result;
        check(result.ParseFromString(send(worker, command).control().messages(0)) &&
              result.sign_in_result().success());
    }
};
template <class Op> void refused(Op op) {
    try {
        op();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("unexpected acceptance");
}
void lifecycle() {
    Service s;
    Worker worker(7, s.key, s.access, s);
    auto owner = worker.open(s.client.public_key(), s.policy, {});
    auto second = Device::generate();
    auto viewer = worker.open(second.public_key(), s.policy, {});
    s.verify(worker, owner);
    s.verify(worker, viewer, second);
    worker.select_displays(owner, std::array<uint8_t, 1>{1});
    worker.select_displays(viewer, std::array<uint8_t, 1>{1});
    check(!s.click(worker, owner, 1) && !worker.reserve_media(owner, 100));
    s.login(worker, owner, "owner");
    s.login(worker, viewer, "viewer");
    check(s.authenticated == 2 && !s.click(worker, viewer, 1) && !s.click(worker, owner, 2));
    check(s.click(worker, owner, 1) && s.inputs.size() == 1);
    check(worker.reserve_media(viewer, Worker::media_window) && !worker.reserve_media(viewer, 1));
    auto receipt = s.next(viewer);
    receipt.set_media_consumed(20);
    check(s.send(worker, receipt).accepted() && worker.reserve_media(viewer, 20));
    s.verify(worker, owner);
    auto close = s.next(viewer);
    close.mutable_close();
    check(s.send(worker, close).has_closed());
    check(s.released == std::vector{viewer});
    worker.stop();
    check(!worker.running() && s.released == std::vector{viewer, owner});
    Worker restarted(8, s.key, s.access, s);
    auto fresh = restarted.open(s.client.public_key(), s.policy, {});
    check(fresh == owner && !restarted.reserve_media(fresh, 1));
    refused([&] { s.click(restarted, fresh, 1); });
    check(!restarted.running() && s.inputs.size() == 1);
}
struct Shared {
    Service service;
    Worker worker{7, service.key, service.access, service};
    Shared() { service.policy.add_sign_in_methods(pb::SIGN_IN_METHOD_ATTENDED_APPROVAL); }
    std::vector<pb::ControlMessage> control(ConnectionId id, const pb::ControlMessage &message) {
        auto command = service.next(id);
        command.set_control(message.SerializeAsString());
        auto reply = service.send(worker, command);
        check(reply.has_control());
        std::vector<pb::ControlMessage> values;
        for (auto &data : reply.control().messages())
            check(values.emplace_back().ParseFromString(data));
        return values;
    }
    ConnectionId connect(const Device &key, uint32_t speakers = 0) {
        auto id = worker.open(key.public_key(), service.policy, {});
        service.verify(worker, id, key);
        pb::ControlMessage hello;
        hello.mutable_hello()->set_protocol_major(arc::protocol_major);
        hello.mutable_hello()->set_audio_channels(speakers);
        hello.mutable_hello()->set_device_name("Panel " + std::to_string(id));
        check(control(id, hello).size() == 2);
        worker.select_displays(id, std::array<uint8_t, 1>{0});
        return id;
    }
    std::vector<pb::ControlMessage> login(ConnectionId id, std::string name) {
        pb::ControlMessage message;
        auto account = message.mutable_sign_in()->mutable_host_account();
        account->set_user_name(name);
        account->set_password("fixture");
        return control(id, message);
    }
    bool click(ConnectionId id) { return service.click(worker, id, 0); }
    bool take(ConnectionId id, bool wanted) {
        pb::ControlMessage acquire;
        acquire.mutable_input_ownership()->set_owns_input(wanted);
        return control(id, acquire).at(0).input_ownership().owns_input();
    }
    bool point(ConnectionId id, uint32_t x) {
        auto command = service.next(id);
        pb::PresencePointer cursor;
        cursor.set_x(x);
        cursor.set_visible(x != 0);
        command.set_presence(cursor.SerializeAsString());
        return service.send(worker, command).accepted();
    }
    void roster(ConnectionId requester, unsigned count, ConnectionId controller) {
        auto notices = worker.take_notices();
        std::set<ConnectionId> informed;
        for (auto &event : notices) {
            auto &header = event.header();
            check(header.generation() == 7 && !header.request() && header.connection() != requester);
            if (event.has_closed())
                continue;
            pb::ControlMessage result;
            check(event.control().messages_size() == 1 &&
                  result.ParseFromString(event.control().messages(0)));
            if (result.has_input_ownership()) {
                check(!result.input_ownership().owns_input());
                continue;
            }
            const auto &list = result.participants();
            check(list.your_id() == header.connection() && unsigned(list.participants_size()) == count);
            check(informed.insert(header.connection()).second);
            for (auto &participant : list.participants()) {
                check(participant.owns_input() == (participant.id() == controller));
                check(participant.device_name() == "Panel " + std::to_string(participant.id()));
            }
        }
        check(informed.size() == count - (requester ? 1u : 0u));
    }
};

void shared_session() {
    Shared f;
    auto first = f.connect(f.service.client);
    auto initial = f.login(first, "owner");
    check(initial.at(1).input_ownership().owns_input() && f.click(first));
    auto second_key = Device::generate();
    auto second = f.connect(second_key);
    f.service.context.session_joining = false;
    check(f.login(second, "owner").at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_BUSY);
    f.service.context.session_joining = true;
    auto joined = f.login(second, "owner");
    auto token = joined.at(0).sign_in_result().resume_token();
    check(!joined.at(1).input_ownership().owns_input() && !f.click(second));
    f.roster(second, 2, first);
    check(!f.point(first, 20) && !f.point(second, 65536));
    for (auto x : {15, 0}) {
        check(f.point(second, x));
        auto notices = f.worker.take_notices();
        check(notices.size() == 1 && notices[0].header().connection() == first);
        pb::ParticipantPointer pointer;
        check(pointer.ParseFromString(notices[0].participant_pointer()));
        check(pointer.participant() == second && pointer.visible() == bool(x) && pointer.x() == unsigned(x));
    }
    check(f.take(second, true) && f.click(second) && !f.click(first));
    check(f.service.revoked == std::vector{first});
    f.roster(second, 2, second);
    check(!f.take(second, false));
    f.roster(second, 2, 0);
    auto third = f.connect(Device::generate());
    check(!f.login(third, "owner").at(1).input_ownership().owns_input());
    f.roster(third, 3, 0);
    auto viewer = f.connect(Device::generate());
    check(f.login(viewer, "viewer").at(2).participants().participants_size() == 4);
    check(!f.take(viewer, true) && !f.click(viewer));
    f.roster(viewer, 4, 0);
    check(f.take(second, true));
    f.roster(second, 4, second);
    auto fifth = f.connect(Device::generate());
    check(f.login(fifth, "owner").at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_BUSY);
    check(f.worker.take_notices().empty() && !f.click(fifth));
    // A verified offer alone cannot disconnect the previous session.
    auto replacement = f.connect(second_key);
    check(f.click(second));
    pb::ControlMessage resume;
    resume.mutable_sign_in()->set_resume_token(token);
    auto resumed = f.control(replacement, resume);
    check(resumed.at(0).sign_in_result().success() && !resumed.at(1).input_ownership().owns_input());
    check(resumed.at(2).participants().participants_size() == 4);
    check(f.service.released == std::vector{second});
    f.roster(replacement, 4, 0);
    check(f.service.send(f.worker, f.service.next(second)).has_closed());
    check(f.take(replacement, true));
    f.roster(replacement, 4, replacement);
    f.worker.disconnect(replacement, f.service.context.now);
    f.roster(0, 3, 0);
    check(f.login(fifth, "owner").at(0).sign_in_result().success());
    f.roster(fifth, 4, 0);
    auto replay = f.connect(second_key);
    f.worker.disconnect(fifth, f.service.context.now);
    f.roster(0, 3, 0);
    check(f.control(replay, resume).at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_RESUME_EXPIRED);
}

void console_sign_in() {
    Shared f;
    pb::ControlMessage command;
    command.mutable_console_sign_in()->set_user_name("Test");
    command.mutable_console_sign_in()->set_password("synthetic marker");
    auto disabled = f.connect(Device::generate());
    f.login(disabled, "owner");
    auto denied = [&](auto id) {
        check(f.control(id, command).at(0).error().code() == pb::ERROR_CODE_NOT_PERMITTED);
    };
    denied(disabled);
    f.worker.disconnect(disabled, f.service.context.now);
    f.service.policy.set_console_sign_in(true);
    auto owner = f.connect(f.service.client), viewer = f.connect(Device::generate());
    f.login(owner, "owner");
    f.login(viewer, "viewer");
    denied(viewer);
    check(!f.take(owner, false));
    denied(owner);
    check(f.take(owner, true));
    unsigned submissions = 0;
    f.service.console_sign_in = [&](auto id, auto &fingerprint, auto &name, auto &credentials) {
        check(id == owner && fingerprint == f.service.client.public_key().fingerprint() &&
              name == "Panel " + std::to_string(owner) && credentials.password() == "synthetic marker");
        ++submissions;
    };
    f.worker.take_notices();
    check(f.control(owner, command).empty() && submissions == 1);
    pb::ConsoleSignInResult outcome;
    outcome.set_message("Windows refused the sign-in.");
    f.worker.console_result(owner, outcome);
    auto notices = f.worker.take_notices();
    pb::ControlMessage result;
    check(notices.size() == 1 && notices[0].header().connection() == owner &&
          result.ParseFromString(notices[0].control().messages(0)) &&
          result.console_sign_in_result().message() == outcome.message());
    check(f.control(owner, command).empty() && submissions == 2);
    f.worker.disconnect(owner, f.service.context.now);
    auto other = f.connect(f.service.client);
    f.login(other, "owner");
    f.worker.take_notices();
    f.worker.console_result(owner, outcome);
    check(f.worker.take_notices().empty());
    auto cleared = [](const std::string &text) {
        return !text.empty() && text.find_first_not_of(char(0)) == text.npos;
    };
    { arc::ControlSecrets clear{command}; }
    check(cleared(command.console_sign_in().password()));
    command.mutable_sign_in()->mutable_host_account()->set_password("fixture");
    { arc::ControlSecrets clear{command}; }
    check(cleared(command.sign_in().host_account().password()));
}
void approvals() {
    Shared f;
    auto requester = Device::generate();
    auto a = f.connect(Device::generate()), b = f.connect(requester);
    pb::ControlMessage request;
    auto guest = request.mutable_sign_in()->mutable_attended();
    guest->set_requester_name("Guest");
    guest->set_control(true);
    check(f.control(a, request).empty());
    auto first = f.service.prompts.at(0);
    auto context = f.service.context;
    check(!f.worker.answer({8, first.serial}, Allow{"Guest", true}, context));
    check(f.control(b, request).at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_BUSY);
    check(f.service.prompts.size() == 1);
    context.now += std::chrono::seconds(60);
    check(f.worker.deadline() == context.now);
    f.worker.expire(context);
    auto notices = f.worker.take_notices();
    pb::ControlMessage failed;
    check(notices.size() == 1 && notices[0].header().connection() == a);
    check(failed.ParseFromString(notices[0].control().messages(0)) &&
          failed.sign_in_result().failure() == pb::SIGN_IN_FAILURE_NOT_ANSWERED);
    f.service.context = context;
    check(f.control(a, request).empty());
    check(!f.worker.answer(first, Allow{"Guest", true}, context));
    auto second = f.service.prompts.at(1);
    f.worker.disconnect(a, context.now);
    check(!f.worker.answer(second, Allow{"Guest", true}, context));
    guest->set_control(false);
    check(f.control(b, request).empty());
    auto last = f.service.prompts.at(2);
    check(f.worker.answer(last, Allow{"Console account", true}, context));
    check(!f.worker.answer(last, Allow{"Guest", true}, context));
    notices = f.worker.take_notices();
    check(notices.size() == 1 && notices[0].header().connection() == b);
    pb::ControlMessage result;
    check(result.ParseFromString(notices[0].control().messages(0)) && result.sign_in_result().success() &&
          result.sign_in_result().role() == pb::ROLE_VIEWER && !f.click(b));
    check(f.worker.deadline() == Time::max());
    check(result.sign_in_result().account_name() == "Console account");
    pb::ControlMessage resume;
    resume.mutable_sign_in()->set_resume_token(result.sign_in_result().resume_token());
    check(result.ParseFromString(notices[0].control().messages(2)) &&
          result.participants().participants(0).name() == "Guest");
    f.worker.disconnect(b, context.now);
    auto restored = f.control(f.connect(requester), resume);
    check(restored.at(0).sign_in_result().account_name() == "Console account" &&
          restored.at(2).participants().participants(0).name() == "Guest");
}
void remove_access() {
    Shared f;
    auto &key = f.service.client;
    auto first = f.connect(key);
    auto fingerprint = key.public_key().fingerprint();
    f.service.access.pair(fingerprint, {{"owner", pb::ROLE_OWNER}, "Fixture", 100});
    auto login = f.login(first, "owner");
    pb::ControlMessage resume, remove;
    resume.mutable_sign_in()->set_resume_token(login.at(0).sign_in_result().resume_token());
    remove.mutable_remove_access();
    check(f.control(first, remove).empty());
    auto notices = f.worker.take_notices();
    check(notices.size() == 1 && notices[0].has_closed() && !f.service.access.paired(fingerprint));
    check(f.service.released == std::vector{first} && f.service.revoked == std::vector{first});
    auto again = f.connect(key);
    check(f.control(again, resume).at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_RESUME_EXPIRED);
}
void session_limits() {
    using namespace std::chrono_literals;
    Shared f;
    auto &ctx = f.service.context;
    auto start = ctx.now;
    ctx.idle_seconds = 120;
    ctx.session_seconds = 200;
    auto id = f.connect(f.service.client);
    auto sign_in = f.login(id, "owner");
    auto token = sign_in.at(0).sign_in_result().resume_token();
    auto warning = [&](ConnectionId recipient, pb::SessionEndReason reason, unsigned seconds,
                       bool withdrawn) {
        auto notices = f.worker.take_notices();
        check(notices.size() == 1 && notices[0].header().connection() == recipient);
        pb::ControlMessage message;
        check(message.ParseFromString(notices[0].control().messages(0)) && message.has_session_end_warning());
        auto &value = message.session_end_warning();
        check(value.reason() == reason && value.seconds_left() == seconds && value.withdrawn() == withdrawn);
    };
    check(f.worker.deadline() == start + 60s);
    ctx.now = start + 60s + 1ms;
    f.worker.expire(ctx);
    warning(id, pb::SESSION_END_REASON_IDLE_TIMEOUT, 60, false);
    ctx.now = start + 81s;
    f.worker.expire(ctx);
    check(f.worker.take_notices().empty());
    check(f.click(id));
    warning(id, pb::SESSION_END_REASON_IDLE_TIMEOUT, 0, true);
    check(f.worker.deadline() == start + 140s);
    ctx.now = start + 100s;
    f.worker.disconnect(id, ctx.now);
    ctx.now = start + 120s;
    auto resumed = f.connect(f.service.client);
    pb::ControlMessage resume;
    resume.mutable_sign_in()->set_resume_token(token);
    auto restored = f.control(resumed, resume);
    check(restored.at(0).sign_in_result().success() && f.worker.deadline() == start + 140s);
    resume.mutable_sign_in()->set_resume_token(restored.at(0).sign_in_result().resume_token());
    ctx.now = start + 141s + 10ms;
    f.worker.expire(ctx);
    warning(resumed, pb::SESSION_END_REASON_TIME_LIMIT, 59, false);
    check(f.click(resumed) && f.worker.take_notices().empty());
    check(f.worker.deadline() == start + 200s);
    ctx.now = start + 200s;
    auto denied = f.service.next(resumed);
    auto input = arc::Input{4, 0, 1, 1, 20, 30, 1, 0, 42}.encode();
    denied.set_input(input.data(), input.size());
    check(f.service.send(f.worker, denied).has_closed());
    check(f.service.inputs.size() == 2 && f.worker.deadline() == Time::max());
    check(f.worker.take_notices().at(0).has_closed());
    auto again = f.connect(f.service.client);
    check(f.control(again, resume).at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_RESUME_EXPIRED);

    ctx.session_seconds = 0;
    auto viewer = f.connect(Device::generate());
    check(f.login(viewer, "viewer").at(0).sign_in_result().success());
    check(f.worker.deadline() == Time::max());
    auto other = f.connect(Device::generate());
    check(f.login(other, "owner").at(0).sign_in_result().success());
    f.roster(other, 2, 0);
    ctx.now += 300s;
    check(f.take(other, true));
    f.roster(other, 2, other);
    check(f.worker.deadline() == ctx.now + 60s);
    ctx.now += 60s;
    f.worker.expire(ctx);
    warning(other, pb::SESSION_END_REASON_IDLE_TIMEOUT, 60, false);
    // View-only pointers and host clock probes do not count as input.
    check(f.point(viewer, 1));
    check(f.worker.take_notices().size() == 1);
    pb::ControlMessage clock;
    clock.mutable_clock_probe()->set_client_send_us(44);
    check(f.control(other, clock).at(0).clock_reply().client_send_us() == 44);
    ctx.now += 60s;
    f.worker.expire(ctx);
    f.roster(0, 1, 0);
    check(f.service.released.back() == other && f.worker.deadline() == Time::max());
}
void agent_commands() {
    AgentCommandQueue queue;
    pb::AgentCommand start, packet, stop, input;
    start.mutable_start_microphone()->set_endpoint_id("console");
    packet.set_microphone_packet("sample");
    input.set_release_all_input(true);
    stop.set_stop_microphone(true);
    check(queue.enqueue(start) && queue.enqueue(packet) && queue.enqueue(input) && queue.enqueue(packet));
    check(queue.enqueue(stop) && queue.enqueue(start) && queue.enqueue(packet));
    queue.close();
    check(!queue.enqueue(input));
    std::vector<std::string> frames;
    queue.forward([&](auto frame) { frames.emplace_back(frame); });
    check(frames == std::vector{arc::frame(start), arc::frame(input), arc::frame(stop), arc::frame(start),
                                arc::frame(packet)});
    for (bool byte_limit : {true, false}) {
        AgentCommandQueue blocked;
        if (byte_limit) {
            pb::AgentCommand large;
            large.mutable_input()->set_records(std::string(arc::max_frame / 2, 'x'));
            check(blocked.enqueue(large) && !blocked.enqueue(large));
        } else {
            for (size_t i = 0; i < AgentCommandQueue::capacity; ++i)
                check(blocked.enqueue(input));
            check(!blocked.enqueue(stop));
        }
        check(!blocked.enqueue(input));
        bool overflow = false;
        try {
            blocked.forward([](auto) { check(false); });
        } catch (const std::length_error &) {
            overflow = true;
        }
        check(overflow);
    }
    AgentCommandQueue failed;
    check(failed.enqueue(input));
    refused([&] {
        failed.forward([&](auto) {
            check(failed.enqueue(stop));
            throw std::invalid_argument("pipe lost");
        });
    });
    check(!failed.enqueue(packet));
}
struct Console final : AgentCommands {
    std::vector<pb::AgentCommand> commands;
    bool closed = false;
    bool enqueue(pb::AgentCommand command) noexcept override {
        if (closed)
            return false;
        commands.push_back(std::move(command));
        return true;
    }
};
void clipboard_owner() {
    Shared f;
    auto first = f.connect(f.service.client);
    auto second = f.connect(Device::generate());
    auto observer = f.connect(Device::generate());
    auto console = std::make_shared<Console>();
    f.service.clipboard.set_to_client(true);
    f.service.clipboard.set_from_client(true);
    f.service.clipboard.set_max_format_bytes(1024);
    f.worker.attach_console(console);
    pb::ClipboardMessage message;
    auto offer = message.mutable_offer();
    offer->set_sequence(1);
    offer->add_formats()->set_mime("text/plain");
    offer->add_formats()->set_mime("unsupported");
    auto send = [&](ConnectionId id) {
        auto request = f.service.next(id);
        request.set_clipboard(message.SerializeAsString());
        return f.service.send(f.worker, request).accepted();
    };
    check(!send(first));
    f.login(first, "owner");
    f.login(second, "owner");
    f.login(observer, "viewer");
    check(console->commands.size() == 1 && console->commands.front().clipboard_settings().to_client());
    auto event = [&](bool barrier) {
        pb::AgentEvent update;
        auto packet = update.mutable_clipboard();
        if (!barrier)
            *packet = message;
        f.worker.stream_event(*console, update, {});
    };
    event(true);
    check(send(first) && !send(observer) && !send(second));
    check(console->commands.back().clipboard().offer().formats_size() == 1);
    offer->set_sensitive(true);
    check(!send(first));
    offer->set_sensitive(false);
    check(f.take(second, true));
    check(!send(first) && send(second));
    f.worker.take_notices();
    event(false);
    check(f.worker.take_notices().empty());
    event(true);
    event(false);
    auto notices = f.worker.take_notices();
    check(notices.size() == 1 && notices[0].header().connection() == second &&
          notices[0].clipboard() == message.SerializeAsString());
    auto ack = f.service.next(second);
    ack.set_clipboard_consumed(true);
    check(f.service.send(f.worker, ack).accepted() && console->commands.back().has_clipboard() &&
          !console->commands.back().clipboard().ByteSizeLong());
    f.worker.disconnect(second, {});
    check(!console->commands.back().clipboard_settings().to_client());
}
struct Helper : UserCommands {
    std::optional<std::string> user = "Fixture";
    std::optional<std::string> unlocked_user() const override { return user; }
    std::vector<ipc::UserPacket> inbox;
    bool full = false;
    bool enqueue(ipc::UserPacket packet) override {
        if (full)
            return false;
        inbox.push_back(std::move(packet));
        return true;
    }
    pb::UserCommand last() const {
        pb::UserCommand result;
        check(result.ParseFromString(inbox.back().command()));
        return result;
    }
};
void helper_session() {
    Shared f;
    f.service.wake_addresses = [] { return std::vector<std::string>{"02:00:00:00:00:01"}; };
    f.service.attended_helper = true;
    f.service.files.set_allowed(true);
    f.service.files.set_may_send(true);
    f.service.clipboard.set_to_client(true);
    auto helper = std::make_shared<Helper>();
    auto console = std::make_shared<Console>();
    f.worker.attach_console(console);
    auto event = [&](pb::UserEvent body, uint64_t grant = 0) {
        ipc::UserPacket packet;
        packet.set_event(body.SerializeAsString());
        packet.set_grant(grant);
        f.worker.user_event(helper, packet, f.service.context);
    };
    pb::UserEvent ready;
    ready.mutable_ready();
    event(ready);
    auto first = f.connect(f.service.client), other = f.connect(Device::generate());
    auto guest = f.connect(Device::generate());
    pb::ControlMessage request;
    request.mutable_sign_in()->mutable_attended()->set_control(true);
    helper->user.reset();
    check(f.control(guest, request).at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_NO_ONE_PRESENT);
    check(helper->inbox.empty());
    helper->user = "Fixture";
    check(f.control(guest, request).empty());
    auto ask = helper->last().ask_approval();
    check(ask.control() && ask.seconds() == 60 && ask.request());
    auto restart_agent = [&] {
        auto count = helper->inbox.size();
        f.worker.audio_endpoints(*console, {});
        console = std::make_shared<Console>();
        f.worker.attach_console(console);
        check(helper->inbox.size() == count);
        f.worker.take_notices();
    };
    restart_agent();
    pb::UserEvent reply;
    reply.mutable_approval_reply()->set_choice(pb::APPROVAL_CHOICE_ALLOW_VIEW_ONLY);
    reply.mutable_approval_reply()->set_request(ask.request() + 1);
    event(reply);
    check(f.worker.take_notices().empty());
    reply.mutable_approval_reply()->set_request(ask.request());
    event(reply);
    check(helper->last().close_approval() == ask.request() && !f.click(guest));
    auto answers = f.worker.take_notices();
    pb::ControlMessage accepted;
    check(answers.size() == 1 && accepted.ParseFromString(answers[0].control().messages(0)) &&
          accepted.sign_in_result().mac_addresses_size() == 1 &&
          accepted.sign_in_result().mac_addresses(0) == "02:00:00:00:00:01" &&
          accepted.sign_in_result().account_name() == "Fixture" && accepted.sign_in_result().role() == pb::ROLE_VIEWER);
    f.worker.disconnect(guest, f.service.context.now);
    f.login(first, "owner");
    f.login(other, "owner");
    check(helper->last().file_policy().client_name() == "Panel 1" && helper->inbox.back().watch_copies());
    auto grant = helper->inbox.back().grant();
    auto transfer = [&](ConnectionId peer) {
        auto packet = f.service.next(peer);
        pb::FileMessage message;
        auto chunk = message.mutable_chunk();
        chunk->set_data(std::string(arc::max_channel_message - 8, 'f'));
        packet.set_files(message.SerializeAsString());
        return f.service.send(f.worker, packet);
    };
    check(!transfer(other).accepted());
    helper->full = true;
    check(transfer(first).bulk_busy());
    helper->full = false;
    check(transfer(first).accepted() && helper->last().files().size() == arc::max_channel_message);
    restart_agent();
    f.worker.take_notices();
    pb::UserEvent data;
    data.set_files("file record");
    event(data, grant);
    auto notices = f.worker.take_notices();
    check(notices.size() == 1 && notices[0].header().connection() == first && notices[0].files().grant() == grant);
    auto ack = f.service.next(first);
    ack.set_files_consumed(grant);
    check(f.service.send(f.worker, ack).accepted() && helper->inbox.back().consumed());
    check(f.take(other, true));
    check(helper->inbox.back().grant() != grant && helper->last().file_policy().client_name() == "Panel 2");
    f.worker.take_notices();
    event(data, grant);
    check(f.worker.take_notices().empty() && !transfer(first).accepted());
    f.worker.user_event(helper, {}, f.service.context);
    check(!transfer(other).accepted());
}
void file_outcomes() {
    Shared f;
    auto first = f.connect(f.service.client), second = f.connect(Device::generate());
    f.worker.attach_console(std::make_shared<Console>());
    f.login(first, "owner");
    f.login(second, "owner");
    auto offer = [&](ConnectionId peer) {
        pb::FileMessage message;
        message.mutable_offer()->set_transfer(12);
        auto packet = f.service.next(peer);
        packet.set_files(message.SerializeAsString());
        return f.service.send(f.worker, packet).accepted();
    };
    auto refused = [&](ConnectionId peer, pb::FileRefusal reason) {
        f.worker.take_notices();
        check(!offer(peer));
        auto notices = f.worker.take_notices();
        check(notices.size() == 1 && notices[0].header().connection() == peer);
        pb::FileMessage answer;
        check(answer.ParseFromString(notices[0].files().payload()) && answer.refuse().reason() == reason &&
              answer.refuse().transfer() == 12 && !answer.refuse().message().empty());
    };
    refused(first, pb::FILE_REFUSAL_OFF);
    f.service.files.set_allowed(true);
    refused(first, pb::FILE_REFUSAL_NO_DESTINATION);
    auto helper = std::make_shared<Helper>();
    pb::UserEvent event;
    event.mutable_ready();
    ipc::UserPacket packet;
    packet.set_event(event.SerializeAsString());
    f.worker.user_event(helper, packet, f.service.context);
    refused(second, pb::FILE_REFUSAL_NOT_PERMITTED);
    auto cancelled = [&](ConnectionId peer) {
        std::set<std::pair<bool, uint64_t>> seen;
        for (auto &notice : f.worker.take_notices()) {
            if (!notice.has_files() || notice.files().payload().empty())
                continue;
            pb::FileMessage answer;
            check(!notice.files().grant() && notice.header().connection() == peer &&
                  answer.ParseFromString(notice.files().payload()) && answer.has_cancel());
            seen.emplace(answer.cancel().by_receiver(), answer.cancel().transfer());
        }
        check(seen == std::set<std::pair<bool, uint64_t>>{{true, 12}, {false, 13}});
    };
    auto start = [&](ConnectionId id) {
        check(offer(id));
        packet.set_grant(helper->inbox.back().grant());
        auto report = event.mutable_report();
        report->set_sending(true);
        report->set_stage(pb::FILE_TRANSFER_STAGE_STARTED);
        report->set_transfer(13);
        packet.set_event(event.SerializeAsString());
        f.worker.user_event(helper, packet, f.service.context);
    };
    start(first);
    check(f.take(second, true));
    cancelled(first);
    start(second);
    f.worker.user_event(helper, {}, f.service.context);
    cancelled(second);
}
void shared_sound() {
    Shared f;
    auto first = f.connect(f.service.client, 8);
    auto second = f.connect(Device::generate(), 6);
    auto legacy = f.connect(Device::generate());
    auto set = [&](ConnectionId id, bool enabled, const std::string &name, bool quality) {
        pb::ControlMessage message;
        auto settings = message.mutable_stream_settings();
        settings->set_audio_enabled(enabled);
        settings->set_audio_endpoint_id(name);
        settings->set_high_audio_quality(quality);
        return f.control(id, message);
    };
    auto console = std::make_shared<Console>();
    f.worker.attach_console(console);
    auto check_start = [&](unsigned count, std::string name, bool quality, unsigned limit) {
        check(console->commands.size() == count);
        auto &command = console->commands.back();
        auto &start = command.start_audio();
        check(command.has_start_audio() && start.endpoint_id() == name && start.high_quality() == quality &&
              start.max_channels() == limit);
    };
    check(set(first, true, "one", true).at(0).has_error() && console->commands.empty());
    f.login(first, "owner");
    f.login(second, "viewer");
    f.login(legacy, "viewer");
    check(set(first, true, "one", true).empty());
    check_start(1, "one", true, 8);
    set(second, true, "two", false);
    check_start(2, "one", true, 6);
    set(legacy, true, "", false);
    set(second, true, "changed", false);
    check_start(3, "one", true, 2);
    f.worker.disconnect(legacy, f.service.context.now);
    check_start(4, "one", true, 6);
    set(first, false, "", false);
    check_start(5, "changed", false, 6);
    auto prior = std::exchange(console, std::make_shared<Console>());
    f.worker.attach_console(console);
    check(prior->commands.size() == 6 && prior->commands.back().stop_audio());
    check_start(1, "changed", false, 6);
    f.worker.audio_endpoints(*prior, std::nullopt);
    set(second, false, "", false);
    check(console->commands.size() == 2 && console->commands.back().stop_audio());
    set(first, true, "", false);
    check_start(3, "", false, 8);
    pb::ControlMessage remove;
    remove.mutable_remove_access();
    f.control(first, remove);
    check(console->commands.size() == 4 && console->commands.back().stop_audio());
    set(second, true, "last", true);
    check_start(5, "last", true, 6);
    f.worker.stop();
    check(console->commands.size() == 6 && console->commands.back().stop_audio());
}
// The session shares one pointer. Every active client follows it, and a later
// one starts with the current values.
void pointer_messages() {
    Shared f;
    auto agent = std::make_shared<Console>();
    f.worker.attach_console(agent);
    using Notices = std::map<ConnectionId, ipc::Reply>;
    auto collect = [&] {
        Notices result;
        for (auto &notice : f.worker.take_notices()) {
            check(!notice.header().request() && result.emplace(notice.header().connection(), notice).second);
        }
        return result;
    };
    auto send = [&](Console &source, const pb::AgentEvent &event) {
        f.worker.stream_event(source, event, f.service.context.now);
        return collect();
    };
    auto shape = [](uint32_t width, uint32_t height, uint64_t hash) {
        pb::AgentEvent event;
        auto &image = *event.mutable_cursor();
        image.set_hash(hash);
        image.set_width(width);
        image.set_height(height);
        image.set_scale_percent(100);
        image.set_argb(std::string(size_t(width) * height * 4, char(hash)));
        image.set_inversion_mask(std::string(size_t(width + 7) / 8 * height, '\1'));
        return event;
    };
    auto parse = [](const std::string &bytes) {
        pb::ControlMessage message;
        check(message.ParseFromString(bytes));
        return message;
    };
    auto first = f.connect(f.service.client), second = f.connect(Device::generate());
    auto waiting = f.connect(Device::generate());
    f.login(first, "owner");
    f.login(second, "viewer");
    f.worker.take_notices();
    auto both = [&](const Notices &notices) {
        return notices.size() == 2 && notices.contains(first) && notices.contains(second);
    };

    const auto arrow = shape(32, 32, 1);
    auto notices = send(*agent, arrow);
    check(both(notices));
    for (auto &[id, notice] : notices)
        check(notice.cursor() == arrow.cursor().SerializeAsString());
    pb::AgentEvent moved;
    moved.mutable_cursor_position()->set_display(1);
    moved.mutable_cursor_position()->set_x(500);
    moved.mutable_cursor_position()->set_last_pointer_sequence(9);
    notices = send(*agent, moved);
    check(both(notices));
    for (auto &[id, notice] : notices)
        check(notice.cursor_position() == moved.cursor_position().SerializeAsString());
    pb::AgentEvent hint, keys;
    hint.mutable_capture_hint()->set_cursor_confined(true);
    keys.mutable_lock_keys()->set_num_lock(true);
    notices = send(*agent, hint);
    check(both(notices));
    for (auto &[id, notice] : notices)
        check(notice.control().messages_size() == 1 &&
              parse(notice.control().messages(0)).capture_hint().cursor_confined());
    notices = send(*agent, keys);
    check(both(notices));
    for (auto &[id, notice] : notices)
        check(notice.control().messages_size() == 1 && parse(notice.control().messages(0)).lock_keys().num_lock());

    // Of the four, only the position waits for the next change.
    auto joins = [&](ConnectionId id, const pb::AgentEvent &expected, bool confined, bool locked) {
        unsigned hints = 0, locks = 0, shapes = 0;
        for (auto &message : f.login(id, "viewer")) {
            if (message.has_capture_hint()) {
                ++hints;
                check(message.capture_hint().cursor_confined() == confined);
            }
            if (message.has_lock_keys()) {
                ++locks;
                check(message.lock_keys().num_lock() == locked);
            }
        }
        for (auto &notice : f.worker.take_notices()) {
            check(!notice.has_cursor_position());
            if (notice.has_cursor()) {
                ++shapes;
                check(notice.header().connection() == id &&
                      notice.cursor() == expected.cursor().SerializeAsString());
            }
        }
        check(hints == 1 && locks == 1 && shapes == 1);
    };
    joins(waiting, arrow, true, true);

    // The largest pointer fits. Above it the previous one stays.
    const auto largest = shape(256, 256, 2), narrow = shape(1, 65536, 3);
    for (auto &event : {largest, narrow}) {
        notices = send(*agent, event);
        check(notices.size() == 3 && notices.at(first).cursor() == event.cursor().SerializeAsString());
        pb::CursorMessage message;
        *message.mutable_shape() = event.cursor();
        check(message.ByteSizeLong() <= arc::max_cursor_message);
    }
    check(send(*agent, shape(257, 256, 4)).empty());
    auto damaged = shape(32, 32, 5);
    damaged.mutable_cursor()->mutable_argb()->pop_back();
    check(send(*agent, damaged).empty());

    // The values stay while the agent restarts. Its late events do not count.
    auto replacement = std::make_shared<Console>();
    f.worker.audio_endpoints(*agent, std::nullopt);
    f.worker.attach_console(replacement);
    f.worker.take_notices();
    check(send(*agent, arrow).empty() && send(*agent, moved).empty() && send(*agent, hint).empty());
    joins(f.connect(Device::generate()), narrow, true, true);
    hint.mutable_capture_hint()->set_cursor_confined(false);
    keys.mutable_lock_keys()->set_num_lock(false);
    check(send(*replacement, hint).size() == 4 && send(*replacement, keys).size() == 4 &&
          send(*replacement, arrow).size() == 4);
    f.worker.disconnect(waiting, f.service.context.now);
    f.worker.take_notices();
    joins(f.connect(Device::generate()), arrow, false, false);

    // The network process cannot send these to the service.
    ipc::Reply forged;
    *forged.mutable_header() = f.service.next(first).header();
    forged.set_cursor(arrow.cursor().SerializeAsString());
    refused([&] { f.worker.receive(arc::frame(forged), f.service.context); });
    check(!f.worker.running());
}
void microphone_permissions() {
    Shared f;
    auto first = f.connect(f.service.client), second = f.connect(Device::generate());
    auto enable = [&](ConnectionId id, bool on) {
        pb::ControlMessage message;
        message.mutable_microphone()->set_on(on);
        return f.control(id, message);
    };
    auto packet = [&](ConnectionId id, std::string bytes = std::string("o\0p", 3)) {
        auto request = f.service.next(id);
        request.set_microphone_packet(std::move(bytes));
        auto reply = f.service.send(f.worker, request);
        check(reply.has_accepted());
        return reply.accepted();
    };
    check(!packet(first));
    f.login(first, "owner");
    f.login(second, "owner");
    check(enable(first, true).at(0).error().code() == pb::ERROR_CODE_DEVICE_UNAVAILABLE);
    check(!packet(first) && f.service.microphones.empty());
    auto console = std::make_shared<Console>();
    auto devices = [](std::string id) {
        pb::AudioEndpoints list;
        list.mutable_microphone_cable()->set_render_id(std::move(id));
        list.add_endpoints()->set_id("speaker");
        return list;
    };
    refused([&] { AudioReport invalid(devices("speaker")); });
    refused([&] { AudioReport invalid(devices(std::string("cable\0display", 13))); });
    refused([&] {
        auto list = devices("cable");
        list.add_endpoints()->set_id("speaker");
        AudioReport invalid(std::move(list));
    });
    try {
        auto list = devices("cable");
        list.mutable_endpoints(0)->set_name(std::string(arc::max_channel_message, 'n'));
        AudioReport invalid(std::move(list));
        check(false);
    } catch (const std::length_error &) {
    }
    f.worker.take_notices();
    auto pending = f.connect(Device::generate());
    f.worker.attach_console(console);
    f.worker.audio_endpoints(*console, AudioReport(devices("trusted")));
    auto updates = f.worker.take_notices();
    check(updates.size() == 2);
    for (auto &notice : updates) {
        pb::ControlMessage message;
        check(notice.header().connection() != pending && notice.control().messages_size() == 1 &&
              message.ParseFromString(notice.control().messages(0)) &&
              message.audio_endpoints().microphone_cable().render_id() == "trusted");
    }
    f.worker.audio_endpoints(*console, AudioReport(devices("trusted")));
    check(f.worker.take_notices().empty());
    f.worker.disconnect(pending, f.service.context.now);
    check(enable(second, true).at(0).error().code() == pb::ERROR_CODE_NOT_PERMITTED);
    check(enable(first, true).empty() && enable(first, true).empty());
    check(console->commands.size() == 1 && console->commands[0].start_microphone().endpoint_id() == "trusted");
    auto &audit = f.service.microphones.at(0);
    check(f.service.microphones.size() == 1 && audit.endpoint == "trusted" && audit.account == "owner" &&
          audit.device == f.service.client.public_key().fingerprint());
    check(enable(second, false).empty() && !packet(second) && packet(first));
    check(console->commands.at(1).microphone_packet() == std::string("o\0p", 3));
    check(f.take(second, true) && console->commands.at(2).stop_microphone());
    check(!packet(first) && !packet(second));
    check(enable(second, true).empty() && packet(second, std::string(arc::ipc::microphone_packet_limit, 'x')));
    check(enable(second, false).empty() && enable(second, false).empty() && !packet(second));
    check(console->commands.size() == 6 && console->commands.back().stop_microphone());
    check(enable(second, true).empty());
    f.worker.take_notices();
    auto replacement = std::make_shared<Console>();
    f.worker.attach_console(replacement);
    // Loss of the agent stops playback even if the microphone is silent.
    check(console->commands.size() == 8 && console->commands.back().stop_microphone());
    auto notices = f.worker.take_notices();
    check(notices.size() == 2);
    for (auto &notice : notices) {
        pb::ControlMessage message;
        auto &messages = notice.control().messages();
        bool owner = notice.header().connection() == second;
        check(messages.size() == (owner ? 2 : 1));
        if (owner)
            check(message.ParseFromString(messages[0]) &&
                  message.error().code() == pb::ERROR_CODE_DEVICE_UNAVAILABLE);
        check(message.ParseFromString(messages[messages.size() - 1]) &&
              message.has_audio_endpoints() && !message.audio_endpoints().has_microphone_cable());
    }
    f.worker.audio_endpoints(*replacement, AudioReport(devices("replacement")));
    check(f.worker.take_notices().size() == 2);
    f.worker.audio_endpoints(*console, AudioReport(devices("trusted")));
    f.worker.audio_endpoints(*console, std::nullopt);
    check(f.worker.take_notices().empty());
    check(!packet(second) && !packet(second) && replacement->commands.empty());
    replacement->closed = true;
    check(enable(second, true).at(0).error().code() == pb::ERROR_CODE_DEVICE_UNAVAILABLE);
    replacement = std::make_shared<Console>();
    f.worker.attach_console(replacement);
    f.worker.audio_endpoints(*replacement, AudioReport(devices("replacement")));
    check(enable(second, true).empty() && packet(second));
    f.worker.disconnect(second, f.service.context.now);
    check(replacement->commands.size() == 3 && replacement->commands.back().stop_microphone());
    check(f.take(first, true) && !packet(first) && enable(first, true).empty());
    f.worker.stop();
    check(replacement->commands.size() == 5 && replacement->commands.back().stop_microphone());
    for (auto size : {size_t(0), arc::ipc::microphone_packet_limit + 1}) {
        Shared broken;
        auto id = broken.connect(broken.service.client);
        auto request = broken.service.next(id);
        request.set_microphone_packet(std::string(size, 'x'));
        refused([&] { broken.service.send(broken.worker, request); });
        check(!broken.worker.running());
    }
}
void gamepad_permissions() {
    Service s;
    s.policy.set_gamepad_input(true);
    struct Controller final : VirtualGamepad {
        unsigned &active;
        explicit Controller(unsigned &count) : active(count) { ++active; }
        ~Controller() override { --active; }
        void submit(const XboxReport &) override {}
    };
    unsigned active = 0, wakes = 0;
    Motors motors;
    s.gamepad_factory = [&](Motors notify) {
        motors = std::move(notify);
        return std::make_unique<Controller>(active);
    };
    Worker worker(7, s.key, s.access, s);
    worker.on_motors([&] { ++wakes; });
    auto open = [&](const char *name) {
        auto device = Device::generate();
        auto id = worker.open(device.public_key(), s.policy, {});
        s.verify(worker, id, device);
        s.login(worker, id, name);
        return id;
    };
    auto owner = open("owner"), viewer = open("viewer");
    auto control = [&](ConnectionId id, const pb::ControlMessage &message) {
        auto request = s.next(id);
        request.set_control(message.SerializeAsString());
        pb::ControlMessage reply;
        check(reply.ParseFromString(s.send(worker, request).control().messages(0)));
        return reply;
    };
    auto report = [&](ConnectionId id) {
        auto request = s.next(id);
        pb::GamepadMessage msg;
        msg.mutable_state()->set_buttons(1);
        request.set_gamepad_state(msg.SerializeAsString());
        return s.send(worker, request).accepted();
    };
    pb::ControlMessage arrive, grant;
    arrive.mutable_gamepad_arrived()->set_index(0);
    check(control(viewer, arrive).error().code() == pb::ERROR_CODE_NOT_PERMITTED && !active);
    check(!report(viewer) && !report(owner));
    check(control(owner, arrive).gamepad_status().attached() && active == 1 && report(owner));
    motors(1, 2);
    check(wakes == 1);
    grant.mutable_input_ownership()->set_owns_input(false);
    check(!control(owner, grant).input_ownership().owns_input() && !active);
    motors(3, 4);
    check(wakes == 1 && !report(owner));
    check(worker.feedback(arc::Clock::now(), [](auto, const auto &) { check(false); }) == Time::max());
    check(control(owner, arrive).error().code() == pb::ERROR_CODE_NOT_PERMITTED);
    grant.mutable_input_ownership()->set_owns_input(true);
    check(control(owner, grant).input_ownership().owns_input() && !report(owner));
    check(control(owner, arrive).gamepad_status().attached() && active == 1);
    worker.stop();
    motors(5, 6);
    check(!active && wakes == 1);
}
void input_batches() {
    Service s;
    Worker worker(7, s.key, s.access, s);
    auto open = [&](bool touch) {
        s.policy.set_touch_input(touch);
        auto id = worker.open(s.client.public_key(), s.policy, {});
        s.verify(worker, id);
        s.login(worker, id, "owner");
        worker.select_displays(id, std::array<uint8_t, 1>{1});
        return id;
    };
    auto send = [&](ConnectionId id, std::initializer_list<arc::Input> inputs) {
        auto command = s.next(id);
        for (auto record : inputs) {
            auto bytes = record.encode();
            command.mutable_input()->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }
        return s.send(worker, command).accepted();
    };
    arc::Input a{12, 1, 2, 0, 100, 200, 0, 0, 10};
    arc::Input b{12, 2, 3, 0, 300, 400, 0, 0, 11};
    arc::Input end{13, 0, 0, 0, 0, 0, 0, 0, 12};
    auto unsupported = open(false);
    check(!send(unsupported, {a, end}));
    worker.disconnect(unsupported, s.context.now);
    auto id = open(true);
    check(!send(id, {a, b, end}) && s.inputs.empty());
    using I = arc::Input;
    check(send(id, {{I::KeyDown, 0, 30}, {I::KeyUp, 0, 30}, {I::Text, 0, 0, 'a'}}));
    check(s.inputs.size() == 3);
    s.inputs.clear();
    check(send(id, {a, end}) && s.inputs == std::vector{a, end});
    worker.select_displays(id, std::array<uint8_t, 2>{1, 2});
    check(send(id, {a, b, end}) && send(id, {end}));
    check(s.inputs == std::vector{a, end, a, b, end, end});
    refused([&] { send(id, {a, b}); });
    check(!worker.running() && s.inputs.size() == 6);
}
struct Endpoint : DirectEndpoint {
    unsigned reads = 0, writes = 0, upgrades = 0, identities = 0, proofs = 0, cancellations = 0;
    uint64_t reading = 0;
    unsigned endings = 0;
    void read(ipc::Header header) override {
        reading = header.request();
        ++reads;
    }
    void write(ipc::Header, std::string) override { ++writes; }
    void upgraded() override { ++upgrades; }
    void identified() override { ++identities; }
    void verified() override { ++proofs; }
    void negotiating() override { throw std::runtime_error("unexpected negotiation"); }
    uint64_t ending() override {
        ++endings;
        return std::exchange(reading, 0);
    }
    void confirmed() override { throw std::runtime_error("unexpected confirmation"); }
    void cancel() noexcept override { ++cancellations; }
};
void departure_at_deadline() {
    using namespace std::chrono_literals;
    for (bool blocked_read : {false, true}) {
        Service s;
        Worker worker(7, s.key, s.access, s);
        auto link = std::make_shared<Endpoint>();
        auto id = worker.attach(link, s.policy, "127.0.0.1");
        auto command = s.next(id);
        command.mutable_upgraded();
        check(s.send(worker, command).accepted());
        command = s.next(id);
        command.mutable_identify()->set_public_key(s.client.public_key().encode());
        auto permit = s.send(worker, command).permit().negotiation();
        check(s.send(worker, s.proof(id, permit)).has_answer_signature());
        s.context.session_seconds = 120;
        s.login(worker, id, "owner");
        uint64_t pending = 0;
        if (blocked_read) {
            command = s.next(id);
            pending = command.header().request();
            command.mutable_direct_read();
            check(!worker.receive(arc::frame(command), s.context));
        }
        s.context.now += 120s;
        if (blocked_read)
            worker.expire(s.context);
        else {
            command = s.next(id);
            command.mutable_read_media();
            check(s.send(worker, command).departure() == ipc::TIME_LIMIT);
        }
        auto notices = worker.take_notices();
        check(notices.size() == 1 && notices[0].departure() == ipc::TIME_LIMIT &&
              notices[0].header().request() == pending);
        check(link->endings == 1 && !link->cancellations && s.released == std::vector{id});
        command = s.next(id);
        command.set_input("denied");
        check(s.send(worker, command).departure() == ipc::TIME_LIMIT && s.inputs.empty());
        command = s.next(id);
        command.set_direct_write(std::string(512, 'x'));
        check(!worker.receive(arc::frame(command), s.context) && link->writes == 1);
        command = s.next(id);
        command.set_direct_write("x");
        check(s.send(worker, command).has_closed() && link->cancellations == 1 && link->writes == 1);
        check(worker.running() && s.released == std::vector{id});
    }
}
void direct_contract() {
    for (unsigned test = 0; test < 10; ++test) {
        Service s;
        Worker worker(7, s.key, s.access, s);
        auto link = std::make_shared<Endpoint>();
        auto id = worker.attach(link, s.policy, "127.0.0.1");
        auto command = s.next(id);
        command.mutable_direct_read();
        check(!worker.receive(arc::frame(command), s.context) && link->reads == 1);
        command = s.next(id);
        command.set_direct_write(std::string(arc::ipc::plaintext_limit, 'x'));
        check(!worker.receive(arc::frame(command), s.context) && link->writes == 1);
        auto identify = [&] {
            auto request = s.next(id);
            request.mutable_identify()->set_public_key(s.client.public_key().encode());
            return request;
        };
        auto upgrade = [&] {
            auto request = s.next(id);
            request.mutable_upgraded();
            return request;
        };
        if (test >= 4)
            check(s.send(worker, upgrade()).accepted() && link->upgrades == 1);
        if (test >= 6)
            check(s.send(worker, identify()).permit().negotiation() == 1 && link->identities == 1);
        auto calls = s.signer->calls.load();
        command = s.next(id);
        switch (test) {
        case 0:
            command.set_direct_write("");
            break;
        case 1:
            command.set_direct_write(std::string(arc::ipc::plaintext_limit + 1, 'x'));
            break;
        case 2:
            command = identify();
            break;
        case 3:
            command = s.proof(id, 1);
            break;
        case 4:
            command = upgrade();
            break;
        case 5:
            command.mutable_identify()->set_public_key(std::string(129, 'x'));
            break;
        case 6:
            command = identify();
            break;
        case 7:
            command = s.proof(id, 2);
            break;
        case 8:
            command = s.proof(id, 1);
            command.mutable_answer()->set_peer_signature("invalid");
            break;
        case 9: {
            check(s.send(worker, s.proof(id, 1)).has_answer_signature());
            s.verify(worker, id);
            check(s.signer->calls == calls + 2 && link->proofs == 1);
            pb::ControlMessage wrong_version;
            wrong_version.mutable_hello()->set_protocol_major(arc::protocol_major + 1);
            command = s.next(id);
            command.set_control(wrong_version.SerializeAsString());
            check(s.send(worker, command).has_control());
            for (int i = 0; i < 2; ++i) {
                command = s.next(id);
                command.mutable_direct_read();
                check(s.send(worker, command).has_closed());
            }
            check(worker.running() && link->reads == 1 && link->cancellations == 1 &&
                  s.released == std::vector{id});
            continue;
        }
        }
        refused([&] { s.send(worker, command); });
        check(!worker.running() && s.signer->calls == calls && !link->proofs && link->cancellations == 1 &&
              link->writes == 1 && s.released.size() == (test >= 6 ? 1u : 0u));
    }
}
void media_negotiation() {
    for (int test = 0; test < 13; ++test) {
        Service s;
        s.policy.set_touch_input(true);
        s.policy.set_pen_input(true);
        Worker worker(7, s.key, s.access, s);
        auto id = worker.open(s.client.public_key(), s.policy, {});
        auto first = s.proof(worker, id);
        check(s.send(worker, first).has_answer_signature());
        const auto &prior = first.answer();
        auto calls = s.signer->calls.load();
        auto display = [&] {
            auto request = s.next(id);
            pb::ControlMessage message;
            message.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
            request.set_control(message.SerializeAsString());
            return s.send(worker, request).control();
        };
        check(!display().has_offer() && s.signer->calls == calls);
        s.login(worker, id, test == 12 ? "owner" : "viewer");
        check(s.client_hello.preferred_codec() == pb::CODEC_HEVC);
        auto report = [&](uint32_t index) {
            auto request = s.next(id);
            auto value = request.mutable_video_feedback();
            value->set_display(index);
            value->set_bitrate_kbps(1800);
            value->set_keyframe(true);
            return s.send(worker, request).accepted();
        };
        check(!report(0));
        auto reply = display();
        check(!report(0));
        check(reply.has_offer() && reply.offer().negotiation() == 2 && s.signer->calls == calls + 1);
        check(s.key.public_key().verify(
            Proof::description(Role::Host, "a=fingerprint:" + prior.local_fingerprint()),
            reply.offer().signature()));
        check(!worker.reserve_media(id, 1));
        auto command = s.next(id);
        auto proof = command.mutable_confirm();
        proof->set_negotiation(reply.offer().negotiation());
        proof->set_peer_fingerprint(prior.peer_fingerprint());
        proof->set_peer_signature(prior.peer_signature());
        switch (test) {
        case 0:
            check(s.send(worker, command).accepted() && worker.reserve_media(id, 1));
            check(!report(1) && !report(256) && report(0));
            check(s.feedback.size() == 1 && s.feedback.front().bitrate_kbps() == 1800 &&
                  s.feedback.front().keyframe());
            check(!s.click(worker, id, 0)); // A viewer may request repairs, never input.
            command.mutable_header()->set_request(++s.request);
            break;
        case 1:
            proof->set_negotiation(1);
            break;
        case 2:
            proof->set_peer_fingerprint(prior.local_fingerprint());
            proof->set_peer_signature(s.client.sign(
                Proof::description(Role::Client, "a=fingerprint:" + prior.local_fingerprint())));
            break;
        case 3:
            proof->set_peer_signature("invalid");
            break;
        case 4:
            *command.mutable_answer() = prior;
            command.mutable_answer()->set_negotiation(reply.offer().negotiation());
            break;
        case 5:
            s.send(worker, command);
            check(display().offer().negotiation() == 3);
            ++calls;
            command.mutable_header()->set_request(++s.request);
            break;
        case 6:
            command.mutable_read_media();
            break;
        case 12: {
            check(s.send(worker, command).accepted());
            worker.take_notices();
            worker.on_media([&](ConnectionId source, uint64_t request) { worker.media_ready(source, request); });
            auto read = [&] {
                auto request = s.next(id);
                request.mutable_read_media();
                return s.send(worker, request);
            };
            check(read().has_media());
            auto prior_wake = std::move(s.pending_media);
            check(read().has_media());
            prior_wake();
            check(worker.take_notices().empty());
            s.pending_media();
            s.pending_media();
            auto events = worker.take_notices();
            check(events.size() == 1 && events[0].has_media_ready() &&
                  events[0].header().connection() == id && !events[0].header().request());
            auto console = std::make_shared<Console>();
            worker.attach_console(console);
            worker.take_notices();
            using I = arc::Input;
            auto input = [&](std::initializer_list<I> records) {
                auto operation = s.next(id);
                for (auto record : records) {
                    auto bytes = record.encode();
                    operation.mutable_input()->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
                }
                return s.send(worker, operation).accepted();
            };
            check(input({{I::KeyDown, 0, 30}, {I::ButtonDown, 0, 1}, {I::PenMove, 0, 1, 0, 5, 6, 1},
                         {I::Touch, 0, 1}, {I::TouchFrame}}));
            pb::AgentEvent failed, started, statistics;
            auto &failure = *failed.mutable_error();
            failure.set_stream_id(s.stream_id + 1);
            worker.stream_event(*console, failed, s.context.now);
            started.mutable_stream_started()->set_stream_id(s.stream_id + 1);
            worker.stream_event(*console, started, s.context.now);
            check(!s.started && worker.take_notices().empty());
            started.mutable_stream_started()->set_stream_id(s.stream_id);
            worker.stream_event(*console, started, s.context.now);
            check(s.started == 1);
            failure.set_stream_id(s.stream_id);
            failure.set_code(pb::ERROR_CODE_ENCODER_FAILED);
            failure.set_message("encoder rejected a picture");
            Console old;
            auto &sample = *statistics.mutable_encoder_statistics();
            sample.set_stream_id(s.stream_id);
            sample.set_frames(81);
            worker.stream_event(old, statistics, s.context.now);
            sample.set_display(1);
            worker.stream_event(*console, statistics, s.context.now);
            check(worker.take_notices().empty());
            sample.set_display(0);
            worker.stream_event(*console, statistics, s.context.now);
            auto reports = worker.take_notices();
            pb::ControlMessage stats;
            check(reports.size() == 1 && reports.front().header().connection() == id &&
                  reports.front().control().messages_size() == 1 &&
                  stats.ParseFromString(reports.front().control().messages(0)) &&
                  stats.statistics().frame_rate() == 81);
            worker.stream_event(old, failed, s.context.now);
            failure.set_display(1);
            worker.stream_event(*console, failed, s.context.now);
            check(worker.take_notices().empty());
            failure.set_display(0);
            worker.stream_event(*console, failed, s.context.now);
            check(!input({{I::PointerMove}}) && !input({{I::ButtonDown, 0, 1}}) &&
                  !input({{I::PenMove}}) && !input({{I::Touch, 0, 1}, {I::TouchFrame}}));
            check(input({{I::KeyUp, 0, 30}, {I::ButtonUp, 0, 1}, {I::PenLeave}, {I::TouchFrame},
                         {I::ReleaseAll}}));
            check(s.inputs.size() == 10 && s.inputs[6].display == arc::max_displays);
            worker.stream_event(*console, failed, s.context.now);
            worker.stream_event(*console, statistics, s.context.now);
            auto errors = worker.take_notices();
            pb::ControlMessage reason;
            check(errors.size() == 1 && errors.front().header().connection() == id &&
                  errors.front().control().messages_size() == 1 &&
                  reason.ParseFromString(errors.front().control().messages(0)) &&
                  reason.error().code() == failure.code() && reason.error().message() == failure.message() &&
                  reason.error().displays_size() == 1 && reason.error().displays(0) == 0);
            check(worker.running() && read().has_media());
            s.media_end = MediaEnd::Overrun;
            check(read().media_failure() == ipc::MEDIA_OVERRUN && worker.running());
            s.media_end.reset();
            check(read().has_media());
            check(display().offer().negotiation() == 3);
            worker.stream_event(*console, failed, s.context.now);
            worker.stream_event(*console, started, s.context.now);
            worker.stream_event(*console, statistics, s.context.now);
            check(s.started == 1 && worker.take_notices().empty() && s.click(worker, id, 0));
            s.pending_media();
            check(worker.take_notices().empty());
            worker.disconnect(id, s.context.now);
            s.pending_media();
            check(worker.take_notices().empty());
            continue;
        }
        default: {
            check(s.send(worker, command).accepted());
            auto frame = std::make_shared<arc::ipc::Frame>();
            frame->kind = test == 8 ? arc::ipc::Kind::Audio : arc::ipc::Kind::Video;
            frame->display = test == 7 ? 1 : 0;
            frame->stream_id = s.stream_id;
            frame->data.resize(test == 9 ? Worker::media_window + 1 : arc::ipc::media_chunk_limit + 5);
            s.sample = frame;
            command = s.next(id);
            command.mutable_read_media();
            if (test >= 10) {
                auto first = s.send(worker, command);
                check(first.media().payload().size() == arc::ipc::media_chunk_limit);
                if (test == 11) {
                    command = s.next(id);
                    command.mutable_read_media();
                    auto last = s.send(worker, command);
                    check(last.media().payload().size() == 5 &&
                          last.media().offset() == arc::ipc::media_chunk_limit);
                }
                command = s.next(id);
                command.set_media_consumed(test == 10 ? frame->data.size() : 1);
            }
            break;
        }
        }
        refused([&] { s.send(worker, command); });
        check(!worker.running() && s.signer->calls == calls + 1 && s.released == std::vector{id});
    }
}
void signer_loss() {
    Service s;
    Worker worker(7, s.key, s.access, s);
    auto id = worker.open(s.client.public_key(), s.policy, {});
    s.verify(worker, id);
    s.login(worker, id, "owner");
    auto command = s.proof(worker, id);
    auto calls = s.signer->calls.load();
    s.signer->fail = true;
    try {
        s.send(worker, command);
    } catch (const std::runtime_error &) {
        check(s.signer->calls == calls + 1);
        check(!worker.running() && s.released == std::vector{id});
        return;
    }
    throw std::runtime_error("renegotiation accepted with unavailable signer");
}
// One capture serves both viewers. The first can move it to another monitor
// on the negotiated track. The second follows when its session asks again.
struct SharedCapture : Service {
    using Record = arc::ipc::Frame;
    struct alignas(arc::ipc::Header) Mapping {
        std::array<uint8_t, sizeof(arc::ipc::Header) + 512 * 1024> bytes{};
    };
    std::unique_ptr<Mapping> mapping = std::make_unique<Mapping>();
    arc::ipc::Ring agent = arc::ipc::Ring::initialize(mapping->bytes),
                   ring = arc::ipc::Ring::attach(mapping->bytes);
    AgentMedia source;
    ConnectionId lead = 0, follower = 0;
    void capture(uint64_t stream, size_t bytes = 1) {
        Record record{arc::ipc::Kind::Video, 0, true, 1, stream, stream, stream,
                      std::vector<uint8_t>(bytes, uint8_t(stream)), stream};
        check(agent.push(record) == arc::ipc::WriteResult::Written);
    }
    void deliver() {
        while (auto record = ring.pop())
            source.publish(std::move(*record));
    }
    ServiceResponse layout() const {
        pb::ControlMessage status;
        status.mutable_display_status()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        return {{std::move(status)}, {}, 1, {}, stream_id};
    }
    ServiceResponse dispatch(ConnectionId id, pb::ControlMessage command) override {
        check(command.has_display_request());
        const bool change = id == lead;
        if (!lead)
            lead = id;
        else if (!change)
            follower = id;
        if (id == lead)
            ++stream_id;
        auto response = layout();
        if (change)
            layout_updates.insert(follower);
        else
            response.media = source.attach(1, false);
        return response;
    }
    ServiceResponse reselect(ConnectionId) override { return layout(); }
    ipc::Controls select(Worker &worker, ConnectionId id) {
        auto command = next(id);
        pb::ControlMessage message;
        message.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        command.set_control(message.SerializeAsString());
        return send(worker, command).control();
    }
    void join(Worker &worker, const Device &device, std::string name) {
        auto id = worker.open(device.public_key(), policy, {});
        auto first = proof(id, worker.permit_answer(id), device);
        check(send(worker, first).has_answer_signature());
        login(worker, id, std::move(name));
        auto reply = select(worker, id);
        auto command = next(id);
        auto confirm = command.mutable_confirm();
        confirm->set_negotiation(reply.offer().negotiation());
        confirm->set_peer_fingerprint(first.answer().peer_fingerprint());
        confirm->set_peer_signature(first.answer().peer_signature());
        check(send(worker, command).accepted());
    }
    void follow(Worker &worker) {
        auto command = next(follower);
        command.mutable_resume_display();
        check(send(worker, command).control().messages_size() == 1);
    }
    auto chunk(Worker &worker, ConnectionId id) {
        auto command = next(id);
        command.mutable_read_media();
        return send(worker, command).media();
    }
    void consumed(Worker &worker, ConnectionId id, uint32_t bytes) {
        auto command = next(id);
        command.set_media_consumed(bytes);
        check(send(worker, command).accepted());
    }
    // The stream of the next small picture. Zero when none is ready.
    uint64_t picture(Worker &worker, ConnectionId id) {
        auto media = chunk(worker, id);
        if (media.total())
            consumed(worker, id, media.total());
        return media.capture_us();
    }
};
void stream_changes() {
    for (bool late : {false, true}) {
        SharedCapture s;
        Worker worker(7, s.key, s.access, s);
        s.join(worker, s.client, "owner");
        s.join(worker, Device::generate(), "viewer");
        // The agent writes this record before it handles the next start. The
        // service can read it before or after the viewers have moved.
        s.capture(1);
        if (!late)
            s.deliver();
        check(!s.select(worker, s.lead).has_offer());
        s.follow(worker);
        s.deliver();
        check(!s.picture(worker, s.lead));
        check(!s.picture(worker, s.follower));
        s.capture(2);
        s.deliver();
        for (auto id : {s.lead, s.follower})
            check(s.picture(worker, id) == 2 && !s.picture(worker, id));
    }
    // A record already on its way to a follower stays complete.
    SharedCapture s;
    Worker worker(7, s.key, s.access, s);
    s.join(worker, s.client, "owner");
    s.join(worker, Device::generate(), "viewer");
    const auto size = arc::ipc::media_chunk_limit + 5;
    s.capture(1, size);
    s.capture(1);
    s.deliver();
    check(s.chunk(worker, s.follower).payload().size() == arc::ipc::media_chunk_limit);
    s.select(worker, s.lead);
    auto rest = s.chunk(worker, s.follower);
    check(rest.offset() == arc::ipc::media_chunk_limit && rest.payload().size() == 5);
    s.consumed(worker, s.follower, uint32_t(size));
    s.follow(worker);
    s.capture(2);
    s.deliver();
    for (auto id : {s.lead, s.follower})
        check(s.picture(worker, id) == 2 && !s.picture(worker, id));
}
auto settings(std::string url) {
    return std::make_shared<BrokerState>(std::move(url));
}
void broker_attempts() {
    Service s;
    Worker worker(7, s.key, s.access, s);
    const auto calls = s.signer->calls.load(); // Device creation proves possession once.
    const std::string origin = "https://broker.test:8443";
    const std::string pin = "#sha256=" + std::string(64, 'a');
    auto start = [&] {
        worker.set_broker(settings("https://Broker.test:8443/" + pin), "Fixture");
        auto events = worker.take_notices();
        check(events.size() == 1 && events[0].broker_open().url() == origin + pin);
        auto &header = events[0].header();
        check(header.generation() == 7 && !header.request() && header.connection());
        return header.connection();
    };
    auto challenge = [&](ConnectionId id) {
        auto request = s.next(id);
        auto proof = request.mutable_broker_challenge();
        proof->set_role(ipc::BrokerChallenge::HOST);
        proof->set_protocol_major(arc::protocol_major);
        proof->set_origin(origin);
        proof->set_nonce(arc::broker::challenge());
        return request;
    };
    worker.set_broker(settings("http://broker.test"), "Fixture");
    worker.set_broker(settings("https://[bad-address]"), "Fixture");
    check(worker.take_notices().empty());
    for (int fault = 0; fault < 6; ++fault) {
        auto command = challenge(start());
        auto proof = command.mutable_broker_challenge();
        switch (fault) {
        case 0:
            proof->set_role(ipc::BrokerChallenge::CLIENT);
            break;
        case 1:
            proof->set_protocol_major(arc::protocol_major + 1);
            break;
        case 2:
            proof->set_origin("https://broker.test");
            break;
        case 3:
            proof->set_nonce("short");
            break;
        case 4:
            proof->set_nonce(std::string(43, '!') + "=");
            break;
        case 5:
            command.mutable_identify()->set_public_key(s.client.public_key().encode());
            break;
        }
        check(s.send(worker, command).has_closed() && worker.running() && s.signer->calls == calls);
    }
    auto old = start();
    worker.set_broker(settings(origin), "Replacement");
    auto events = worker.take_notices();
    check(events.size() == 2 && events[0].has_closed() && events[0].header().connection() == old);
    auto id = events[1].header().connection();
    check(id > old && events[1].has_broker_open());
    check(s.send(worker, challenge(old)).has_closed() && s.signer->calls == calls);
    auto command = challenge(id);
    auto auth = s.send(worker, command);
    check(auth.has_broker_authentication() && s.signer->calls == calls + 1);
    auto response = arc::wire::parse(arc::wire::Link::ToBroker, auth.broker_authentication());
    check(response.at("type") == "authenticate" && response.at("name") == "Replacement" &&
          response.at("platform") == "windows" && response.at("key") == s.key.public_key().encode() &&
          response.at("protocol_major") == arc::protocol_major);
    auto nonce = arc::broker::decode_nonce(command.broker_challenge().nonce());
    check(s.key.public_key().verify(Proof::broker(origin, nonce), response.at("signature").get<std::string>()));
    check(s.send(worker, challenge(id)).has_closed() && s.signer->calls == calls + 1);

    id = start();
    worker.set_broker(settings({}), {});
    events = worker.take_notices();
    check(events.size() == 1 && events[0].has_closed() && events[0].header().connection() == id);
    check(s.send(worker, challenge(id)).has_closed() && s.signer->calls == calls + 1);
    s.signer->fail = true;
    check(s.send(worker, challenge(start())).has_closed() && worker.running() && s.signer->calls == calls + 2);
    s.signer->fail = false;
    auto stale = challenge(start());
    stale.mutable_header()->set_generation(6);
    refused([&] { s.send(worker, stale); });
    check(!worker.running() && s.signer->calls == calls + 2);
}
void broker_reconfiguration() {
    Shared f;
    auto &s = f.service;
    auto &worker = f.worker;
    const std::string url = "https://broker.test";
    worker.set_broker(settings(url), "Fixture");
    auto link = worker.take_notices().at(0).header().connection();
    unsigned sequence = 0;
    auto open = [&] {
        return worker.open(s.client.public_key(), s.policy, {}, BrokerSession{link, std::to_string(++sequence)});
    };
    refused(open);
    auto request = s.next(link);
    auto challenge = request.mutable_broker_challenge();
    challenge->set_role(ipc::BrokerChallenge::HOST);
    challenge->set_protocol_major(arc::protocol_major);
    challenge->set_origin(url);
    challenge->set_nonce(arc::broker::challenge());
    check(s.send(worker, request).has_broker_authentication());
    auto welcome = s.next(link);
    welcome.mutable_broker_event()->set_kind(ipc::BrokerEvent::WELCOME);
    welcome.mutable_broker_event()->set_device_id("fixture");
    check(s.send(worker, welcome).has_broker_snapshot());
    auto lost = [&](bool via_broker) {
        auto key = Device::generate();
        auto id = worker.open(key.public_key(), s.policy, {}, via_broker ? std::optional(BrokerSession{link, "lost"}) : std::nullopt);
        s.verify(worker, id, key);
        pb::ControlMessage hello, resume;
        hello.mutable_hello()->set_protocol_major(arc::protocol_major);
        check(f.control(id, hello).size() == 2);
        auto result = f.login(id, "owner");
        resume.mutable_sign_in()->set_resume_token(result.at(0).sign_in_result().resume_token());
        worker.disconnect(id, s.context.now);
        return [&, key, resume] {
            auto joined = f.control(f.connect(key), resume);
            return joined.at(0).sign_in_result();
        };
    };
    auto guest = worker.open(s.client.public_key(), s.policy, {}, BrokerSession{link, "guest", "Broker name"});
    s.verify(worker, guest);
    pb::ControlMessage greeting, approval;
    greeting.mutable_hello()->set_protocol_major(arc::protocol_major);
    check(f.control(guest, greeting).size() == 2);
    approval.mutable_sign_in()->mutable_attended()->set_requester_name("Unverified");
    check(f.control(guest, approval).empty() && s.requester == "Broker name");
    check(worker.answer(s.prompts.back(), Allow{"owner", false}, s.context));
    auto roster = worker.take_notices();
    check(std::ranges::any_of(roster, [](auto &message) {
        return message.has_broker_presence() && message.broker_presence().users_size() == 1 &&
               message.broker_presence().users(0) == "Broker name";
    }));
    worker.disconnect(guest, s.context.now);
    auto lost_broker = lost(true);
    auto lost_direct = lost(false);
    s.released.clear();
    auto brokered = open();
    s.verify(worker, brokered);
    pb::ControlMessage hello, resume;
    hello.mutable_hello()->set_protocol_major(arc::protocol_major);
    check(f.control(brokered, hello).size() == 2);
    auto login = f.login(brokered, "owner");
    resume.mutable_sign_in()->set_resume_token(login.at(0).sign_in_result().resume_token());
    auto pending = open();
    auto direct = f.connect(s.client);
    worker.take_notices();
    worker.disconnect(link, arc::Clock::now());
    check(s.released.empty() && worker.take_notices().empty());
    refused(open);
    worker.set_broker(settings(url), "New enrollment");
    auto events = worker.take_notices();
    std::set<ConnectionId> closed;
    for (auto &event : events)
        if (event.has_departure()) {
            check(event.departure() == ipc::BROKER_ACCOUNT_CHANGED);
            closed.insert(event.header().connection());
        }
    check(closed == std::set<ConnectionId>{brokered, pending} && events.back().has_broker_open());
    check(s.send(worker, s.next(brokered)).has_closed());
    check(f.control(direct, resume).at(0).sign_in_result().failure() == pb::SIGN_IN_FAILURE_RESUME_EXPIRED);
    check(f.login(direct, "owner").at(0).sign_in_result().success());
    check(lost_broker().failure() == pb::SIGN_IN_FAILURE_RESUME_EXPIRED);
    check(lost_direct().success());
}
void broker_lifecycle() {
    using namespace std::chrono_literals;
    Service s;
    auto &now = s.context.now;
    const std::string url = "https://broker.test";
    auto state = std::make_shared<BrokerState>(url, "", "previous-id", false);
    Worker worker(7, s.key, s.access, s);
    auto opening = [&](Worker &w) {
        auto events = w.take_notices();
        check(events.size() == 1 && events[0].has_broker_open());
        return events[0].header().connection();
    };
    worker.start_broker(state, "Fixture");
    auto link = opening(worker);
    auto event = [&](ipc::BrokerEvent::Kind kind) {
        auto request = s.next(link);
        request.mutable_broker_event()->set_kind(kind);
        request.mutable_broker_event()->set_device_id("fixture");
        return s.send(worker, request);
    };
    auto authenticate = [&] {
        auto request = s.next(link);
        auto challenge = request.mutable_broker_challenge();
        challenge->set_role(ipc::BrokerChallenge::HOST);
        challenge->set_protocol_major(arc::protocol_major);
        challenge->set_origin(url);
        challenge->set_nonce(arc::broker::challenge());
        check(s.send(worker, request).has_broker_authentication());
    };
    auto lose = [&](auto delay) {
        auto close = s.next(link);
        close.mutable_close();
        check(s.send(worker, close).has_closed());
        check(state->status().phase == BrokerStatus::Waiting && state->status().retry == now + delay &&
              worker.deadline() == now + delay);
        now += delay - 1ms;
        worker.expire(s.context);
        check(worker.take_notices().empty());
        now += 1ms;
        worker.expire(s.context);
        auto next = opening(worker);
        check(next > link && state->status().phase == BrokerStatus::Connecting);
        link = next;
    };
    check(event(ipc::BrokerEvent::PROXY).has_closed());
    check(state->status().phase == BrokerStatus::Waiting && state->status().reason.starts_with("Proxy"));
    now += 1s;
    worker.expire(s.context);
    link = opening(worker);
    authenticate();
    check(event(ipc::BrokerEvent::WELCOME).has_broker_snapshot());
    now += 60s;
    for (auto delay : {1s, 2s, 4s, 8s, 16s, 32s, 60s, 60s})
        lose(delay);
    authenticate();
    check(event(ipc::BrokerEvent::WELCOME).broker_snapshot().presence().count() == 0);
    s.context.policy = &s.policy;
    auto admit = [&](std::string hello, std::string signature) {
        auto proof = s.proof(link, 1).answer();
        auto request = s.next(link);
        auto offer = request.mutable_broker_admit();
        offer->set_protocol_major(arc::protocol_major);
        offer->set_session_id("resume-id");
        offer->set_client_key(s.client.public_key().encode());
        offer->set_hello_key(hello);
        offer->set_fingerprint(proof.peer_fingerprint());
        offer->set_signature(signature.empty() ? proof.peer_signature() : signature);
        return s.send(worker, request);
    };
    auto key = s.client.public_key().encode();
    check(!admit(Device::generate().public_key().encode(), {}).has_broker_accepted());
    check(!admit(key, "bad signature").has_broker_accepted());
    auto decision = admit(key, {}).broker_accepted();
    auto session = decision.connection();
    check(session > link && !admit(key, {}).has_broker_accepted());
    check(s.send(worker, s.proof(session, decision.negotiation())).has_answer_signature());
    s.login(worker, session, "owner");
    worker.select_displays(session, std::array<uint8_t, 1>{1});
    auto updates = worker.take_notices();
    check(std::ranges::any_of(updates, [](auto &message) {
        return message.has_broker_presence() && message.broker_presence().count() == 1 &&
               !message.broker_presence().users_size();
    }));
    now += 60s;
    lose(1s);
    check(s.released.empty() && s.click(worker, session, 1));
    authenticate();
    auto snapshot = event(ipc::BrokerEvent::WELCOME).broker_snapshot();
    check(snapshot.session_ids_size() == 1 && snapshot.session_ids(0) == "resume-id" &&
          !snapshot.presence().users_size() && snapshot.presence().count() == 1 &&
          state->status().phase == BrokerStatus::Connected);
    lose(2s);
    authenticate();
    check(event(ipc::BrokerEvent::UNKNOWN_DEVICE).has_closed());
    check(worker.deadline() == Time::max() && state->status().phase == BrokerStatus::Stopped &&
          !state->status().reason.empty());
    worker.stop();
    Worker restarted(8, s.key, s.access, s);
    restarted.start_broker(state, "Fixture");
    check(restarted.take_notices().empty());
    state = settings(url);
    restarted.set_broker(state, "Fixture");
    auto id = opening(restarted);
    restarted.disconnect(id, now);
    check(restarted.deadline() == now + 1s);
    restarted.set_broker(settings("invalid"), "Fixture");
    now += 61s;
    restarted.expire(s.context);
    check(restarted.deadline() == Time::max() && restarted.take_notices().empty());
    auto invalid = std::make_shared<BrokerState>(url, "socks://fixture");
    restarted.set_broker(invalid, "Fixture");
    check(invalid->status().phase == BrokerStatus::Stopped && restarted.take_notices().empty());
    auto oversized = std::make_shared<BrokerState>(url, std::string(65537, 'x'));
    restarted.set_broker(oversized, "Fixture");
    check(oversized->status().phase == BrokerStatus::Stopped && restarted.take_notices().empty());
    restarted.set_broker(state = settings(url), "Fixture");
    opening(restarted);
    restarted.stop();
    Worker fresh(9, s.key, s.access, s);
    fresh.start_broker(state, "Fixture");
    fresh.disconnect(opening(fresh), now);
    fresh.shutdown_clients();
    now += 2s;
    fresh.expire(s.context);
    check(fresh.take_notices().empty() && fresh.deadline() == Time::max());
    fresh.set_broker(settings(url), "Fixture");
    auto active = opening(fresh);
    fresh.shutdown_clients();
    auto stopped = fresh.take_notices();
    check(stopped.size() == 1 && stopped[0].has_closed() && stopped[0].header().connection() == active);
}
void faults() {
    for (int test = 0; test < 10; ++test) {
        Service s;
        Worker worker(7, s.key, s.access, s);
        auto id = worker.open(s.client.public_key(), s.policy, {});
        auto command = s.proof(worker, id);
        switch (test) {
        case 0:
            command.mutable_header()->set_version(2);
            break;
        case 1:
            command.mutable_header()->set_connection(id + 1);
            break;
        case 2:
            command.mutable_answer()->set_negotiation(0);
            break;
        case 3:
            command.mutable_answer()->set_peer_signature(Device::generate().sign(
                Proof::description(Role::Client, "a=fingerprint:" + command.answer().peer_fingerprint())));
            break;
        case 4:
            command.mutable_answer()->set_local_fingerprint("sha-256 01\r\na=fingerprint:bad");
            break;
        case 5:
            s.send(worker, command);
            break;
        case 6:
            s.send(worker, command);
            command.mutable_header()->set_request(++s.request);
            break;
        case 7:
            command.set_input("unauthorized");
            break;
        case 8:
            s.send(worker, command);
            command = s.next(id);
            command.set_media_consumed(1);
            break;
        case 9:
            command.clear_operation();
            break;
        }
        auto calls = s.signer->calls.load();
        refused([&] { s.send(worker, command); });
        check(s.signer->calls == calls);
        check(!worker.running() && s.released == std::vector{id} && s.inputs.empty());
    }
    Service s;
    Worker worker(7, s.key, s.access, s);
    auto id = worker.open(s.client.public_key(), s.policy, {});
    auto command = s.proof(worker, id);
    auto result = s.send(worker, command);
    *result.mutable_header() = s.next(id).header();
    refused([&] { worker.receive(arc::frame(result), s.context); });
    check(!worker.running());
}
} // namespace
int main() try {
    lifecycle();
    shared_session();
    console_sign_in();
    approvals();
    remove_access();
    session_limits();
    agent_commands();
    helper_session();
    file_outcomes();
    shared_sound();
    pointer_messages();
    clipboard_owner();
    microphone_permissions();
    gamepad_permissions();
    input_batches();
    direct_contract();
    departure_at_deadline();
    media_negotiation();
    stream_changes();
    broker_attempts();
    broker_reconfiguration();
    broker_lifecycle();
    faults();
    signer_loss();
    std::cout << "Service proof, input ownership, credits and worker restart passed\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
