// SPDX-License-Identifier: MPL-2.0
#include "turn.hpp"
#include "proxy_address.hpp"
namespace arc {
using View = std::string_view;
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
    auto [host, port] = address::split(url.substr(0, q), relay == Type::TurnTls ? 5349 : 3478);
    return {host, port, relay};
}
rtc::ProxyServer http_proxy(View url) {
    auto proxy = address::proxy(url);
    using Type = rtc::ProxyServer::Type;
    if (proxy.user.empty())
        return {Type::Http, proxy.host, proxy.port};
    return {Type::Http, proxy.host, proxy.port, proxy.user, proxy.password};
}
} // namespace arc
