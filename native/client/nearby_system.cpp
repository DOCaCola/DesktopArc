// SPDX-License-Identifier: MPL-2.0
#include "nearby.hpp"
#include <algorithm>
#include <cerrno>
#include <dns_sd.h>
#include <iostream>
#include <map>
#include <memory>
#include <poll.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

// macOS keeps one query for all programs and holds the answers. Queries from
// sockets of our own would reach every program that listens for mDNS as a new
// connection each time. A network filter that inspects new connections then
// delays all traffic of the computer, including a running session.
namespace arc::discovery {
namespace {
constexpr auto service_type = "_desktoparc._tcp", domain = "local.";

void check(DNSServiceErrorType error) {
    if (error)
        throw std::runtime_error("DNS service error " + std::to_string(error));
}
struct Release {
    void operator()(DNSServiceRef operation) const { DNSServiceRefDeallocate(operation); }
};
using Operation = std::unique_ptr<std::remove_pointer_t<DNSServiceRef>, Release>;

// A changed record can arrive before the system withdraws the old one.
class Record {
    std::vector<std::vector<uint8_t>> values;

  public:
    void apply(bool added, std::vector<uint8_t> value) {
        std::erase(values, value);
        if (added)
            values.push_back(std::move(value));
    }
    template <class Read> auto read(Read parse) const {
        return values.empty() ? decltype(parse(values.back())){} : parse(values.back());
    }
};

class Services {
    struct Instance {
        Services &services;
        const uint32_t interface;
        Advertisement found;
        Record location, text;
        Operation location_query, text_query, address_query;

        Instance(Services &services, uint32_t interface, const char *name)
            : services(services), interface(interface), found{name, {}, {}, {}} {
            char full[kDNSServiceMaxDomainName];
            check(DNSServiceConstructFullName(full, name, service_type, domain));
            auto query = [&](uint16_t type) {
                return services.start(DNSServiceQueryRecord, interface, full, type, kDNSServiceClass_IN,
                                      &Services::record, this);
            };
            location_query = query(kDNSServiceType_SRV);
            text_query = query(kDNSServiceType_TXT);
        }
        void locate(std::optional<Location> location) {
            if (location == found.location)
                return;
            address_query.reset();
            found.addresses.clear();
            found.location = std::move(location);
            if (found.location)
                address_query = services.start(DNSServiceGetAddrInfo, interface,
                                               kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6,
                                               found.location->target.c_str(), &Services::address, this);
        }
    };
    // Declared first because the other operations use this connection.
    Operation connection;
    Operation search;
    std::map<std::pair<std::string, uint32_t>, Instance> instances;
    std::exception_ptr failure;
    bool changed = false;

    template <class Begin, class... Args> Operation start(Begin begin, uint32_t interface, Args... args) {
        auto operation = connection.get();
        check(begin(&operation, kDNSServiceFlagsShareConnection, interface, args...));
        return Operation(operation);
    }
    template <class Apply> void apply(DNSServiceErrorType error, Apply change) noexcept try {
        check(error);
        change();
        changed = true;
    } catch (...) {
        failure = std::current_exception();
    }
    static void instance(DNSServiceRef, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error,
                         const char *name, const char *, const char *, void *context) {
        auto &self = *static_cast<Services *>(context);
        self.apply(error, [&] {
            if (flags & kDNSServiceFlagsAdd)
                self.instances.try_emplace({name, interface}, self, interface, name);
            else
                self.instances.erase({name, interface});
        });
    }
    static void record(DNSServiceRef, DNSServiceFlags flags, uint32_t, DNSServiceErrorType error,
                       const char *, uint16_t type, uint16_t, uint16_t size, const void *data, uint32_t,
                       void *context) {
        auto &item = *static_cast<Instance *>(context);
        if (error == kDNSServiceErr_NoSuchRecord)
            return;
        item.services.apply(error, [&] {
            auto bytes = static_cast<const uint8_t *>(data);
            auto &record = type == kDNSServiceType_SRV ? item.location : item.text;
            record.apply(flags & kDNSServiceFlagsAdd, {bytes, bytes + size});
            if (type == kDNSServiceType_SRV)
                item.locate(record.read(discovery::location));
            else
                item.found.text = record.read(attributes);
        });
    }
    static void address(DNSServiceRef, DNSServiceFlags flags, uint32_t, DNSServiceErrorType error,
                        const char *, const sockaddr *source, uint32_t, void *context) {
        auto &item = *static_cast<Instance *>(context);
        // The computer has no address of this family.
        if (error == kDNSServiceErr_NoSuchRecord)
            return;
        item.services.apply(error, [&] {
            auto value = numeric(source, source->sa_family);
            if (flags & kDNSServiceFlagsAdd)
                item.found.addresses.insert(value);
            else
                item.found.addresses.erase(value);
        });
    }

  public:
    Services() {
        DNSServiceRef shared;
        check(DNSServiceCreateConnection(&shared));
        connection.reset(shared);
        search = start(DNSServiceBrowse, kDNSServiceInterfaceIndexAny, service_type, domain,
                       &Services::instance, static_cast<void *>(this));
    }
    // Returns when the other end of the stop pipe closes.
    template <class Publish> void run(int stop, Publish publish) {
        pollfd waiting[]{{DNSServiceRefSockFD(connection.get()), POLLIN, 0}, {stop, POLLIN, 0}};
        for (;;) {
            // Apply all waiting results before publishing them.
            if (poll(waiting, 2, changed ? 0 : -1) < 0) {
                if (errno == EINTR)
                    continue;
                throw std::system_error(errno, std::generic_category(), "waiting for nearby computers");
            }
            if (waiting[1].revents)
                return;
            if (waiting[0].revents) {
                check(DNSServiceProcessResult(connection.get()));
                if (failure)
                    std::rethrow_exception(failure);
            } else if (std::exchange(changed, false)) {
                std::vector<Advertisement> found;
                for (auto &[key, item] : instances)
                    found.push_back(item.found);
                publish(found);
            }
        }
    }
};
} // namespace

void browse(std::stop_token stop, const Report &report) {
    int ends[2];
    if (pipe(ends))
        throw std::system_error(errno, std::generic_category(), "starting local discovery");
    auto close_end = [](int *end) { close(*end); };
    std::unique_ptr<int, decltype(close_end)> stopped(&ends[0], close_end), running(&ends[1], close_end);
    std::stop_callback cancel(stop, [&] { running.reset(); });
    Directory directory;
    auto publish = [&](std::span<const Advertisement> found) {
        for (auto &change : directory.update(found, local_network().subnets))
            report(change);
    };
    while (!stop.stop_requested()) {
        try {
            Services().run(ends[0], publish);
        } catch (const std::exception &error) {
            // The system service restarted or the user has not allowed access yet.
            std::clog << "Local discovery interrupted (" << error.what() << ")\n";
            publish({});
            pollfd waiting{ends[0], POLLIN, 0};
            poll(&waiting, 1, 5000);
        }
    }
}
} // namespace arc::discovery
