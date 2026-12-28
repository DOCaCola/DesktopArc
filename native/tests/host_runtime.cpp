// SPDX-License-Identifier: MPL-2.0
#include "runtime.hpp"
#include "installation.hpp"
#include "advertise.hpp"
#include "auth.hpp"
#include "process_exit.hpp"
#include <windows.h>
#include "temp.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <nlohmann/json.hpp>

namespace {
using namespace arc::host;
using namespace std::chrono_literals;
void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}
void refused_logon() {
    _putenv_s("DESKTOPARC_LOG", "info");
    arc::test::Temp temp;
    std::ostringstream terminal;
    {
        arc::log::Writer output(temp.root, "host.log", &terminal);
        windows_failure(ERROR_LOGON_FAILURE);
        // Rejected before Windows sees it. No attempt and no invented error code.
        windows_account("private-user", std::string("private") + char(0) + "password");
        auto invalid = windows_account("private-user", std::string("private-password") + char(0xff));
        check(std::get<Failure>(invalid).code == pb::SIGN_IN_FAILURE_HOST_ERROR, "invalid UTF-8");
    }
    const auto text = terminal.str();
    check(text.find(" INFO Windows refused account sign-in, error 1326\n") != text.npos &&
          text.ends_with(" WARN Windows account verification failed, error " +
                         std::to_string(ERROR_NO_UNICODE_TRANSLATION) + "\n") &&
          std::count(text.begin(), text.end(), '\n') == 2 && text.find("private") == text.npos,
          "only the Windows error numbers for refusal and verification");
}
void startup() {
    check(split_account("  local ")->domain == "." && !split_account("user@example.test")->domain,
          "local or principal account");
    auto domain = split_account(std::string("office") + char(92) + "user");
    check(domain && domain->domain == "office" && domain->user == "user", "domain account");
    check(!split_account("  ") && !split_account(std::string("name") + char(0) + "other"), "ambiguous account");
    check(windows_failure(ERROR_ACCOUNT_DISABLED).message == windows_failure(ERROR_LOGON_FAILURE).message &&
          windows_failure(ERROR_ACCOUNT_LOCKED_OUT).code == pb::SIGN_IN_FAILURE_WRONG_CREDENTIALS &&
          windows_failure(ERROR_PASSWORD_EXPIRED).code == pb::SIGN_IN_FAILURE_PASSWORD_CHANGE_REQUIRED &&
          windows_failure(ERROR_INTERNAL_ERROR).code == pb::SIGN_IN_FAILURE_HOST_ERROR, "Windows rejection mapping");
    check(std::get<Failure>(windows_account("fixture", "")).code == pb::SIGN_IN_FAILURE_EMPTY_PASSWORD,
          "empty password");
    arc::test::Temp temp;
    auto data = temp.root;
    auto config = data / "host.toml", devices = data / "paired-devices.json", journal = data / "display-restore.json";
    std::ofstream(config) << R"(display_name = "Lab"
signaling_port = 42400
ice_port_first = 42401
ice_port_last = 42499
advertise = false
session_joining = false
idle_timeout_minutes = 2
session_time_limit_minutes = 3
local_use_refusal_seconds = 20
broker_account = "fixture"
)";
    std::ofstream(journal) << "layout fixture";
    std::vector<Interface> profiles{{0, true}, {1, false}, {2, true}, {3, true}, {3, false}, {4, true}};
    auto eligible_networks = eligible(profiles);
    check(eligible_networks.size() == 2 && eligible_networks.contains(4) &&
          eligible_networks.contains(2), "LAN scopes include an untrusted interface");
    profiles[2].trusted = false;
    check(!eligible(profiles).contains(2), "LAN profile change retained registration");
    check(instance_label("Example.office") == L"Example-office" &&
          instance_label(std::string(62, 'a') + "é").size() == 62, "invalid DNS label");
    Advertisement original{{"00:01:02:03:04:05"}, 1, std::array<uint8_t, 16>{}};
    auto next = original;
    check(next == original, "unchanged interface would register again");
    next.v6->back() = 1;
    check(next != original, "temporary IPv6 rotation retained stale registration");
    next = original;
    next.v4 = 2;
    check(next != original, "IPv4 change retained stale registration");
    next = original;
    next.macs.clear();
    check(next != original, "Wake-on-LAN change retained stale registration");
    IPv6Choice ipv6;
    std::array<uint8_t, 16> link{0xfe, 0x80}, temporary{0x20, 1, 1}, stable{0x20, 1, 2};
    ipv6.consider(link, true, false);
    check(ipv6.address == link, "link-local only interface");
    ipv6.consider(temporary, false, true);
    ipv6.consider(link, true, false);
    check(ipv6.address == temporary, "link-local displaced routable address");
    ipv6.consider(stable, false, false);
    ipv6.consider(temporary, false, true);
    check(ipv6.address == stable, "temporary address displaced stable address");
    PendingRemovals removing;
    std::promise<void> slow, fast;
    removing.add(2, slow.get_future());
    removing.add(4, fast.get_future());
    fast.set_value();
    auto deadline = std::chrono::steady_clock::now();
    check(!removing.drain(deadline) && removing.contains(2) && !removing.contains(4),
          "unfinished goodbye must block only its own interface");
    check(!removing.drain(deadline) && removing.contains(2), "timeout lost a pending goodbye");
    slow.set_value();
    check(removing.drain(deadline) && !removing.contains(2), "completed goodbye blocked registration");
    auto rules = host_rules(data, HostConfig::load(data));
    check(rules.size() == 2 && rules[0].udp && rules[0].public_profile && rules[0].ports == L"42401-42499" &&
          rules[0].application == data / "arc-network.exe" && !rules[1].udp && !rules[1].public_profile &&
          rules[1].ports == L"42400" && rules[1].application == data / "arc-host.exe", "wrong firewall scopes");
    HostConfig relay;
    relay.connection_mode = ConnectionMode::RelayOnly;
    relay.ice_port_first = relay.ice_port_last = 0;
    rules = host_rules(data, relay);
    check(rules.size() == 1 && !rules[0].udp && rules[0].ports == std::to_wstring(relay.signaling_port) &&
          !rules[0].public_profile,
          "broker relay policy must preserve direct signaling without opening ephemeral ports");
    auto device = arc::identity::Device::generate();
    auto client = arc::identity::Device::generate();
    auto peer = client.public_key().fingerprint();
    load_pairings(data, {}).pair(peer, {{"owner", pb::ROLE_OWNER}, "Laptop", 22});
    auto before = arc::test::read(devices), settings = arc::test::read(config);
    auto open = [&](auto &path) {
        check(path == data, "wrong host directory");
        return arc::identity::HostIdentity{device, arc::identity::HostStore::Tpm};
    };
    for (int i = 0; i < 2; ++i) {
        InstalledHost host(data, {}, open);
        check(host.identity.device.public_key().fingerprint() == device.public_key().fingerprint(), "host changed");
        auto pair = host.access.paired(peer);
        check(pair && pair->account.role == pb::ROLE_OWNER && pair->paired_at == 22, "pairing lost");
        check(!host.config.advertise && host.config.signaling_port == 42400 &&
              host.config.broker_account == "fixture", "settings lost");
        pb::Hello hello;
        configure_greeting(hello, host.config, "Windows");
        check(hello.gamepad_input(), "controller support disabled in host policy");
        check(hello.device_name() == "Lab" && hello.sign_in_methods_size() == 3 &&
              hello.sign_in_methods(0) == pb::SIGN_IN_METHOD_HOST_ACCOUNT &&
              hello.sign_in_methods(1) == pb::SIGN_IN_METHOD_PAIRED_DEVICE, "configured methods");
        auto now = arc::Clock::now();
        auto context = session_context(host.config, now, now - 19s, 123);
        check(context.in_use && !context.session_joining && context.session_seconds == 180 &&
              context.idle_seconds == 120 && !session_context(host.config, now, now - 20s, 123).in_use,
              "host policy");
        auto id = host.identity.device.public_key().fingerprint();
        Session session(host.access, hello, {}, id, client.public_key(), {});
        auto idle = session_context(host.config, now, Time::min(), 123);
        pb::ControlMessage join;
        join.mutable_hello()->set_protocol_major(arc::protocol_major);
        join.mutable_hello()->set_device_name("Laptop");
        auto greeting = session.handle(join, idle);
        auto challenge = std::get<pb::ControlMessage>(greeting.at(1)).sign_in_challenge().challenge();
        join.mutable_sign_in()->mutable_paired_device()->set_signature(
            client.sign_der(arc::identity::Proof::challenge(id, challenge)));
        auto accepted = session.handle(join, idle);
        auto &result = std::get<pb::ControlMessage>(accepted.at(0)).sign_in_result();
        check(result.success() && result.role() == pb::ROLE_OWNER && session.controls(), "paired reconnect failed");
        host.audit.lifecycle(true);
        host.audit.begin(2, peer, "test");
        host.audit.end(2, "invalid handshake");
        host.audit.begin(1, peer, "test");
        host.audit.connected(1, "Laptop");
        Approval prompt{};
        prompt.requester = "Guest";
        host.audit.action(1, prompt);
        host.audit.approval(1, "declined");
        host.audit.action(1, accepted.back());
        host.audit.owner(1);
        host.audit.secure_attention(1);
        pb::ClipboardMessage clipboard;
        clipboard.mutable_request()->add_mimes("text/plain");
        host.audit.clipboard_request(1, true, clipboard);
        host.audit.clipboard_request(1, false, clipboard);
        host.audit.restore();
        host.audit.action(1, Denied{pb::SignIn::kHostAccount, {pb::SIGN_IN_FAILURE_WRONG_CREDENTIALS, "private"}});
        pb::FileTransferReport report;
        report.set_message("private");
        report.set_total_bytes(123);
        host.audit.file(1, report);
        host.audit.end(1, "test completed");
        host.audit.lifecycle(false);
    }
    bool refused = false;
    try {
        InstalledHost missing(data, {}, [](auto &) -> arc::identity::HostIdentity {
            throw std::runtime_error("identity missing");
        });
    } catch (const std::runtime_error &error) {
        refused = std::string_view(error.what()) == "identity missing";
    }
    check(refused && arc::test::read(devices) == before && arc::test::read(config) == settings &&
          arc::test::read(journal) == "layout fixture", "startup mutated installation");
    std::ifstream log(data / "audit.log");
    std::string row;
    unsigned rows = 0;
    while (std::getline(log, row)) {
        auto json = nlohmann::json::parse(row);
        check(json.contains("event") && json.contains("time") && row.find("private") == std::string::npos,
              "unsafe audit row");
        auto event = json.at("event");
        if (event != "host_started" && event != "host_stopped")
            check(json.at("device") == peer.hex() && json.at("origin") == "test", "lost audit origin");
        if (event == "sign_in")
            check(json.at("role") == "Owner" && json.at("method") == "PairedDevice", "sign-in labels");
        if (event == "sign_in_failed")
            check(json.at("failure") == "SIGN_IN_FAILURE_WRONG_CREDENTIALS", "failure label");
        if (event == "session_end")
            check(json.at("seconds") == 0 && json.at("reason") == "test completed", "missing end details");
        if (event == "clipboard")
            check(json.at("formats").at(0) == "text/plain" && json.contains("direction"), "missing formats");
        ++rows;
    }
    check(rows == 32, "missing audit entry");
}
void exit_code() {
    std::wstring path(32768, 0);
    path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
    auto args = L"\"" + path + L"\" --exit";
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION child{};
    check(CreateProcessW(path.c_str(), args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child),
          "start exiting process");
    CloseHandle(child.hThread);
    arc::test::Temp temp;
    {
        arc::log::Writer writer(temp.root, "host.log");
        log_exit("arc-user.exe", child.hProcess, " before its greeting");
        log_exit("arc-host.exe", GetCurrentProcess());
    }
    CloseHandle(child.hProcess);
    std::string text;
    for (auto &file : std::filesystem::directory_iterator(temp.root))
        text += arc::test::read(file.path());
    check(text.find("arc-user.exe exited before its greeting with 0x2\n") != text.npos, "missing exit code");
    check(text.find("arc-host.exe") == text.npos, "running process reported as exited");
}
} // namespace
int main(int argc, char **argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--exit")
        return 2;
    refused_logon();
    startup();
    exit_code();
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
