// SPDX-License-Identifier: MPL-2.0
#include "protocol.hpp"
#include <source_location>
using namespace arc::broker;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("broker test at line " + std::to_string(where.line()));
}
void reject(auto fn) {
    try {
        fn();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("accepted invalid broker data");
}
int main() {
    using arc::wire::broker_update;
    check(!broker_update(R"({"type":"future_extension","value":17})"));
    check(broker_update(R"({"type":"session_ended","session_id":"fixture"})").has_value());
    reject([] { broker_update(R"({"type":"session_ended","session_id":1})"); });
    reject([] { broker_update(R"({"type":3})"); });
    reject([] { arc::wire::parse(arc::wire::Link::FromBroker, R"({"type":"future_extension"})"); });
    auto broker = Address::parse("https://Broker.example.com:443/");
    check(broker.origin == "https://broker.example.com" && broker.authority == "broker.example.com" &&
          broker.host == broker.authority && broker.port == 443 && !broker.pin);
    std::string hex;
    for (int i = 0; i < 32; i++)
        hex += "ab";
    auto other = Address::parse("https://[2001:db8::7]:8443/#sha256=" + hex);
    check(other.origin == "https://[2001:db8::7]:8443" && other.authority == "[2001:db8::7]:8443" &&
          other.host == "2001:db8::7" && other.port == 8443 && other.pin->hex() == hex);
    for (auto invalid : {"http://broker.test", "https://broker.test/#sha256=abcd", "https://broker.test/#pin",
                         "broker.test", "https://[::1]:65536", "https://a@b.test"})
        reject([&] { Address::parse(invalid); });
    auto sized = parse_response("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n{}{}extra");
    check(sized.status == 200 && sized.body == "{}{}");
    auto chunked = parse_response(
        "HTTP/1.1 400 Bad Request\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2;x=y\r\nde\r\n0\r\n\r\n");
    check(chunked.status == 400 && chunked.body == "abcde");
    auto eos = parse_response("HTTP/1.0 200 OK\r\n\r\nbody");
    check(eos.status == 200 && eos.body == "body");
    reject([] { parse_response("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort"); });
    reject([] { parse_response("HTTP/1.1 200 OK\r\nContent-Length: 1048577\r\n\r\n"); });
    auto relays =
        relays_for(RelayConfig{{"stun:server.test:3478", "turn:server.test:3478"}, "secret"}, "device", 1000);
    check(relays.at("username") == "87400:device" && relays.at("expires") == 87400 &&
          relays.at("credential") == "MCLPU8oAcJe2nrTOK98sT5a7wqY=");
    for (auto host : {Mode::Automatic, Mode::Relay, Mode::Direct})
        for (auto client : {Mode::Automatic, Mode::Relay, Mode::Direct}) {
            auto ice = ice_settings(host, client, relays, {}, true);
            if ((host == Mode::Direct && client == Mode::Relay) ||
                (host == Mode::Relay && client == Mode::Direct))
                check(!ice);
            else
                check(ice && ice->mode == (host == Mode::Automatic ? client : host) &&
                      ice->servers.size() == 2 && ice->servers.at(1).user == "87400:device");
        }
    check(proxy_url("proxy.example.com:8080") == "http://proxy.example.com:8080");
    check(proxy_url("http=web.example.com:80;https=secure.example.com:8443") ==
          "http://secure.example.com:8443");
    check(proxy_url("first.example.com:3128; second.example.com:3128") == "http://first.example.com:3128");
    check(!proxy_url("ftp=files.example.com:21"));
    auto code = user_code();
    check(normalize("wdjb mjht") == "WDJB-MJHT" && normalize("WDJB-MJHT") == "WDJB-MJHT" &&
          normalize(code) == code);
    check(format_time(0) == "1970-01-01 00:00 UTC" && format_time(1798000000) == "2026-12-23 04:26 UTC");
    check(local_path("/device?code=AB") == "/device?code=AB" && local_path("//remote.test") == "/" &&
          local_path("https://remote.test") == "/" && local_path("/\\remote") == "/");
    Profile profile{arc::identity::Device::generate(), arc::wire::DeviceRole::Client, "Client", "Mac"};
    auto nonce = challenge();
    auto response = profile.authenticate(broker, nonce);
    auto signature = response.at("signature").get<std::string>();
    check(profile.key.public_key().verify(arc::identity::Proof::broker(broker.origin, decode_nonce(nonce)),
                                          signature));
    check(!profile.key.public_key().verify(arc::identity::Proof::broker(other.origin, decode_nonce(nonce)),
                                           signature));
}
