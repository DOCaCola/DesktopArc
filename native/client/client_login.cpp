// SPDX-License-Identifier: MPL-2.0
#include "client_login.hpp"
#include "session_end.hpp"
#include <utility>
namespace arc::client {
namespace {
namespace pb = desktoparc::v1;
ArcSignInFailure failure(pb::SignInFailure value) {
    switch (value) {
    case pb::SIGN_IN_FAILURE_WRONG_CREDENTIALS:
        return ARC_WRONG_CREDENTIALS;
    case pb::SIGN_IN_FAILURE_PASSWORD_CHANGE_REQUIRED:
        return ARC_PASSWORD_CHANGE_REQUIRED;
    case pb::SIGN_IN_FAILURE_EMPTY_PASSWORD:
        return ARC_EMPTY_PASSWORD;
    case pb::SIGN_IN_FAILURE_TOO_MANY_ATTEMPTS:
        return ARC_TOO_MANY_ATTEMPTS;
    case pb::SIGN_IN_FAILURE_METHOD_DISABLED:
        return ARC_METHOD_DISABLED;
    case pb::SIGN_IN_FAILURE_NOT_PAIRED:
        return ARC_NOT_PAIRED;
    case pb::SIGN_IN_FAILURE_RESUME_EXPIRED:
        return ARC_RESUME_EXPIRED;
    case pb::SIGN_IN_FAILURE_HOST_ERROR:
        return ARC_HOST_ERROR;
    case pb::SIGN_IN_FAILURE_COMPUTER_IN_USE:
        return ARC_COMPUTER_IN_USE;
    case pb::SIGN_IN_FAILURE_DECLINED:
        return ARC_DECLINED;
    case pb::SIGN_IN_FAILURE_NO_ONE_PRESENT:
        return ARC_NO_ONE_PRESENT;
    case pb::SIGN_IN_FAILURE_NOT_ANSWERED:
        return ARC_NOT_ANSWERED;
    case pb::SIGN_IN_FAILURE_BUSY:
        return ARC_BUSY;
    default:
        return ARC_LOGIN_UNSPECIFIED;
    }
}
} // namespace

bool ClientLogin::compare(identity::Fingerprint pin, std::stop_token stop) {
    {
        std::lock_guard lock(mutex);
        comparing = pin;
    }
    HostKey host(pin);
    events.compare_key(events.context, &host.key);
    std::unique_lock lock(mutex);
    changed.wait(lock, stop, [&] { return !comparing; });
    return !stop.stop_requested();
}
bool ClientLogin::confirm(identity::Fingerprint pin) {
    std::lock_guard lock(mutex);
    if (comparing != pin)
        return false;
    comparing.reset();
    changed.notify_one();
    return true;
}
void ClientLogin::begin(identity::Fingerprint pin, const pb::Hello &hello,
                        std::shared_ptr<SessionWake> signal) {
    for (auto method : hello.sign_in_methods()) {
        switch (method) {
        case pb::SIGN_IN_METHOD_HOST_ACCOUNT:
            options.push_back(ARC_HOST_ACCOUNT);
            break;
        case pb::SIGN_IN_METHOD_PAIRED_DEVICE:
            options.push_back(ARC_PAIRED_DEVICE);
            break;
        case pb::SIGN_IN_METHOD_ATTENDED_APPROVAL:
            options.push_back(ARC_ATTENDED_APPROVAL);
            break;
        }
    }
    if (options.empty())
        throw std::runtime_error("host offers no supported sign-in method");
    wake = std::move(signal);
    HostKey host(pin);
    ready();
    events.ready(events.context, &host.key, hello.device_name().c_str(),
                 hello.platform() == pb::PLATFORM_MACOS, options.data(), options.size());
}
void ClientLogin::ready() {
    std::lock_guard lock(mutex);
    waiting = true;
}
void ClientLogin::failed(const pb::SignInResult &result) {
    retry_at = Clock::now() + std::chrono::seconds(result.retry_after_seconds());
    ready();
    events.failed(events.context, failure(result.failure()), result.message().c_str(),
                  result.retry_after_seconds());
}
bool ClientLogin::submit(pb::ControlMessage command) {
    ArcSignInOption option;
    switch (command.sign_in().method_case()) {
    case pb::SignIn::kHostAccount:
        option = ARC_HOST_ACCOUNT;
        break;
    case pb::SignIn::kPairedDevice:
        option = ARC_PAIRED_DEVICE;
        break;
    case pb::SignIn::kAttended:
        option = ARC_ATTENDED_APPROVAL;
        break;
    default:
        return false;
    }
    std::lock_guard lock(mutex);
    if (!waiting || Clock::now() < retry_at || std::ranges::find(options, option) == options.end() ||
        command.ByteSizeLong() > 64 * 1024)
        return false;
    pending.emplace(std::move(command));
    wake->notify();
    waiting = false;
    return true;
}
std::optional<pb::ControlMessage> ClientLogin::take() {
    std::lock_guard lock(mutex);
    return std::exchange(pending, std::nullopt);
}
void ClientLogin::close() {
    std::lock_guard lock(mutex);
    comparing.reset();
    pending.reset();
    waiting = false;
    wake.reset();
}
} // namespace arc::client
