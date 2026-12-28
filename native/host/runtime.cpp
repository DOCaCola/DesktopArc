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
    output << row << std::endl;
    if (!output) {
        log::write(log::Level::Error, "audit log write failed");
        output.clear();
    }
}
void Audit::lifecycle(bool started) {
    append(line(started ? "host_started" : "host_stopped", Json::object()));
}
void Audit::end(uint64_t client, bool lost) {
    append(line("disconnected", {{"client", client}, {"lost", lost}}));
}
void Audit::file(uint64_t client, const pb::FileTransferReport &report) {
    // Peer-supplied errors can contain absolute file names.
    append(line("file_transfer", {{"client", client}, {"sending", report.sending()}, {"stage", int(report.stage())},
                                   {"transfer", report.transfer()}, {"items", report.items()},
                                   {"total_bytes", report.total_bytes()}}));
}
void Audit::action(uint64_t client, const Action &action) {
    Json fields{{"client", client}};
    const char *event;
    if (auto login = std::get_if<SignedIn>(&action)) {
        event = "signed_in";
        fields["account"] = login->account.name;
        fields["role"] = int(login->account.role);
        fields["method"] = int(login->method);
        fields["device_name"] = login->client_hello.device_name();
    } else if (auto denial = std::get_if<Denied>(&action)) {
        event = "sign_in_failed";
        fields["reason"] = int(denial->reason.code);
        fields["method"] = int(denial->method);
    } else if (auto request = std::get_if<Approval>(&action)) {
        event = "approval_requested";
        fields["control"] = request->control;
    } else if (std::holds_alternative<InputReleased>(action))
        event = "input_released";
    else if (std::holds_alternative<MicrophoneStarted>(action))
        event = "microphone_started";
    else if (std::holds_alternative<LogsRead>(action))
        event = "logs_read";
    else if (std::holds_alternative<AccessRemoved>(action))
        event = "access_removed";
    else
        return;
    append(line(event, std::move(fields)));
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
void configure_greeting(pb::Hello &hello, const HostConfig &config, std::string computer, bool accounts) {
    hello.set_device_name(config.display_name.empty() ? std::move(computer) : config.display_name);
    hello.set_host_chooses_codec(!config.clients_choose_codec);
    hello.set_pen_input(true);
    hello.set_touch_input(true);
    auto active = config;
    active.sign_in_host_account &= accounts;
    active.sign_in_methods(hello);
}
} // namespace arc::host
