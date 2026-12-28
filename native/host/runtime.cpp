// SPDX-License-Identifier: MPL-2.0
#include "runtime.hpp"
#include "log.hpp"
#include <nlohmann/json.hpp>
#include <ctime>

namespace arc::host {
namespace {
using Json = nlohmann::json;
std::string line(const char *event, Json values) {
    values["time"] = std::time(nullptr);
    values["event"] = event;
    return values.dump(-1, ' ', false, Json::error_handler_t::replace);
}
uint32_t seconds(uint32_t minutes) {
    return uint32_t(std::min<uint64_t>(uint64_t(minutes) * 60, UINT32_MAX));
}
} // namespace
Audit::Audit(const std::filesystem::path &data)
    : output(data / L"audit.log", std::ios::app | std::ios::binary) {
    if (!output)
        throw std::runtime_error("cannot open host audit log");
}
void Audit::append(std::string row) {
    std::lock_guard lock(writer);
    output << row << std::endl;
    if (!output) {
        log::write(log::Level::Error, "audit log write failed");
        output.clear();
    }
}
void Audit::console(const ConsoleRequest &request, const pb::ConsoleSignInResult *result) {
    Json row{{"device", request.device}, {"device_name", request.name}, {"user", request.user}};
    if (result) {
        row["signed_in"] = result->signed_in();
        row["reason"] = result->message();
    }
    append(line(result ? "console_sign_in_result" : "console_sign_in", std::move(row)));
}
void Audit::lifecycle(bool started) {
    append(line(started ? "host_started" : "host_stopped", Json::object()));
}
namespace {
Json fields(const auto &peer) {
    return {{"device", peer.device}, {"origin", peer.origin}, {"device_name", peer.name}};
}
const char *method_name(Method method) {
    switch (method) {
    case pb::SignIn::kHostAccount: return "HostAccount";
    case pb::SignIn::kPairedDevice: return "PairedDevice";
    case pb::SignIn::kResumeToken: return "ResumeToken";
    case pb::SignIn::kAttended: return "AttendedApproval";
    default: return "Unknown";
    }
}
} // namespace
void Audit::begin(uint64_t id, const Fingerprint &key, std::string origin) {
    peers.emplace(id, Peer{key.hex(), std::move(origin), {}, {}, Time::clock::now()});
}
void Audit::connected(uint64_t id, const std::string &name) {
    auto &peer = peers.at(id);
    peer.connected = true;
    peer.name = name;
    append(line("connection", fields(peer)));
}
void Audit::owner(uint64_t id) {
    if (controller == id)
        return;
    auto row = fields(peers.at(id ? id : controller));
    row["from_device"] = controller ? Json(peers.at(controller).device) : Json(nullptr);
    row["to_device"] = id ? Json(peers.at(id).device) : Json(nullptr);
    controller = id;
    append(line("input_owner", std::move(row)));
}
void Audit::end(uint64_t id, std::string_view reason) {
    if (controller == id)
        owner(0);
    auto entry = peers.extract(id);
    if (!entry)
        return;
    auto &peer = entry.mapped();
    auto row = fields(peer);
    row["reason"] = reason;
    if (peer.connected)
        row["seconds"] = std::chrono::duration_cast<std::chrono::seconds>(Time::clock::now() - peer.started).count();
    append(line(peer.connected ? "session_end" : "connection_refused", std::move(row)));
}
void Audit::approval(uint64_t id, std::string_view outcome) {
    auto row = fields(peers.at(id));
    row["answer"] = outcome;
    append(line("approval_answer", std::move(row)));
}
void Audit::secure_attention(uint64_t id) {
    auto &peer = peers.at(id);
    auto row = fields(peer);
    row["account"] = peer.account;
    append(line("secure_attention", std::move(row)));
}
void Audit::restore() {
    append(line("local_restore", controller ? fields(peers.at(controller)) : Json::object()));
}
void Audit::clipboard_request(uint64_t id, bool to_client, const pb::ClipboardMessage &message) {
    auto row = fields(peers.at(id));
    row["direction"] = to_client ? "to_client" : "to_host";
    row["formats"] = message.request().mimes();
    append(line("clipboard", std::move(row)));
}
void Audit::file(uint64_t id, const pb::FileTransferReport &report) {
    auto row = fields(peers.at(id));
    row["direction"] = report.sending() ? "host_to_client" : "client_to_host";
    row["stage"] = pb::FileTransferStage_Name(report.stage());
    row["transfer"] = report.transfer();
    row["items"] = report.items();
    row["bytes"] = report.total_bytes();
    // Helper errors can include the user's absolute paths.
    row["message"] = report.message().empty() ? "" : "File transfer reported an error";
    append(line("file_transfer", std::move(row)));
}
void Audit::action(uint64_t id, const Action &action) {
    auto &peer = peers.at(id);
    Json row = fields(peer);
    const char *event;
    if (auto login = std::get_if<SignedIn>(&action)) {
        event = "sign_in";
        peer.account = login->account.name;
        row["account"] = peer.account;
        row["role"] = login->account.role == pb::ROLE_OWNER ? "Owner" :
                      login->account.role == pb::ROLE_CONTROLLER ? "Controller" : "Viewer";
        row["method"] = method_name(login->method);
    } else if (auto denial = std::get_if<Denied>(&action)) {
        event = "sign_in_failed";
        row["failure"] = pb::SignInFailure_Name(denial->reason.code);
        row["reason"] = row["failure"];
        row["method"] = method_name(denial->method);
    } else if (auto request = std::get_if<Approval>(&action)) {
        event = "approval_request";
        row["requester"] = request->requester;
        row["control"] = request->control;
    } else if (auto mic = std::get_if<MicrophoneStarted>(&action)) {
        event = "microphone_on";
        row["account"] = mic->account;
        row["endpoint"] = mic->endpoint;
    } else if (auto logs = std::get_if<LogsRead>(&action)) {
        event = "logs_read";
        row["account"] = logs->account;
    } else if (std::holds_alternative<AccessRemoved>(action)) {
        event = "access_removed";
        row["saved"] = true;
    } else
        return;
    append(line(event, std::move(row)));
}
InstalledHost::InstalledHost(const std::filesystem::path &data, Verify verify, Open open)
    : config(HostConfig::load(data)), identity(open(data)), access(load_pairings(data, std::move(verify))),
      audit(data) {}

Context session_context(const HostConfig &config, Time now, Time local, uint64_t unix_seconds) {
    Context result{now, unix_seconds};
    result.session_joining = config.session_joining;
    result.idle_seconds = seconds(config.idle_timeout_minutes);
    result.session_seconds = seconds(config.session_time_limit_minutes);
    result.in_use = config.local_use_refusal_seconds && local != Time::min() &&
                    now - local < std::chrono::seconds(config.local_use_refusal_seconds);
    return result;
}
void configure_greeting(pb::Hello &hello, const HostConfig &config, std::string computer) {
    hello.set_device_name(config.display_name.empty() ? std::move(computer) : config.display_name);
    hello.set_host_chooses_codec(!config.clients_choose_codec);
    hello.set_pen_input(true);
    hello.set_touch_input(true);
    hello.set_gamepad_input(true);
    config.sign_in_methods(hello);
}
} // namespace arc::host
