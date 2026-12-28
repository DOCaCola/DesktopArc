// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "igd.hpp"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <openssl/rand.h>
#include <algorithm>
#include <charconv>
#include <iostream>
#include <vector>

namespace arc::ice {
using namespace std::chrono_literals;
bool usable(Platform platform, std::string_view name, std::string_view description, ip::address address) {
    if (platform == Platform::Mac) {
        if (name.starts_with("bridge")) {
            unsigned number;
            auto [end, error] = std::from_chars(name.data() + 6, name.data() + name.size(), number);
            if (error == std::errc{} && end == name.data() + name.size() && number >= 100)
                return false;
        }
        if (name.starts_with("vmenet") || name.starts_with("vmnet") || name.starts_with("vboxnet"))
            return false;
    }
    if (platform == Platform::Windows &&
        (name == "vEthernet (Default Switch)" || name.starts_with("vEthernet (WSL") ||
         description.starts_with("VirtualBox Host-Only Ethernet Adapter") ||
         description.starts_with("VMware Virtual Ethernet Adapter")))
        return false;
    if (address.is_v6())
        return (address.to_v6().to_bytes()[0] & 0xe0) == 0x20;
    return !address.is_loopback() && !address.is_unspecified() && !address.is_multicast() &&
           (address.to_v4().to_uint() >> 16) != 0xa9fe;
}
bool external_address(ip::address_v4 address) {
    auto b = address.to_bytes();
    return b[0] != 0 && b[0] != 10 && b[0] != 127 && b[0] < 224 && !(b[0] == 100 && (b[1] & 192) == 64) &&
           !(b[0] == 169 && b[1] == 254) && !(b[0] == 172 && (b[1] & 240) == 16) &&
           !(b[0] == 192 && b[1] == 168);
}
std::string Lease::candidate() const {
    // Server-reflexive candidate for the existing UDP host socket.
    return "candidate:arcmap 1 UDP 1694498815 " + external.address().to_string() + " " +
           std::to_string(external.port()) + " typ srflx raddr " + local.address().to_string() + " rport " +
           std::to_string(local.port());
}
namespace {
using Bytes = std::vector<uint8_t>;
void field(Bytes &out, uint32_t value, size_t count) {
    while (count)
        out.push_back(uint8_t(value >> (8 * --count)));
}
uint32_t read(const Bytes &in, size_t start, size_t count) {
    uint32_t result = 0;
    for (size_t i = 0; i < count; ++i)
        result = (result << 8) | in.at(start + i);
    return result;
}
void mapped(Bytes &out, ip::address_v4 addr) {
    out.insert(out.end(), 10, 0);
    field(out, 65535, 2);
    field(out, addr.to_uint(), 4);
}
struct MappingError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
} // namespace
struct Mapping::State {
    boost::asio::io_context loop;
    ip::udp::socket socket{loop};
    std::array<uint8_t, 12> nonce;
    Lease current{};
    bool active = false;
    std::unique_ptr<Igd> igd;
    std::stop_token stop;
    State(Network network, std::span<const Endpoint> hosts, std::stop_token stop) : stop(stop) {
        auto gateway = network.gateway;
        if (!gateway.address().is_v4() || !gateway.port())
            throw std::invalid_argument("invalid gateway");
        socket.connect(gateway);
        auto source = socket.local_endpoint().address();
        auto host = std::find_if(hosts.begin(), hosts.end(),
                                 [&](auto &ep) { return ep.address() == source && ep.port(); });
        if (host == hosts.end())
            throw MappingError("no ICE socket on the gateway interface");
        current.local = *host;
        if (RAND_bytes(nonce.data(), nonce.size()) != 1)
            throw MappingError("mapping nonce generation failed");
        std::string failures;
        for (auto protocol : {Protocol::PCP, Protocol::NatPmp}) {
            current.protocol = protocol;
            try {
                update(600);
                return;
            } catch (const std::runtime_error &error) {
                failures += protocol == Protocol::PCP ? "PCP: " : ", NAT-PMP: ";
                failures += arc::diagnostic(error);
            }
        }
        try {
            igd = std::make_unique<Igd>(network, current.local, stop);
            current = igd->create();
            active = true;
        } catch (const std::exception &error) {
            throw MappingError(failures + ", UPnP: " + arc::diagnostic(error));
        }
    }

    Bytes exchange(const Bytes &request, size_t minimum, bool deleting = false) {
        // Match responses within each deadline. Late packets for an earlier
        // operation must neither extend the wait nor suppress a valid answer.
        for (auto delay : {250ms, 500ms, 1000ms}) {
            // Finish an in-flight allocation so that we can delete a granted
            // lease. Cancellation prevents retries and further allocations.
            if (!deleting && stop.stop_requested())
                throw MappingError("mapping canceled");
            socket.send(boost::asio::buffer(request));
            auto deadline = std::chrono::steady_clock::now() + delay;
            while (std::chrono::steady_clock::now() < deadline) {
                Bytes response(1100);
                boost::asio::steady_timer timer(loop, deadline);
                boost::system::error_code result;
                loop.restart();
                socket.async_receive(boost::asio::buffer(response), [&](auto ec, size_t size) {
                    result = ec;
                    response.resize(size);
                    timer.cancel();
                });
                timer.async_wait([&](auto ec) {
                    if (!ec)
                        socket.cancel();
                });
                loop.run();
                if (result == boost::asio::error::operation_aborted)
                    break;
                if (result)
                    throw boost::system::system_error(result);
                if (response.size() < 4 || response[1] != (request[1] | 0x80))
                    continue;
                if (response[0] != request[0] || read(response, 2, 2) != 0)
                    throw MappingError("gateway rejected request");
                if (response.size() < minimum)
                    throw MappingError("truncated gateway reply");
                if (request[0] == 2) {
                    if (!std::equal(request.begin() + 24, request.begin() + 42, response.begin() + 24))
                        continue;
                } else if (request[1] == 1 && read(response, 8, 2) != current.local.port())
                    continue;
                return response;
            }
        }
        throw MappingError("gateway timeout");
    }
    void update(uint32_t seconds) {
        if (igd) {
            if (seconds)
                current = igd->renew(current.external);
            else {
                igd->remove(current.external.port());
                active = false;
            }
            return;
        }
        const auto local = current.local;
        uint32_t granted;
        uint16_t port;
        ip::address_v4 address;
        if (current.protocol == Protocol::PCP) {
            Bytes request{2, 1, 0, 0};
            field(request, seconds, 4);
            mapped(request, local.address().to_v4());
            request.insert(request.end(), nonce.begin(), nonce.end());
            field(request, 17u << 24, 4);
            field(request, local.port(), 2);
            field(request, seconds ? current.external.port() : 0, 2);
            mapped(request, seconds && active ? current.external.address().to_v4() : ip::address_v4{});
            auto response = exchange(request, 60, !seconds);
            granted = read(response, 4, 4);
            port = read(response, 42, 2);
            if (seconds && (!std::all_of(response.begin() + 44, response.begin() + 54, [](auto x) {
                    return x == 0;
                }) || read(response, 54, 2) != 65535))
                throw MappingError("expected an IPv4 mapping");
            address = ip::address_v4(read(response, 56, 4));
        } else {
            if (seconds) {
                auto info = exchange({0, 0}, 12);
                address = ip::address_v4(read(info, 8, 4));
                if (!external_address(address))
                    throw MappingError("gateway is behind another NAT");
            }
            Bytes request{0, 1, 0, 0};
            field(request, local.port(), 2);
            field(request, seconds ? (active ? current.external.port() : local.port()) : 0, 2);
            field(request, seconds, 4);
            auto response = exchange(request, 16, !seconds);
            port = read(response, 10, 2);
            granted = read(response, 12, 4);
        }
        if (!seconds) {
            if (granted)
                throw MappingError("gateway retained the lease");
            active = false;
            return;
        }
        if (!port || !granted || !external_address(address))
            throw MappingError("unusable lease");
        current.external = {address, port};
        current.renew_after = std::chrono::milliseconds(500LL * granted);
        active = true;
    }
};
Mapping::Mapping(Network network, std::span<const Endpoint> hosts, std::stop_token stop)
    : state(std::make_unique<State>(network, hosts, stop)) {}
Mapping::~Mapping() {
    if (state->active) {
        try {
            remove();
        } catch (const std::exception &error) {
            std::cerr << "Deleting port mapping failed - " << arc::diagnostic(error) << '\n';
        }
    }
}
const Lease &Mapping::lease() const {
    if (!state->active)
        throw std::logic_error("lease already released");
    return state->current;
}
const Lease &Mapping::renew() {
    lease();
    state->update(600);
    return lease();
}
void Mapping::remove() {
    if (state->active)
        state->update(0);
}
struct MappingWorker::State {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::optional<Result> latest;
    Notices notices;
    std::function<void()> notify;
    std::jthread worker;

    void publish(std::optional<Result> result, Notices events = {}) {
        {
            std::lock_guard lock(mutex);
            if (result)
                latest = std::move(result);
            notices.renewal_failed |= events.renewal_failed;
            notices.endpoint_changed |= events.endpoint_changed;
        }
        if (notify)
            notify();
    }
    void run(std::stop_token stop, const Gateway &gateway, const std::vector<Endpoint> &hosts) {
        try {
            Mapping mapping(gateway(), hosts, stop);
            auto lease = mapping.lease();
            publish(lease);
            while (!stop.stop_requested()) {
                std::unique_lock lock(mutex);
                if (lease.renew_after == std::chrono::milliseconds::max())
                    wake.wait(lock, stop, [] { return false; });
                else
                    wake.wait_for(lock, stop, lease.renew_after, [] { return false; });
                lock.unlock();
                if (stop.stop_requested())
                    break;
                // A failed attempt leaves the last grant intact for retry and deletion.
                auto previous = lease.external;
                try {
                    lease = mapping.renew();
                } catch (const std::exception &) {
                    if (!stop.stop_requested())
                        publish(std::nullopt, {.renewal_failed = true});
                    continue;
                }
                publish(lease, {.endpoint_changed = lease.external != previous});
            }
            mapping.remove();
        } catch (const std::exception &error) {
            publish(arc::diagnostic(error));
        }
    }
    State(Gateway gateway, std::vector<Endpoint> hosts, std::function<void()> ready)
        : notify(std::move(ready)),
          worker([this, gateway = std::move(gateway), hosts = std::move(hosts)](std::stop_token stop) {
              run(stop, gateway, hosts);
          }) {}
};
MappingWorker::MappingWorker(Gateway gateway, std::vector<Endpoint> hosts, std::function<void()> notify)
    : state(std::make_unique<State>(std::move(gateway), std::move(hosts), std::move(notify))) {}
MappingWorker::~MappingWorker() = default;
std::optional<MappingWorker::Result> MappingWorker::poll() {
    std::lock_guard lock(state->mutex);
    return std::exchange(state->latest, std::nullopt);
}
MappingWorker::Notices MappingWorker::take_notices() {
    std::lock_guard lock(state->mutex);
    return std::exchange(state->notices, {});
}
} // namespace arc::ice
