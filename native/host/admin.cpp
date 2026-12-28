// SPDX-License-Identifier: MPL-2.0
#include "admin.hpp"
#include "log.hpp"
#include "proxy_address.hpp"
#include "session.hpp"
#include "worker.pb.h"
#include <windows.h>
#include <algorithm>
#include <condition_variable>

namespace arc::host::admin {
namespace {
using namespace std::chrono_literals;
using namespace desktoparc::worker::v1;
using Result = EnrollmentResult;
struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};
void check(bool valid) {
    if (!valid)
        throw Failure("Invalid broker response.");
}
bool text(std::string_view value) {
    return !value.empty() && value.size() <= 4096 &&
           std::ranges::none_of(value, [](unsigned char ch) { return ch < 32 || ch == 127; });
}
void active(std::stop_token stop) {
    if (stop.stop_requested())
        throw Failure("Enrollment cancelled.");
}

Enrollment enroll(const Launch &launch, const broker::Profile &profile, const std::string &url,
                  const std::string &proxy, const Json &token, std::stop_token stop, const Reply &show) {
    broker::Address address;
    try {
        address = broker::Address::parse(url);
    } catch (const std::invalid_argument &) {
        throw Failure("Invalid broker address. Use an HTTPS URL and check the certificate pin.");
    }
    try {
        if (!proxy.empty())
            address::proxy(proxy);
    } catch (const std::invalid_argument &) {
        throw Failure("Invalid proxy address. Check proxy_url in host.toml.");
    }
    active(stop);
    // This channel owns an independent, kill-on-close network job. A single
    // budget covers each request even if a platform lookup never returns.
    auto worker = launch();
    std::stop_callback cancel(stop, [&] { worker->interrupt(); });
    NetworkSettings setup;
    setup.mutable_enrollment()->set_url(url);
    setup.mutable_enrollment()->set_proxy_url(proxy);
    auto expires = Clock::time_point::max();
    auto post = [&](EnrollmentPost::Operation op, const Json &body) {
        active(stop);
        auto deadline = std::min(expires, Clock::now() + 30s);
        if (op != EnrollmentPost::POLL)
            worker->send(frame(setup), deadline);
        EnrollmentPost request;
        request.set_operation(op);
        request.set_body(body.dump());
        worker->send(frame(request), deadline);
        auto result = unframe<Result>(worker->receive(deadline));
        active(stop);
        if (Clock::now() >= deadline)
            throw Failure("Broker request timed out.");
        if (result.has_error()) {
            switch (result.error()) {
            case Result::DENIED: throw Failure("Approval declined.");
            case Result::EXPIRED: throw Failure("Code or token expired.");
            case Result::SLOW_DOWN:
            case Result::PENDING:
                check(op == EnrollmentPost::POLL);
                break;
            case Result::INVALID_ADDRESS: throw Failure("Invalid broker or proxy address.");
            case Result::CONNECTION: throw Failure("Could not resolve the name or connect to the broker or proxy.");
            case Result::PROXY: throw Failure("Proxy discovery failed or the proxy refused the connection to the broker.");
            case Result::CERTIFICATE: throw Failure("The broker certificate is not trusted. Check the name and pin.");
            case Result::TIMEOUT: throw Failure("Broker request timed out.");
            case Result::HTTP:
                check(result.http_status() >= 100 && result.http_status() <= 599);
                throw Failure("The broker refused the request (HTTP " + std::to_string(result.http_status()) + ").");
            default: throw Failure("Invalid or oversized broker response.");
            }
        }
        return result;
    };
    Result result;
    if (!token.is_null()) {
        auto value = token.get<std::string>();
        if (!text(value))
            throw Failure("Invalid enrollment token.");
        result = post(EnrollmentPost::ENROLL, profile.enroll(address, value));
    } else {
        auto response = post(EnrollmentPost::AUTHORIZE, profile.describe());
        const auto &code = response.code();
        check(text(code.device_code()) && text(code.user_code()) && text(code.verification_uri()) &&
              text(code.verification_uri_complete()) && code.expires_in() &&
              code.verification_uri().starts_with(address.origin + "/") &&
              code.verification_uri_complete().starts_with(address.origin + "/"));
        expires = Clock::now() + std::chrono::seconds(code.expires_in());
        show({{"type", "code"}, {"user_code", code.user_code()}, {"expires_in", code.expires_in()},
              {"verification_uri", code.verification_uri()},
              {"verification_uri_complete", code.verification_uri_complete()}});
        active(stop);
        auto proof = profile.poll(address, code.device_code());
        std::chrono::seconds interval(std::max(1u, code.interval()));
        std::mutex mutex;
        std::unique_lock lock(mutex);
        std::condition_variable_any wait;
        do {
            wait.wait_until(lock, stop, std::min(expires, Clock::now() + interval), [] { return false; });
            active(stop);
            if (Clock::now() >= expires)
                throw Failure("Approval code expired.");
            result = post(EnrollmentPost::POLL, proof);
            if (result.has_error() && result.error() == Result::SLOW_DOWN)
                interval += 5s;
        } while (result.has_error());
    }
    const auto &info = result.enrolled();
    check(text(info.email()) && text(info.device_id()) &&
          (info.display_name().empty() || text(info.display_name())));
    return info;
}
} // namespace

Account::Account(std::filesystem::path data, const identity::Device &identity, std::string name,
                 Launch network, Changed update, std::function<BrokerStatus()> snapshot)
    : directory(std::move(data)), profile{identity, wire::DeviceRole::Host, std::move(name), "windows"},
      launch(std::move(network)), changed(std::move(update)), status(std::move(snapshot)) {}

Json Account::handle(const Json &request, std::stop_token stop, const Reply &show) try {
    auto type = request.at("type").get<std::string>();
    std::unique_lock lock(mutex);
    active(stop);
    if (type == "status") {
        auto settings = HostConfig::load(directory);
        auto link = status();
        Json reply{{"type", "status"}, {"broker", settings.broker_url}, {"device_id", settings.broker_device_id},
                   {"email", settings.broker_account}, {"pending", approval.has_value()}};
        switch (link.phase) {
        case BrokerStatus::Connected: reply["state"] = "connected"; break;
        case BrokerStatus::Connecting: reply["state"] = "connecting"; break;
        case BrokerStatus::Stopped:
            reply["state"] = "stopped";
            reply["reason"] = link.reason;
            break;
        case BrokerStatus::Waiting:
            reply["state"] = "waiting";
            reply["reason"] = link.reason;
            reply["retry_in"] = std::chrono::ceil<std::chrono::seconds>(
                std::max(Clock::duration::zero(), link.retry - Clock::now())).count();
            break;
        }
        return reply;
    }
    if (type == "leave") {
        if (approval)
            approval->request_stop();
        auto previous = HostConfig::load(directory);
        std::string origin;
        try {
            origin = broker::Address::parse(previous.broker_url).origin;
        } catch (const std::invalid_argument &) {
            origin = previous.broker_url.empty() ? "none" : "invalid";
        }
        changed(HostConfig::update_broker(directory, {}, {}, {}));
        log::write(log::Level::Info, "Left broker origin=" + origin + " device_id=" +
                   (text(previous.broker_device_id) ? previous.broker_device_id : "none"));
        return {{"type", "left"}};
    }
    if (type != "enroll")
        throw Failure("Expected enroll, leave or status.");
    if (approval)
        throw Failure("Another enrollment is pending.");
    auto url = request.at("broker").get<std::string>();
    auto token = request.value("token", Json(nullptr));
    auto proxy = HostConfig::load(directory).proxy_url;
    auto source = approval.emplace();
    std::stop_callback disconnected(stop, [&] { source.request_stop(); });
    lock.unlock();
    Enrollment result;
    try {
        result = enroll(launch, profile, url, proxy, token, source.get_token(), show);
    } catch (...) {
        lock.lock();
        approval.reset();
        active(source.get_token());
        throw;
    }
    lock.lock();
    approval.reset();
    active(source.get_token());
    // Re-read after approval. Leave and publication are serialized under
    // this lock so that a late response cannot resurrect a removed account.
    changed(HostConfig::update_broker(directory, url, result.device_id(), result.email()));
    log::write(log::Level::Info, "Enrolled with broker origin=" + broker::Address::parse(url).origin +
               " device_id=" + result.device_id());
    return {{"type", "enrolled"}, {"email", result.email()}, {"display_name", result.display_name()},
            {"device_id", result.device_id()}};
} catch (const Failure &error) {
    return {{"type", "failed"}, {"message", error.what()}};
} catch (const std::system_error &error) {
    return {{"type", "failed"}, {"message", error.code() == std::errc::timed_out ||
                                           (error.code().category() == std::system_category() &&
                                            error.code().value() == ERROR_TIMEOUT)
                                               ? "Broker request timed out."
                                               : "Could not access the host settings or network worker."}};
} catch (const std::exception &) {
    // JSON/parser errors can include the token or other private fields.
    return {{"type", "failed"}, {"message", "Could not complete the broker request."}};
}
} // namespace arc::host::admin
