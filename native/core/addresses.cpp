// SPDX-License-Identifier: MPL-2.0
#include "turn.hpp"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <charconv>
#include <stdexcept>

namespace arc {
namespace {
using View = std::string_view;
template <class T> T number(View s, int base) {
    T n;
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n, base);
    if (error != std::errc{} || end != s.data() + s.size())
        throw std::invalid_argument("invalid numeric field in address");
    return n;
}
std::pair<std::string, uint16_t> split(View input, uint16_t port) {
    View host;
    if (input.starts_with('[')) {
        auto end = input.find(']');
        if (end == View::npos)
            throw std::invalid_argument("unclosed IPv6 address");
        host = input.substr(1, end - 1);
        input.remove_prefix(end + 1);
        in6_addr ip{};
        if (host.find('\0') != View::npos || inet_pton(AF_INET6, std::string(host).c_str(), &ip) != 1)
            throw std::invalid_argument("invalid IPv6 address");
    } else {
        host = input.substr(0, input.find(':'));
        if (host.empty() ||
            host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._") !=
                View::npos)
            throw std::invalid_argument("invalid host");
        input.remove_prefix(host.size());
    }
    if (!input.empty()) {
        if (!input.starts_with(':'))
            throw std::invalid_argument("invalid endpoint suffix");
        port = number<uint16_t>(input.substr(1), 10);
        if (!port)
            throw std::invalid_argument("port zero");
    }
    return {std::string(host), port};
}
std::string unescape(View text) {
    std::string bytes;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%') {
            if (text.size() - i < 3)
                throw std::invalid_argument("truncated proxy credentials");
            bytes += char(number<uint8_t>(text.substr(i + 1, 2), 16));
            i += 2;
        } else
            bytes += text[i];
    }
    return bytes;
}
} // namespace
IceAddress IceAddress::parse(View url) {
    auto sep = url.find(':');
    if (sep == View::npos)
        throw std::invalid_argument("missing ICE scheme");
    auto scheme = url.substr(0, sep);
    url.remove_prefix(sep + 1);
    auto q = url.find('?');
    auto query = q == View::npos ? View{} : url.substr(q + 1);
    using Type = rtc::IceServer::RelayType;
    std::optional<Type> relay;
    if (scheme == "turn" && (query.empty() || query == "transport=udp"))
        relay = Type::TurnUdp;
    else if (scheme == "turn" && query == "transport=tcp")
        relay = Type::TurnTcp;
    else if (scheme == "turns" && (query.empty() || query == "transport=tcp"))
        relay = Type::TurnTls;
    else if (scheme != "stun" || !query.empty())
        throw std::invalid_argument("unsupported ICE scheme or transport");
    auto [host, port] = split(url.substr(0, q), relay == Type::TurnTls ? 5349 : 3478);
    return {host, port, relay};
}
rtc::ProxyServer http_proxy(View url) {
    if (!url.starts_with("http://"))
        throw std::invalid_argument("expected HTTP proxy URL");
    url.remove_prefix(7);
    if (url.ends_with('/'))
        url.remove_suffix(1);
    auto at = url.find('@');
    auto [host, port] = split(at == View::npos ? url : url.substr(at + 1), 80);
    using Type = rtc::ProxyServer::Type;
    if (at == View::npos)
        return {Type::Http, host, port};
    auto auth = url.substr(0, at);
    auto sep = auth.find(':');
    auto user = unescape(auth.substr(0, sep));
    if (user.empty() || user.find(':') != user.npos)
        throw std::invalid_argument("invalid proxy user");
    return {Type::Http, host, port, user, sep == View::npos ? "" : unescape(auth.substr(sep + 1))};
}
} // namespace arc
