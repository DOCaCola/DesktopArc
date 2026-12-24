// SPDX-License-Identifier: MPL-2.0
// Test only with a disposable broker database and synthetic enrollment tokens.
#include "link.hpp"
#include "session_fixture.hpp"
#include <iostream>
#include <fstream>
#include <source_location>
using namespace arc::broker;
using namespace arc::identity;
using arc::wire::DeviceRole;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("broker exchange at line " + std::to_string(where.line()));
}
int main(int argc, char **argv) {
    try {
        bool account = argc == 3 && View(argv[2]) == "--account";
        bool approve = argc == 3 && View(argv[2]) == "--approve";
        bool save = argc == 4 && View(argv[2]) == "--register";
        bool reconnect = argc == 4 && View(argv[2]) == "--reconnect";
        check(argc == 2 || account || approve || save || reconnect);
        auto address = Address::parse(argv[1]);
        if (approve) {
            Profile profile{Device::generate(), DeviceRole::Client, "<Approval>", "Mac"};
            auto reply = authorize(address, profile);
            std::cout << reply.at("user_code").get<std::string>() << std::endl;
            std::string decision;
            check(bool(std::getline(std::cin, decision)) && decision == "approved");
            auto code = reply.at("device_code").get<std::string>();
            auto record = poll(address, profile, code);
            check(record.at("account").at("display_name") == "Demo");
            std::cout << record.at("device_id").get<std::string>() << std::endl;
            return 0;
        }
        std::filesystem::path folder;
        if (save || reconnect)
            folder = argv[3];
        auto device = [&](const char *name) {
            if (!save && !reconnect)
                return Device::generate();
            auto path = folder / name;
            check(std::filesystem::exists(path) == reconnect);
            return Device::load_or_create(path);
        };
        Profile host{device("host.key"), DeviceRole::Host, "Test Host", "Windows"};
        Profile client{device("client.key"), DeviceRole::Client, "Test Client", "Mac"};
        Json h, c;
        if (reconnect) {
            Json saved;
            std::ifstream(folder / "registration.json") >> saved;
            check(saved.at("pin") == address.pin.value().hex());
            h = saved.at("host");
            c = saved.at("client");
        } else {
            std::string ht, ct;
            check(bool(std::getline(std::cin, ht)) && (account || bool(std::getline(std::cin, ct))));
            auto wrong = address;
            wrong.pin.value().bytes[0] ^= 1;
            bool refused = false;
            try {
                authorize(wrong, client);
            } catch (const std::exception &) {
                refused = true;
            }
            check(refused);
            // The disposable broker has no system-trusted certificate.
            auto unpinned = address;
            unpinned.pin.reset();
            refused = false;
            try {
                authorize(unpinned, client);
            } catch (const boost::system::system_error &) {
                refused = true;
            }
            check(refused);
            try {
                Link stranger(address, client);
                return 1;
            } catch (const Refused &reason) {
                check(reason.status == 403);
            }
            auto initial = authorize(address, client);
            check(initial.at("expires_in") == 600 && initial.at("interval") == 5);
            for (auto status : {"authorization_pending", "slow_down"}) {
                try {
                    poll(address, client, initial.at("device_code").get<std::string>());
                    return 1;
                } catch (const Refused &reason) {
                    check(status == std::string(reason.what()));
                }
            }
            try {
                poll(address, host, initial.at("device_code").get<std::string>());
                return 1;
            } catch (const Refused &reason) {
                check(View(reason.what()) == "invalid_request");
            }
            h = enroll(address, host, ht);
            c = [&] {
                if (!account)
                    return enroll(address, client, ct);
                auto challenge = authorize(address, client);
                std::cout << challenge.at("user_code").get<std::string>() << std::endl;
                std::string decision;
                check(bool(std::getline(std::cin, decision)) && decision == "approved");
                auto record = poll(address, client, challenge.at("device_code").get<std::string>());
                check(record.at("account").at("email") == "demo@example.test");
                return record;
            }();
            try {
                enroll(address, host, ht);
                return 1;
            } catch (const Refused &reason) {
                check(std::string(reason.what()) == "invalid_token");
            }
            std::cout << "HTTPS certificate pin, signed enrollment, one-use redemption and polling passed"
                      << std::endl;
            if (save) {
                std::ofstream record(folder / "registration.json");
                record << Json{{"pin", address.pin.value().hex()},
                               {"host", {{"device_id", h.at("device_id")}}},
                               {"client", {{"device_id", c.at("device_id")}}}};
                record.close();
                check(bool(record));
            }
        }
        Link sender(address, host), receiver(address, client);
        check(sender.registration().at("device_id") == h.at("device_id") &&
              receiver.registration().at("device_id") == c.at("device_id"));
        if (reconnect)
            std::cout << "Persisted host and client registrations matched" << std::endl;
        auto hosts = receiver.receive();
        const auto &listed = hosts.at("hosts").at(0);
        check(listed.at("name") == host.name && listed.at("online") == true &&
              listed.at("platform") == "Windows" && listed.at("device_id") == h.at("device_id"));
        check(hosts.at("type") == "hosts" &&
              hosts.at("hosts").at(0).at("key") == host.key.public_key().encode());
        sender.send({{"type", "presence"}, {"users", Json::array({"demo"})}, {"user_count", 1u}});
        check(receiver.receive().at("host").at("user_count") == 1);
        receiver.send(
            {{"type", "connect"}, {"host", h.at("device_id")}, {"mode", "automatic"}, {"request_id", 1u}});
        auto session = receiver.receive(), incoming = sender.receive();
        check(session.at("type") == "session" && incoming.at("type") == "incoming" &&
              session.at("session_id") == incoming.at("session_id"));
        auto id = session.at("session_id");
        auto signal = [&](auto body) {
            return Json{{"type", "signal"}, {"session_id", id}, {"signal", body}};
        };
        check(incoming.at("client").at("device_id") == c.at("device_id"));
        auto transport = [&](Role role, const std::string &text) {
            auto &from = role == Role::Client ? receiver : sender;
            auto &to = role == Role::Client ? sender : receiver;
            from.send(signal(Json::parse(text)));
            auto forwarded = to.receive();
            check(forwarded.at("type") == "signal" && forwarded.at("session_id") == id);
            return forwarded.at("signal").dump();
        };
        BrokerSignals signals{
            host.key, client.key, PublicKey::parse(hosts.at("hosts").at(0).at("key").get<std::string>()),
            PublicKey::parse(incoming.at("client").at("key").get<std::string>()), transport};
        exercise_session("", nullptr, &signals);
        rtc::Cleanup().get();
        auto shutdown = [](Link &peer) {
            auto status = peer.close();
            std::cout << (status == CloseResult::Confirmed ? "Orderly WebSocket close"
                                                           : "Peer disconnected before TLS close_notify")
                      << std::endl;
        };
        shutdown(sender);
        check(!receiver.receive().at("host").at("online").get<bool>());
        auto candidate = signal(Json{{"type", "candidate"}, {"candidate", nullptr}});
        receiver.send(candidate);
        Link resumed(address, host);
        check(receiver.receive().at("host").at("online") == true);
        resumed.send({{"type", "resume"}, {"session_ids", Json::array({id, "gone"})}});
        check(resumed.receive() == candidate);
        auto missing = resumed.receive();
        check(missing.at("type") == "session_ended" && missing.at("session_id") == "gone");
        auto bye = signal(Json{{"type", "bye"}, {"reason", "ended"}, {"message", "test"}});
        resumed.send(bye);
        check(receiver.receive() == bye);
        receiver.send(candidate);
        check(receiver.receive().at("type") == "session_ended");
        std::cout << "Authenticated presence, signed offer, disconnect, held signal, resume and end passed"
                  << std::endl;
        for (uint32_t n = 2; n <= 11; ++n) {
            receiver.send(
                {{"type", "connect"}, {"host", "absent"}, {"mode", "automatic"}, {"request_id", n}});
            auto failure = receiver.receive();
            check(failure.at("request_id") == n &&
                  failure.at("reason") == (n < 11 ? "unknown_host" : "rate_limited"));
        }
        std::cout << "Connect rate limit passed" << std::endl;
        shutdown(receiver);
        shutdown(resumed);
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
