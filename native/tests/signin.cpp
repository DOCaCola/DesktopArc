// SPDX-License-Identifier: MPL-2.0
#include "signin.hpp"
#include <iostream>
#include <source_location>
using namespace arc::host;
using namespace desktoparc::v1;
using namespace std::chrono_literals;
using arc::identity::Device;
using arc::identity::Proof;

static void check(bool result, std::source_location where = std::source_location::current()) {
    if (!result)
        throw std::runtime_error("host sign-in test at line " + std::to_string(where.line()));
}
ControlMessage response(const Actions &result, size_t i = 0) {
    return std::get<ControlMessage>(result.at(i));
}
struct TestHost {
    Device host = Device::generate(), client = Device::generate();
    Fingerprint key = host.public_key().fingerprint(), id = client.public_key().fingerprint();
    Context ctx{Time{} + 1h, 123};
    unsigned requests = 0;
    Access access{[this](std::string_view user, std::string_view password) -> std::variant<Account, Failure> {
        ++requests;
        if (user == "demo" && password == "test-only")
            return Account{"demo", ROLE_OWNER};
        return Failure{SIGN_IN_FAILURE_WRONG_CREDENTIALS, "invalid account"};
    }};
    Hello config;
    TestHost() {
        config.set_device_name("Host");
        config.set_gamepad_input(true);
        config.add_sign_in_methods(SIGN_IN_METHOD_HOST_ACCOUNT);
        config.add_sign_in_methods(SIGN_IN_METHOD_PAIRED_DEVICE);
        config.add_sign_in_methods(SIGN_IN_METHOD_ATTENDED_APPROVAL);
    }
    Session start(const Device &who, std::optional<std::string> address = {}) {
        return Session(access, config, {"device-mac"}, key, who.public_key(), address);
    }
    std::string hello(Session &session) {
        ControlMessage hello;
        hello.mutable_hello()->set_device_name("Client");
        hello.mutable_hello()->set_protocol_major(arc::protocol_major);
        auto result = session.handle(hello, ctx);
        check(response(result).hello().device_name() == "Host");
        auto challenge = response(result, 1).sign_in_challenge().challenge();
        check(challenge.size() == 32);
        return challenge;
    }
    ControlMessage login() {
        ControlMessage m;
        auto account = m.mutable_sign_in()->mutable_host_account();
        account->set_user_name("demo");
        account->set_password("test-only");
        account->set_pair_device(true);
        return m;
    }
    ControlMessage resume(std::string token) {
        ControlMessage m;
        m.mutable_sign_in()->set_resume_token(token);
        return m;
    }
    void paired() {
        auto s = start(client);
        check(response(s.handle(login(), ctx)).error().code() == ERROR_CODE_NOT_SIGNED_IN);
        auto old = hello(s);
        auto signed_in = s.handle(login(), ctx);
        auto result = response(signed_in).sign_in_result();
        check(result.success() && result.role() == ROLE_OWNER && result.mac_addresses(0) == "device-mac" &&
              s.controls());
        check(response(signed_in, 1).input_ownership().owns_input());
        check(std::get<SignedIn>(signed_in.at(2)).method == SignIn::kHostAccount);
        check(access.paired(id)->account.name == "demo");
        s.finish(ctx.now);
        auto original = access.serialize();
        access.revoke(id);
        check(!access.paired(id));
        access.restore(original);
        check(access.paired(id)->paired_at == 123 && access.paired(id)->name == "Client");
        auto invalid = original;
        invalid.replace(invalid.find("\"role\": 1"), 9, "\"role\": 300");
        bool rejected = false;
        try {
            access.restore(invalid);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        check(rejected && access.serialize() == original);
        auto next = start(client);
        auto nonce = hello(next);
        check(old != nonce);
        ControlMessage proof;
        auto sign = [&](auto &signer, std::string challenge) {
            auto sig = signer.sign_der(Proof::challenge(key, challenge));
            proof.mutable_sign_in()->mutable_paired_device()->set_signature(sig);
            return response(next.handle(proof, ctx)).sign_in_result();
        };
        check(sign(client, old).failure() == SIGN_IN_FAILURE_NOT_PAIRED);
        check(sign(host, nonce).failure() == SIGN_IN_FAILURE_NOT_PAIRED);
        check(sign(client, nonce).success() && next.controls());
        check(requests == 1);
        ControlMessage request;
        request.mutable_log_request();
        check(std::holds_alternative<LogsRead>(next.handle(request, ctx).front()));
        request.mutable_gamepad_arrived()->set_index(4);
        check(response(next.handle(request, ctx)).error().code() == ERROR_CODE_INVALID_MESSAGE);
        auto release = next.input(false);
        check(std::holds_alternative<InputReleased>(release.at(1)) && !next.controls());
        request.mutable_microphone()->set_on(true);
        check(response(next.handle(request, ctx)).error().code() == ERROR_CODE_NOT_PERMITTED);
        request.mutable_input_ownership()->set_owns_input(true);
        ctx.input_available = false;
        check(!response(next.handle(request, ctx)).input_ownership().owns_input());
        ctx.input_available = true;
        check(response(next.handle(request, ctx)).input_ownership().owns_input());
        request.mutable_remove_access();
        next.handle(request, ctx);
        check(next.stage() == Stage::Ended && !access.paired(id) && !next.controls());
    }
    void reconnect() {
        auto first = start(client);
        auto start_time = ctx.now;
        hello(first);
        auto token = response(first.handle(login(), ctx)).sign_in_result().resume_token();
        check(token.size() == 43 && token.find_first_of("+/=") == token.npos && !access.pending(ctx.now));
        ctx.now += 45min;
        first.finish(ctx.now);
        check(access.pending(ctx.now));
        auto second = start(client);
        hello(second);
        ctx.in_use = true;
        ctx.now += 60s;
        auto success = second.handle(resume(token), ctx);
        check(std::get<SignedIn>(success.at(2)).start == start_time);
        auto token2 = response(success).sign_in_result().resume_token();
        check(token2 != token && !access.pending(ctx.now));
        auto third = start(client);
        hello(third);
        check(response(third.handle(resume(token), ctx)).sign_in_result().failure() ==
              SIGN_IN_FAILURE_RESUME_EXPIRED);
        second.finish(ctx.now);
        ctx.now += 60001ms;
        check(!access.pending(ctx.now));
        check(response(third.handle(resume(token2), ctx)).sign_in_result().failure() ==
              SIGN_IN_FAILURE_RESUME_EXPIRED);
        check(response(third.handle(login(), ctx)).sign_in_result().failure() ==
              SIGN_IN_FAILURE_COMPUTER_IN_USE);
        ctx.in_use = false;
        auto token3 = response(third.handle(login(), ctx)).sign_in_result().resume_token();
        third.finish(ctx.now);
        auto stranger = start(host);
        hello(stranger);
        check(response(stranger.handle(resume(token3), ctx)).sign_in_result().failure() ==
              SIGN_IN_FAILURE_RESUME_EXPIRED);
        auto fourth = start(client);
        hello(fourth);
        check(!response(fourth.handle(resume(token3), ctx)).sign_in_result().success());
        access.purge(ctx.now);
    }
    void attended() {
        auto s = start(client);
        hello(s);
        ControlMessage request;
        auto attended = request.mutable_sign_in()->mutable_attended();
        attended->set_requester_name("Guest");
        attended->set_control(false);
        auto approval = std::get<Approval>(s.handle(request, ctx).at(0));
        check(approval.requester == "Guest" && approval.device == "Client" && approval.key == id &&
              !approval.control);
        ctx.now += 60s;
        check(response(s.answer(Allow{"demo", true}, ctx)).sign_in_result().failure() ==
              SIGN_IN_FAILURE_NOT_ANSWERED);
        for (int i = 0; i < 6; ++i) {
            s.handle(request, ctx);
            check(response(s.answer(Deny::Busy, ctx)).sign_in_result().failure() == SIGN_IN_FAILURE_BUSY);
        }
        s.handle(request, ctx);
        check(response(s.answer(Allow{"demo", true}, ctx)).sign_in_result().role() == ROLE_VIEWER);
        check(!s.controls() && s.answer(Deny::Declined, ctx).empty());
        s.input(true);
        check(!s.controls());
        request.mutable_log_request();
        check(response(s.handle(request, ctx)).error().code() == ERROR_CODE_NOT_PERMITTED);
        request.mutable_secure_attention();
        check(response(s.handle(request, ctx)).error().code() == ERROR_CODE_NOT_PERMITTED);
        request.mutable_gamepad_arrived();
        check(response(s.handle(request, ctx)).error().code() == ERROR_CODE_NOT_PERMITTED);
        request.mutable_display_request();
        check(std::holds_alternative<Dispatch>(s.handle(request, ctx).front()));
        s.finish(ctx.now);
        auto controller = start(client);
        hello(controller);
        request.mutable_sign_in()->mutable_attended()->set_control(true);
        controller.handle(request, ctx);
        check(response(controller.answer(Allow{"demo", true}, ctx)).sign_in_result().role() ==
              ROLE_CONTROLLER);
        check(controller.controls());
        controller.finish(ctx.now);
    }
    void limits() {
        auto s = start(client, "192.0.2.1");
        hello(s);
        auto invalid = login();
        invalid.mutable_sign_in()->mutable_host_account()->clear_password();
        for (unsigned i = 1; i <= 5; ++i) {
            auto result = response(s.handle(invalid, ctx)).sign_in_result();
            check(result.failure() == SIGN_IN_FAILURE_EMPTY_PASSWORD &&
                  result.retry_after_seconds() == (i == 5 ? 300 : 0));
        }
        auto by_address = start(host, "192.0.2.1");
        auto by_device = start(client, "192.0.2.2");
        for (auto session : {&by_address, &by_device}) {
            hello(*session);
            check(response(session->handle(login(), ctx)).sign_in_result().failure() ==
                  SIGN_IN_FAILURE_TOO_MANY_ATTEMPTS);
        }
        check(!requests);
        ctx.now += 5min;
        access.purge(ctx.now);
        check(response(s.handle(login(), ctx)).sign_in_result().success());
        s.finish(ctx.now);
        config.clear_sign_in_methods();
        auto disabled = start(client);
        hello(disabled);
        check(response(disabled.handle(login(), ctx)).sign_in_result().failure() ==
              SIGN_IN_FAILURE_METHOD_DISABLED);
        auto incompatible = start(client);
        ControlMessage packet;
        packet.mutable_hello()->set_protocol_major(arc::protocol_major + 1);
        check(std::get<End>(incompatible.handle(packet, ctx).at(0)).report.update_side() == "host");
        check(incompatible.stage() == Stage::Ended);
    }
};
static void persistence() {
    const auto id = Device::generate().public_key().fingerprint();
    std::string file;
    bool writable = true;
    Access access({}, [&](std::string_view contents) {
        if (!writable)
            throw std::runtime_error("write denied");
        file = contents;
    });
    access.pair(id, {{"owner", ROLE_OWNER}, "desktop", 123});
    Access restored({});
    restored.restore(file);
    check(restored.paired(id) && restored.paired(id)->account.role == ROLE_OWNER);
    writable = false;
    auto rejected = [&](auto change) {
        try {
            change();
        } catch (const std::runtime_error &) {
            check(access.serialize() == file && access.paired(id)->account.role == ROLE_OWNER);
            return;
        }
        check(false);
    };
    rejected([&] { access.revoke(id); });
    rejected([&] { access.pair(id, {{"other", ROLE_VIEWER}, "test", 456}); });
    writable = true;
    access.revoke(id);
    restored.restore(file);
    check(!restored.paired(id));
}
int main() {
    persistence();
    TestHost{}.paired();
    TestHost{}.reconnect();
    TestHost{}.attended();
    TestHost{}.limits();
}
