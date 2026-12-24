// SPDX-License-Identifier: MPL-2.0
#include "igd.hpp"
#include <boost/asio/ip/multicast.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <pugixml.hpp>
#include <charconv>
#include <stdexcept>

namespace arc::ice {
namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using namespace std::chrono_literals;
using Tcp = ip::tcp;
using Error = boost::system::error_code;
struct Url {
    Tcp::endpoint endpoint;
    std::string path;
    std::string authority() const {
        return endpoint.address().to_string() + ":" + std::to_string(endpoint.port());
    }
};
uint16_t number(std::string_view text) {
    uint16_t value;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !value)
        throw std::invalid_argument("invalid IGD port or error code");
    return value;
}
// A discovery response may select the HTTP port and resource, never the
// host. Do not follow redirects, resolve names or accept another authority.
Url resolve(Url base, std::string_view reference) {
    if (reference.empty() || reference.starts_with("//") ||
        reference.find_first_of(" \t\r\n\\#") != reference.npos)
        throw std::invalid_argument("invalid IGD resource");
    if (reference.starts_with("http://")) {
        reference.remove_prefix(7);
        auto slash = reference.find('/');
        auto authority = reference.substr(0, slash);
        auto colon = authority.find(':');
        if (authority.substr(0, colon) != base.endpoint.address().to_string())
            throw std::invalid_argument("foreign IGD resource");
        base.endpoint.port(colon == authority.npos ? 80 : number(authority.substr(colon + 1)));
        reference = slash == reference.npos ? "/" : reference.substr(slash);
    } else if (reference.find(':') != reference.npos)
        throw std::invalid_argument("invalid IGD scheme");
    if (!reference.starts_with('/'))
        base.path.resize(base.path.rfind('/') + 1);
    else
        base.path.clear();
    base.path += reference;
    return base;
}
Url discover(asio::io_context &loop, Network network, ip::address_v4 local, std::stop_token stop) {
    if (stop.stop_requested())
        throw std::runtime_error("IGD discovery canceled");
    ip::udp::socket socket(loop, {local, 0});
    auto dest = network.discovery;
    if (dest.address().is_multicast())
        socket.set_option(ip::multicast::outbound_interface(local));
    auto request = "M-SEARCH * HTTP/1.1\r\nHOST: " + dest.address().to_string() + ":" +
                   std::to_string(dest.port()) +
                   "\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                   "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    socket.send_to(asio::buffer(request), dest);
    auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        std::array<char, 8192> packet;
        Endpoint sender;
        size_t length = 0;
        Error error;
        asio::steady_timer timer(loop, deadline);
        loop.restart();
        timer.async_wait([&](Error ec) {
            if (!ec)
                socket.cancel();
        });
        socket.async_receive_from(asio::buffer(packet), sender, [&](Error ec, size_t count) {
            error = ec;
            length = count;
            timer.cancel();
        });
        {
            std::stop_callback cancel(stop, [&] { loop.stop(); });
            loop.run();
        }
        if (stop.stop_requested()) {
            socket.cancel();
            timer.cancel();
            loop.restart();
            loop.run();
            throw std::runtime_error("IGD discovery canceled");
        }
        if (error == asio::error::operation_aborted)
            break;
        if (error)
            throw boost::system::system_error(error);
        if (sender.address() != network.gateway.address())
            continue;
        http::response_parser<http::empty_body> parser;
        parser.skip(true);
        parser.put(asio::buffer(packet.data(), length), error);
        if (error || !parser.is_done() || parser.get().result() != http::status::ok)
            continue;
        auto location = std::string(parser.get()[http::field::location]);
        if (!location.starts_with("http://"))
            continue;
        try {
            return resolve({{sender.address(), 80}, "/"}, location);
        } catch (const std::invalid_argument &) {
            continue;
        }
    }
    throw std::runtime_error("IGD discovery timeout");
}
std::string_view name(pugi::xml_node node) {
    std::string_view qualified = node.name();
    return qualified.substr(qualified.rfind(':') + 1);
}
pugi::xml_node child(pugi::xml_node parent, std::string_view key) {
    for (auto node : parent.children())
        if (name(node) == key)
            return node;
    return {};
}
struct Fault : std::runtime_error {
    uint16_t code;
    explicit Fault(uint16_t code) : std::runtime_error("IGD error " + std::to_string(code)), code(code) {}
};
} // namespace

struct Igd::State {
    asio::io_context loop;
    Endpoint local;
    Url control;
    std::string service;

    std::stop_token stop;
    State(Network network, Endpoint local, std::stop_token stop) : local(local), stop(stop) {
        auto description = discover(loop, network, local.address().to_v4(), stop);
        auto doc = request(description, "", "");
        auto root = doc.document_element();
        if (name(root) != "root")
            throw std::runtime_error("missing IGD description");
        if (auto base = child(root, "URLBase"))
            description = resolve(description, base.child_value());
        for (auto type : {"urn:schemas-upnp-org:service:WANIPConnection:2",
                          "urn:schemas-upnp-org:service:WANIPConnection:1",
                          "urn:schemas-upnp-org:service:WANPPPConnection:1"}) {
            auto node = root.find_node([&](auto n) {
                return name(n) == "service" &&
                       std::string_view(child(n, "serviceType").child_value()) == type;
            });
            if (node) {
                service = type;
                control = resolve(description, child(node, "controlURL").child_value());
                return;
            }
        }
        throw std::runtime_error("no IGD connection service");
    }
    pugi::xml_document request(const Url &url, std::string action, std::string arguments) {
        if (stop.stop_requested() && action != "DeletePortMapping")
            throw std::runtime_error("IGD mapping canceled");
        beast::tcp_stream stream(loop);
        stream.socket().open(Tcp::v4());
        stream.socket().bind({local.address(), 0});
        http::request<http::string_body> req{action.empty() ? http::verb::get : http::verb::post, url.path,
                                             11};
        req.set(http::field::host, url.authority());
        req.keep_alive(false);
        if (!action.empty()) {
            req.set(http::field::content_type, "text/xml; charset=\"utf-8\"");
            req.set("SOAPAction", "\"" + service + "#" + action + "\"");
            req.body() = "<?xml version=\"1.0\"?>"
                         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                         "<s:Body><u:" +
                         action + " xmlns:u=\"" + service + "\">" + arguments + "</u:" + action +
                         "></s:Body></s:Envelope>";
            req.prepare_payload();
        }
        beast::flat_buffer buffer;
        http::response_parser<http::string_body> response;
        response.body_limit(256 * 1024);
        Error result;
        loop.restart();
        auto deadline = std::chrono::steady_clock::now() + 3s;
        stream.expires_at(deadline);
        stream.async_connect(url.endpoint, [&](Error ec) {
            if ((result = ec))
                return;
            stream.expires_at(deadline);
            http::async_write(stream, req, [&](Error ec, size_t) {
                if ((result = ec))
                    return;
                stream.expires_at(deadline);
                http::async_read(stream, buffer, response, [&](Error ec, size_t) { result = ec; });
            });
        });
        loop.run();
        if (result)
            throw boost::system::system_error(result);
        auto &res = response.get();
        pugi::xml_document doc;
        if (!doc.load_buffer(res.body().data(), res.body().size()))
            throw std::runtime_error("invalid IGD XML");
        auto body = child(doc.document_element(), "Body");
        if (auto fault = child(body, "Fault")) {
            auto detail = child(child(fault, "detail"), "UPnPError");
            throw Fault(number(child(detail, "errorCode").child_value()));
        }
        if (res.result() != http::status::ok || (!action.empty() && !child(body, action + "Response")))
            throw std::runtime_error("unexpected IGD HTTP reply");
        return doc;
    }
    ip::address_v4 external() {
        auto doc = request(control, "GetExternalIPAddress", "");
        auto response = child(child(doc.document_element(), "Body"), "GetExternalIPAddressResponse");
        auto address = ip::make_address_v4(child(response, "NewExternalIPAddress").child_value());
        if (!external_address(address))
            throw std::runtime_error("IGD is behind another NAT");
        return address;
    }
    std::string key(uint16_t port) {
        return "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) +
               "</NewExternalPort><NewProtocol>UDP</NewProtocol>";
    }
    Lease add(ip::address_v4 address, uint16_t port, bool any, bool permanent) {
        auto arguments = key(port) + "<NewInternalPort>" + std::to_string(local.port()) +
                         "</NewInternalPort><NewInternalClient>" + local.address().to_string() +
                         "</NewInternalClient><NewEnabled>1</NewEnabled>"
                         "<NewPortMappingDescription>DesktopArc session</NewPortMappingDescription>"
                         "<NewLeaseDuration>" +
                         (permanent ? "0" : "600") + "</NewLeaseDuration>";
        auto doc = request(control, any ? "AddAnyPortMapping" : "AddPortMapping", arguments);
        if (any) {
            auto response = child(child(doc.document_element(), "Body"), "AddAnyPortMappingResponse");
            port = number(child(response, "NewReservedPort").child_value());
        }
        auto renew = permanent ? Time::max() : std::chrono::steady_clock::now() + 300s;
        return {local, {address, port}, renew, Protocol::Upnp};
    }
};
Igd::Igd(Network network, Endpoint local, std::stop_token stop)
    : state(std::make_unique<State>(network, local, stop)) {}
Igd::~Igd() = default;
Lease Igd::create() {
    auto address = state->external();
    bool any = false, permanent = false;
    for (;;) {
        try {
            return state->add(address, state->local.port(), any, permanent);
        } catch (const Fault &error) {
            if (!any && error.code == 718 && state->service.ends_with(":2"))
                any = true;
            else if (!permanent && error.code == 725)
                permanent = true;
            else
                throw;
        }
    }
}
Lease Igd::renew(Endpoint external) {
    return state->add(state->external(), external.port(), false, false);
}
void Igd::remove(uint16_t port) {
    state->request(state->control, "DeletePortMapping", state->key(port));
}
} // namespace arc::ice
