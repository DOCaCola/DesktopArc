// SPDX-License-Identifier: MPL-2.0
#include "protocol.hpp"
#include <boost/asio/ip/address_v6.hpp>
#include <boost/beast/http.hpp>
#include <openssl/rand.h>
#include <charconv>
#include <ctime>

namespace arc::broker {
namespace {
std::string b64(std::span<const unsigned char> input) {
    std::string out(4 * ((input.size() + 2) / 3) + 1, '\0');
    int size =
        EVP_EncodeBlock(reinterpret_cast<unsigned char *>(out.data()), input.data(), int(input.size()));
    if (size <= 0)
        throw std::runtime_error("broker encoding");
    out.resize(size);
    return out;
}
template <size_t N> auto random_bytes() {
    std::array<unsigned char, N> input;
    if (RAND_bytes(input.data(), N) != 1)
        throw std::runtime_error("broker entropy");
    return input;
}
} // namespace
Address Address::parse(View input) {
    if (!input.starts_with("https://") || input.find_first_of("\t\r\n\\ ") != View::npos ||
        input.find('\0') != View::npos)
        throw std::invalid_argument("invalid broker URL");
    input.remove_prefix(8);
    auto hash = input.find('#');
    std::optional<identity::Fingerprint> pin;
    if (hash != View::npos && hash + 1 < input.size()) {
        auto fragment = input.substr(hash + 1);
        if (!fragment.starts_with("sha256="))
            throw std::invalid_argument("expected certificate pin");
        pin = identity::Fingerprint::parse(fragment.substr(7));
    }
    auto authority = input.substr(0, input.find_first_of("/?#"));
    std::string host, canonical;
    if (authority.starts_with('[')) {
        auto end = authority.find(']');
        if (end == View::npos || authority.find('%') != View::npos)
            throw std::invalid_argument("invalid broker IPv6 address");
        boost::system::error_code error;
        auto address = boost::asio::ip::make_address_v6(std::string(authority.substr(1, end - 1)), error);
        if (error)
            throw std::invalid_argument("invalid broker IPv6 address");
        host = address.to_string();
        canonical = "[" + host + "]";
        authority.remove_prefix(end + 1);
    } else {
        host = authority.substr(0, authority.find(':'));
        if (host.empty() ||
            host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") !=
                std::string::npos)
            throw std::invalid_argument("invalid broker host");
        for (char &c : host)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        canonical = host;
        authority.remove_prefix(host.size());
    }
    uint16_t port = 443;
    if (!authority.empty()) {
        if (!authority.starts_with(':'))
            throw std::invalid_argument("invalid broker authority");
        auto end = authority.data() + authority.size();
        auto [p, ec] = std::from_chars(authority.data() + 1, end, port);
        if (ec != std::errc{} || p != end || !port)
            throw std::invalid_argument("invalid broker port");
        if (port != 443)
            canonical += ":" + std::to_string(port);
    }
    return {"https://" + canonical, canonical, host, port, pin};
}
std::string decode_nonce(View text) {
    if (text.size() != 44 || text.back() != '=')
        throw std::invalid_argument("invalid broker challenge");
    std::array<unsigned char, 33> bytes;
    if (EVP_DecodeBlock(bytes.data(), reinterpret_cast<const unsigned char *>(text.data()), 44) != 33 ||
        b64(std::span(bytes).first(32)) != text)
        throw std::invalid_argument("invalid broker challenge");
    return {reinterpret_cast<const char *>(bytes.data()), 32};
}
std::string challenge() {
    return b64(random_bytes<32>());
}
std::string random_token() {
    auto token = challenge();
    token.pop_back();
    std::replace(token.begin(), token.end(), '+', '-');
    std::replace(token.begin(), token.end(), '/', '_');
    return token;
}
std::string random_id() {
    auto bytes = random_bytes<16>();
    std::string id;
    constexpr char digits[] = "0123456789abcdef";
    for (auto byte : bytes) {
        id += digits[byte >> 4];
        id += digits[byte & 15];
    }
    return id;
}
Json Profile::describe() const {
    return {{"key", key.public_key().encode()},
            {"role", role == wire::DeviceRole::Host ? "host" : "client"},
            {"name", name},
            {"platform", platform}};
}
Json Profile::authenticate(const Address &broker, View encoded_nonce) const {
    auto nonce = decode_nonce(encoded_nonce);
    auto message = describe();
    message.erase("role");
    message["type"] = "authenticate";
    message["protocol_major"] = protocol_major;
    message["signature"] = key.sign(identity::Proof::broker(broker.origin, nonce));
    return message;
}
Json Profile::poll(const Address &broker, View code) const {
    return {{"device_code", code}, {"signature", key.sign(identity::Proof::enrollment(broker.origin, code))}};
}
Json Profile::enroll(const Address &broker, View token) const {
    auto message = describe();
    message["token"] = token;
    message["signature"] = key.sign(identity::Proof::enrollment(broker.origin, token));
    return message;
}
Response parse_response(View bytes) {
    namespace http = boost::beast::http;
    http::response_parser<http::string_body> parser;
    parser.body_limit(body_limit);
    parser.eager(true);
    boost::system::error_code ec;
    parser.put(boost::asio::buffer(bytes.data(), bytes.size()), ec);
    if (ec && ec != http::error::need_more)
        throw boost::system::system_error(ec);
    if (!parser.got_some())
        throw std::invalid_argument("empty HTTP response");
    if (!parser.is_done()) {
        ec.clear();
        parser.put_eof(ec);
        if (ec)
            throw boost::system::system_error(ec);
    }
    auto result = parser.release();
    return {result.result_int(), std::move(result.body())};
}
std::optional<Settings> ice_settings(Mode host, Mode client, const Json &relays,
                                     std::optional<std::string> proxy, bool mapping) {
    if (host != Mode::Automatic && client != Mode::Automatic && client != host)
        return {};
    wire::check(relays, wire::Field::Relays);
    Settings settings{host == Mode::Automatic ? client : host, {}, std::move(proxy), mapping};
    for (auto &url : relays.at("urls"))
        settings.servers.push_back({url, relays.at("username"), relays.at("credential")});
    return settings;
}
std::optional<std::string> proxy_url(View list) {
    View first;
    while (!list.empty()) {
        auto end = list.find_first_of("; ");
        auto entry = list.substr(0, end);
        if (entry.starts_with("https=")) {
            first = entry.substr(6);
            break;
        }
        if (first.empty() && entry.find('=') == View::npos)
            first = entry;
        if (end == View::npos)
            break;
        list.remove_prefix(end + 1);
    }
    if (first.empty())
        return {};
    if (first.starts_with("http://"))
        first.remove_prefix(7);
    return "http://" + std::string(first);
}
std::string normalize(View typed) {
    std::string letters;
    for (char c : typed) {
        if (c >= 'a' && c <= 'z')
            letters += char(c - 'a' + 'A');
        if (c >= 'A' && c <= 'Z')
            letters += c;
    }
    if (letters.size() == 8)
        letters.insert(4, "-");
    return letters;
}
std::string user_code() {
    constexpr View alphabet = "BCDFGHJKLMNPQRSTVWXZ";
    std::string code;
    while (code.size() < 8)
        for (auto byte : random_bytes<16>()) {
            if (byte < 256 - 256 % alphabet.size())
                code += alphabet[byte % alphabet.size()];
            if (code.size() == 8)
                break;
        }
    return normalize(code);
}
std::string local_path(View next) {
    if (!next.starts_with('/') || next.starts_with("//") || next.find('\\') != View::npos ||
        std::ranges::any_of(next, [](unsigned char c) { return c < 32 || c == 127; }))
        return "/";
    return std::string(next);
}
std::string format_time(uint64_t seconds) {
    auto time = static_cast<std::time_t>(seconds);
    std::tm utc;
#ifdef _WIN32
    if (gmtime_s(&utc, &time) != 0)
#else
    if (!gmtime_r(&time, &utc))
#endif
        throw std::invalid_argument("invalid broker date");
    char date[32];
    if (!std::strftime(date, sizeof date, "%Y-%m-%d %H:%M UTC", &utc))
        throw std::invalid_argument("invalid broker year");
    return date;
}
Json relays_for(const std::optional<RelayConfig> &config, View device, uint64_t now) {
    if (!config)
        return {{"urls", Json::array()}, {"username", ""}, {"credential", ""}, {"expires", 0u}};
    auto expires = now + 86400;
    auto user = std::to_string(expires) + ":" + std::string(device);
    std::array<unsigned char, 20> mac;
    size_t size;
    auto &secret = config->secret;
    if (!EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA1", nullptr, secret.data(), secret.size(),
                   reinterpret_cast<const unsigned char *>(user.data()), user.size(), mac.data(), mac.size(),
                   &size) ||
        size != mac.size())
        throw std::runtime_error("TURN credentials");
    return {{"urls", config->urls}, {"username", user}, {"credential", b64(mac)}, {"expires", expires}};
}
} // namespace arc::broker
