// SPDX-License-Identifier: MPL-2.0
#include "enrollment.hpp"
#include "host_dial.hpp"
#include "session.hpp"
#include "broker_failure.hpp"

namespace arc::broker {
namespace {
using namespace std::chrono_literals;
using namespace desktoparc::worker::v1;
using Result = EnrollmentResult;

uint32_t seconds(const Json &value) {
    if (!value.is_number_unsigned() || value > UINT32_MAX)
        throw std::invalid_argument("invalid broker duration");
    return value.get<uint32_t>();
}

// Only the fields of the expected response cross into the host service.
// In particular, never reflect a server's error text or a raw reply.
Result exchange_post(HostDial &dial, const EnrollmentPost &request) {
    Result result;
    auto body = Json::parse(request.body());
    if (request.operation() == EnrollmentPost::AUTHORIZE) {
        auto reply = dial.post(authorize_path, body);
        auto code = result.mutable_code();
        code->set_device_code(reply.at("device_code").get<std::string>());
        code->set_user_code(reply.at("user_code").get<std::string>());
        code->set_verification_uri(reply.at("verification_uri").get<std::string>());
        code->set_verification_uri_complete(reply.at("verification_uri_complete").get<std::string>());
        code->set_interval(seconds(reply.at("interval")));
        code->set_expires_in(seconds(reply.at("expires_in")));
    } else {
        if (request.operation() != EnrollmentPost::POLL && request.operation() != EnrollmentPost::ENROLL)
            throw std::invalid_argument("invalid enrollment request");
        auto reply = dial.post(request.operation() == EnrollmentPost::POLL ? token_path : enroll_path, body);
        auto enrolled = result.mutable_enrolled();
        enrolled->set_device_id(reply.at("device_id").get<std::string>());
        enrolled->set_email(reply.at("account").at("email").get<std::string>());
        enrolled->set_display_name(reply.at("account").at("display_name").get<std::string>());
    }
    return result;
}
} // namespace

void serve_enrollment(ipc::WorkerChannel &channel, const BrokerOpen &target) {
    // The service owns this job exclusively for one approval. Its 30 s
    // request deadline includes discovery, CONNECT, TLS, headers and body.
    std::optional<HostDial> dial;
    for (;;) {
        auto request = unframe<EnrollmentPost>(channel.receive_next(5s));
        Result result;
        try {
            if (!dial)
                dial.emplace(Address::parse(target.url()), target.proxy_url(), std::stop_token{});
            result = exchange_post(*dial, request);
        } catch (const Refused &failure) {
            View error = failure.what();
            result.set_error(error == "authorization_pending" ? Result::PENDING
                             : error == "slow_down"           ? Result::SLOW_DOWN
                             : error == "access_denied"       ? Result::DENIED
                             : error == "expired_token"       ? Result::EXPIRED
                                                              : Result::HTTP);
            result.set_http_status(failure.status);
        } catch (const std::exception &) {
            switch (failure_kind(std::current_exception(), !dial)) {
            case BrokerEvent::PROXY: result.set_error(Result::PROXY); break;
            case BrokerEvent::CERTIFICATE: result.set_error(Result::CERTIFICATE); break;
            case BrokerEvent::TIMEOUT: result.set_error(Result::TIMEOUT); break;
            case BrokerEvent::CONNECTION: result.set_error(Result::CONNECTION); break;
            default: result.set_error(Result::FAILED); break;
            }
        }
        channel.send(frame(result), std::chrono::steady_clock::now() + 5s);
        if (!result.has_code() && result.error() != Result::PENDING && result.error() != Result::SLOW_DOWN)
            return;
    }
}
} // namespace arc::broker
