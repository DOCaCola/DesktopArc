// SPDX-License-Identifier: MPL-2.0
#include "control_secrets.hpp"
#include "signin.hpp"
#include <openssl/rand.h>
#include <system_error>
#include <nlohmann/json.hpp>

namespace arc::host {
using namespace std::chrono_literals;
using namespace desktoparc::v1;
using Json = nlohmann::json;
namespace {
constexpr auto window = 15min, lock_time = 5min;
constexpr size_t max_failures = 5;
std::string random_bytes() {
    std::string bytes(32, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(bytes.data()), 32) != 1)
        throw std::runtime_error("session entropy");
    return bytes;
}
std::string resume_token() {
    std::string result(45, '\0');
    auto bytes = random_bytes();
    if (EVP_EncodeBlock(reinterpret_cast<unsigned char *>(result.data()),
                        reinterpret_cast<const unsigned char *>(bytes.data()), 32) != 44)
        throw std::runtime_error("resume token encoding");
    result.resize(43);
    std::replace(result.begin(), result.end(), '+', '-');
    std::replace(result.begin(), result.end(), '/', '_');
    return result;
}
Actions error(ErrorCode code, const std::string &reason) {
    ControlMessage msg;
    msg.mutable_error()->set_code(code);
    msg.mutable_error()->set_message(reason);
    return {msg};
}
bool valid(Role role) {
    return role == ROLE_OWNER || role == ROLE_CONTROLLER || role == ROLE_VIEWER;
}
} // namespace
// Do not change the active records or revoke resume grants until the
// complete replacement file has been published successfully.
void Access::commit(Records next) {
    if (persist)
        persist(serialize(next));
    pairings.swap(next);
}
void Access::pair(Fingerprint id, Pairing record) {
    if (!valid(record.account.role))
        throw std::invalid_argument("invalid pairing role");
    auto next = pairings;
    next.insert_or_assign(id.hex(), std::move(record));
    commit(std::move(next));
}
const Pairing *Access::paired(Fingerprint id) const {
    auto it = pairings.find(id.hex());
    return it == pairings.end() ? nullptr : &it->second;
}
void Access::revoke(Fingerprint id) {
    if (pairings.contains(id.hex())) {
        auto next = pairings;
        next.erase(id.hex());
        commit(std::move(next));
    }
    std::erase_if(grants, [&](const auto &entry) { return entry.second.device == id; });
}
std::string Access::serialize() const {
    return serialize(pairings);
}
std::string Access::serialize(const Records &records) {
    auto devices = Json::array();
    for (auto &[hex, p] : records)
        devices.push_back({{"fingerprint", hex},
                           {"account", p.account.name},
                           {"role", int(p.account.role)},
                           {"device_name", p.name},
                           {"paired_at", p.paired_at}});
    return Json{{"devices", std::move(devices)}}.dump(2);
}
void Access::restore(std::string_view text) {
    auto file = Json::parse(text);
    auto &devices = file.at("devices");
    if (!devices.is_array())
        throw std::invalid_argument("invalid devices");
    std::map<std::string, Pairing> records;
    for (auto &row : devices) {
        auto id = Fingerprint::parse(row.at("fingerprint").get<std::string>()).hex();
        auto &role = row.at("role");
        auto &time = row.at("paired_at");
        if (!role.is_number_integer() || role < 1 || role > 3 || !time.is_number_unsigned())
            throw std::invalid_argument("invalid pairing");
        Pairing record{{row.at("account").get<std::string>(), Role(role.get<int>())},
                       row.at("device_name").get<std::string>(),
                       time.get<uint64_t>()};
        if (!records.emplace(id, std::move(record)).second)
            throw std::invalid_argument("duplicate pairing");
    }
    pairings = std::move(records);
    grants.clear();
}
bool Access::pending(Time now) const {
    return std::ranges::any_of(grants, [&](auto &entry) {
        auto until = entry.second.until;
        return until && now <= *until;
    });
}
void Access::forget_broker_grants() {
    std::erase_if(grants, [](const auto &entry) { return entry.second.brokered; });
}
void Access::purge(Time now) {
    std::erase_if(grants, [&](const auto &entry) {
        auto until = entry.second.until;
        return until && now > *until;
    });
    std::erase_if(attempts, [&](const auto &entry) {
        auto &a = entry.second;
        return now >= a.until && (a.failures.empty() || now - a.failures.back() > window);
    });
}
Session::Session(Access &access, Hello host, std::vector<std::string> macs, Fingerprint host_id,
                 identity::PublicKey client, std::optional<std::string> address, bool brokered)
    : access(access), host(std::move(host)), macs(std::move(macs)), host_id(host_id),
      client(std::move(client)), device(this->client.fingerprint()), limits{"key/" + device.hex()},
      challenge(random_bytes()), via_broker(brokered) {
    this->host.set_protocol_major(protocol_major);
    this->host.set_protocol_minor(protocol_minor);
    if (address)
        limits.push_back("ip/" + *address);
}
unsigned Session::locked(Time now) const {
    auto until = now;
    for (auto &name : limits)
        if (auto it = access.attempts.find(name); it != access.attempts.end())
            until = std::max(until, it->second.until);
    if (until == now)
        return 0;
    return std::max(1u, unsigned(std::chrono::duration_cast<std::chrono::seconds>(until - now).count()));
}
Actions Session::reject(Method method, Failure failure, bool count, Time now) {
    if (count)
        for (auto &key : limits) {
            auto &a = access.attempts[key];
            while (!a.failures.empty() && now - a.failures.front() > window)
                a.failures.pop_front();
            a.failures.push_back(now);
            if (a.failures.size() >= max_failures) {
                a.failures.clear();
                a.until = now + lock_time;
            }
        }
    ControlMessage msg;
    auto result = msg.mutable_sign_in_result();
    result->set_failure(failure.code);
    result->set_message(failure.message);
    result->set_retry_after_seconds(locked(now));
    return {msg, Denied{method, std::move(failure)}};
}
bool Session::allowed() const {
    return account.role == ROLE_CONTROLLER || account.role == ROLE_OWNER;
}
Participant Session::participant(uint32_t id) const {
    Participant value;
    value.set_id(id);
    value.set_name(participant_name);
    value.set_device_name(name);
    value.set_role(account.role);
    value.set_owns_input(controls());
    return value;
}
Actions Session::busy(Method method, Time now) {
    return reject(method, {SIGN_IN_FAILURE_BUSY, "the host is serving another session"}, false, now);
}
Actions Session::accept(Method method, const Account &user, std::string participant, Time start,
                        Context context) {
    if (!valid(user.role))
        throw std::invalid_argument("invalid account role");
    token = resume_token();
    if (!access.grants.emplace(token, Access::Grant{device, user, participant, start, {}, via_broker}).second)
        throw std::runtime_error("duplicate resume token");
    account = user;
    participant_name = std::move(participant);
    access.attempts.erase(limits.front());
    state = Stage::Active;
    owns_input = allowed() && context.input_available;
    ControlMessage msg, ownership;
    auto result = msg.mutable_sign_in_result();
    result->set_success(true);
    result->set_role(account.role);
    result->set_account_name(account.name);
    result->set_resume_token(token);
    for (auto &mac : macs)
        result->add_mac_addresses(mac);
    ownership.mutable_input_ownership()->set_owns_input(owns_input);
    return {msg, ownership, SignedIn{account, method, start, client_hello}};
}
Actions Session::login(const SignIn &request, Context ctx) {
    auto method = request.method_case();
    auto fail = [&](SignInFailure code, const char *text, bool counts = false) {
        return reject(method, {code, text}, counts, ctx.now);
    };
    SignInMethod required;
    switch (method) {
    case SignIn::kHostAccount:
        required = SIGN_IN_METHOD_HOST_ACCOUNT;
        break;
    case SignIn::kPairedDevice:
        required = SIGN_IN_METHOD_PAIRED_DEVICE;
        break;
    case SignIn::kAttended:
        required = SIGN_IN_METHOD_ATTENDED_APPROVAL;
        break;
    case SignIn::kResumeToken:
        required = SIGN_IN_METHOD_UNSPECIFIED;
        break;
    default:
        return error(ERROR_CODE_INVALID_MESSAGE, "sign-in without a method");
    }
    auto &methods = host.sign_in_methods();
    if (method != SignIn::kResumeToken &&
        std::find(methods.begin(), methods.end(), required) == methods.end())
        return fail(SIGN_IN_FAILURE_METHOD_DISABLED, "this sign-in method is turned off on the host");
    if (locked(ctx.now))
        return fail(SIGN_IN_FAILURE_TOO_MANY_ATTEMPTS, "too many failed attempts");
    if (method == SignIn::kResumeToken) {
        auto grant = access.grants.extract(request.resume_token());
        if (!grant.empty()) {
            auto &g = grant.mapped();
            if (g.device == device && (!g.until || ctx.now <= *g.until) &&
                (!ctx.session_seconds || ctx.now < g.start + std::chrono::seconds(ctx.session_seconds)))
                return accept(method, g.account, std::move(g.participant), g.start, ctx);
        }
        return fail(SIGN_IN_FAILURE_RESUME_EXPIRED, "the resume token is unknown or expired", true);
    }
    if (method == SignIn::kAttended) {
        auto &a = request.attended();
        state = Stage::Approval;
        approval = Approval{a.requester_name(), name, device, a.control(), ctx.now + 60s};
        return {*approval};
    }
    if (ctx.in_use)
        return fail(SIGN_IN_FAILURE_COMPUTER_IN_USE, "someone is using the host computer");
    if (method == SignIn::kPairedDevice) {
        auto record = access.paired(device);
        if (!record)
            return fail(SIGN_IN_FAILURE_NOT_PAIRED, "this device is not paired", true);
        if (!client.verify_der(identity::Proof::challenge(host_id, challenge),
                               request.paired_device().signature()))
            return fail(SIGN_IN_FAILURE_NOT_PAIRED, "the device proof is invalid", true);
        return accept(method, record->account, record->account.name, ctx.now, ctx);
    }
    auto &creds = request.host_account();
    if (creds.password().empty())
        return fail(SIGN_IN_FAILURE_EMPTY_PASSWORD, "accounts without a password cannot sign in remotely",
                    true);
    auto result = access.verify(creds.user_name(), creds.password());
    if (auto failure = std::get_if<Failure>(&result))
        return reject(method, *failure, true, ctx.now);
    auto &verified = std::get<Account>(result);
    if (creds.pair_device()) {
        try {
            access.pair(device, {verified, name, ctx.unix_seconds});
        } catch (const std::system_error &) {
            return fail(SIGN_IN_FAILURE_HOST_ERROR, "the host could not save the pairing");
        }
    }
    return accept(method, verified, verified.name, ctx.now, ctx);
}
Actions Session::answer(std::variant<Allow, Deny> answer, Context ctx) {
    if (state != Stage::Approval)
        return {};
    state = Stage::SignIn;
    auto request = std::move(*approval);
    approval.reset();
    if (ctx.now >= request.deadline)
        answer = Deny::Timeout;
    if (auto allow = std::get_if<Allow>(&answer)) {
        auto role = allow->control && request.control ? ROLE_CONTROLLER : ROLE_VIEWER;
        return accept(SignIn::kAttended, {allow->account, role}, std::move(request.requester), ctx.now, ctx);
    }
    auto fail = [&](SignInFailure failure, const char *text, bool count) {
        return reject(SignIn::kAttended, {failure, text}, count, ctx.now);
    };
    switch (std::get<Deny>(answer)) {
    case Deny::Declined:
        return fail(SIGN_IN_FAILURE_DECLINED, "the person at the host declined the request", true);
    case Deny::Timeout:
        return fail(SIGN_IN_FAILURE_NOT_ANSWERED, "the person at the host did not answer in time", true);
    case Deny::Busy:
        return fail(SIGN_IN_FAILURE_BUSY,
                    "the person at the host is answering another request, try again shortly", false);
    case Deny::Absent:
        return fail(SIGN_IN_FAILURE_NO_ONE_PRESENT, "there is no one signed in at the host to ask", false);
    }
    throw std::invalid_argument("approval response");
}
Session::~Session() {
    // An abandoned session cannot leave an unbounded live grant.
    if (state == Stage::Active)
        access.grants.erase(token);
}
void Session::finish(Time now) {
    if (state == Stage::Active) {
        if (auto it = access.grants.find(token); it != access.grants.end())
            it->second.until = now + resume_window;
    }
    state = Stage::Ended;
    approval.reset();
    owns_input = false;
}
Actions Session::handle(ControlMessage msg, Context ctx) {
    ControlSecrets erase{msg};
    if (state == Stage::Ended)
        return {};
    if (msg.has_clock_probe()) {
        ControlMessage reply;
        auto at = std::chrono::duration_cast<std::chrono::microseconds>(ctx.now.time_since_epoch()).count();
        auto clock = reply.mutable_clock_reply();
        clock->set_client_send_us(msg.clock_probe().client_send_us());
        clock->set_host_receive_us(at);
        clock->set_host_send_us(at);
        return {reply};
    }
    if (msg.body_case() == ControlMessage::BODY_NOT_SET)
        return error(ERROR_CODE_INVALID_MESSAGE, "control message without a body");
    if (state == Stage::Hello && msg.has_hello()) {
        auto &hello = msg.hello();
        if (auto report = check_version(hello.protocol_major(), hello.protocol_minor())) {
            finish(ctx.now);
            return {End{*report}};
        }
        name = hello.device_name();
        client_hello = std::move(hello);
        state = Stage::SignIn;
        ControlMessage welcome, nonce;
        *welcome.mutable_hello() = host;
        nonce.mutable_sign_in_challenge()->set_challenge(challenge);
        return {welcome, nonce};
    }
    if (state == Stage::SignIn && msg.has_sign_in())
        return login(msg.sign_in(), ctx);
    if (state == Stage::Active)
        return active(std::move(msg), ctx);
    return error(ERROR_CODE_NOT_SIGNED_IN, "sign in first");
}
Actions Session::input(bool wanted) {
    if (state != Stage::Active)
        return {};
    bool release = owns_input && (!wanted || !allowed());
    owns_input = wanted && allowed();
    ControlMessage reply;
    reply.mutable_input_ownership()->set_owns_input(owns_input);
    Actions actions{reply};
    if (release)
        actions.push_back(InputReleased{});
    return actions;
}
Actions Session::active(ControlMessage msg, Context ctx) {
    ControlSecrets erase{msg};
    auto denied = [](auto reason) { return error(ERROR_CODE_NOT_PERMITTED, reason); };
    switch (msg.body_case()) {
    case ControlMessage::kDisplayRequest:
    case ControlMessage::kStreamSettings:
    case ControlMessage::kFrameTimes:
    case ControlMessage::kVideoPause:
        break;
    case ControlMessage::kRemoveAccess:
        try {
            access.revoke(device);
        } catch (const std::system_error &) {
            return error(ERROR_CODE_UNSPECIFIED, "the host could not remove this pairing");
        }
        finish(ctx.now);
        return {AccessRemoved{device, name}};
    case ControlMessage::kInputOwnership:
        return input(msg.input_ownership().owns_input() && (ctx.input_available || owns_input));
    case ControlMessage::kSecureAttention:
    case ControlMessage::kFocusLockKeys:
        if (!controls())
            return denied("this session does not own input");
        break;
    case ControlMessage::kLogRequest:
        if (account.role != ROLE_OWNER)
            return denied("only owners can read the host's logs");
        return {LogsRead{device, account.name}};
    case ControlMessage::kMicrophone:
        if (msg.microphone().on() && !controls())
            return denied("the microphone needs a session that owns input");
        break;
    case ControlMessage::kGamepadArrived:
    case ControlMessage::kGamepadRemoved: {
        auto index =
            msg.has_gamepad_arrived() ? msg.gamepad_arrived().index() : msg.gamepad_removed().index();
        if (index >= max_gamepads)
            return error(ERROR_CODE_INVALID_MESSAGE, "controller indexes run from 0 to 3");
        if (msg.has_gamepad_arrived() && !host.gamepad_input()) {
            ControlMessage status;
            status.mutable_gamepad_status()->set_index(index);
            status.mutable_gamepad_status()->set_message("this host does not create game controllers");
            return {status};
        }
        if (!controls())
            return denied("game controllers need a session that owns input");
        break;
    }
    case ControlMessage::kConsoleSignIn:
        if (!host.console_sign_in())
            return denied("this host does not sign in accounts at its sign-in screen");
        if (!controls())
            return denied("signing in at the host's sign-in screen needs a session that owns input");
        break;
    default:
        return error(ERROR_CODE_INVALID_MESSAGE, "unexpected control message");
    }
    // An initializer_list would copy the entire credential message.
    Actions actions;
    actions.emplace_back(Dispatch{std::move(msg)});
    return actions;
}
} // namespace arc::host
