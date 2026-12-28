// SPDX-License-Identifier: MPL-2.0
#include "advertise.hpp"
#include "log.hpp"
#include <ws2tcpip.h>
#include "adapters.hpp"
#include <netlistmgr.h>
#include <windns.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <cstring>
#include <set>

namespace arc::host {
using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;
namespace {
std::wstring wide(std::string_view value) {
    return std::filesystem::path(std::u8string(value.begin(), value.end())).native();
}
void check(HRESULT hr) {
    if (FAILED(hr))
        throw std::system_error(int(hr), std::system_category(), "enumerate LAN profiles");
}
std::vector<Interface> profiles() {
    ComPtr<INetworkListManager> manager;
    check(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&manager)));
    ComPtr<IEnumNetworkConnections> connections;
    check(manager->GetNetworkConnections(&connections));
    std::vector<Interface> interfaces;
    for (;;) {
        ComPtr<INetworkConnection> connection;
        ULONG count = 0;
        check(connections->Next(1, &connection, &count));
        if (!count)
            break;
        ComPtr<INetwork> network;
        check(connection->GetNetwork(&network));
        NLM_NETWORK_CATEGORY category;
        check(network->GetCategory(&category));
        GUID id;
        check(connection->GetAdapterId(&id));
        NET_LUID luid;
        NET_IFINDEX index;
        if (ConvertInterfaceGuidToLuid(&id, &luid) || ConvertInterfaceLuidToIndex(&luid, &index))
            continue;
        bool trusted = category == NLM_NETWORK_CATEGORY_PRIVATE || category == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED;
        interfaces.push_back({index, trusted});
    }
    return interfaces;
}

std::map<uint32_t, Advertisement> advertisements() {
    auto trusted = eligible(profiles());
    auto macs = wake_mac_addresses();
    std::map<uint32_t, Advertisement> result;
    visit_adapters([&](auto &adapter) {
        auto index = adapter.IfIndex ? adapter.IfIndex : adapter.Ipv6IfIndex;
        if (adapter.IfType == IF_TYPE_SOFTWARE_LOOPBACK || !trusted.contains(index))
            return;
        Advertisement addresses{macs};
        IPv6Choice ipv6;
        for (auto item = adapter.FirstUnicastAddress; item; item = item->Next) {
            if (item->DadState != IpDadStatePreferred)
                continue;
            auto address = item->Address.lpSockaddr;
            if (address->sa_family == AF_INET && !addresses.v4) {
                addresses.v4 = reinterpret_cast<sockaddr_in *>(address)->sin_addr.s_addr;
            } else if (address->sa_family == AF_INET6) {
                auto &ip = reinterpret_cast<sockaddr_in6 *>(address)->sin6_addr;
                std::array<uint8_t, 16> bytes;
                std::memcpy(bytes.data(), &ip, sizeof ip);
                ipv6.consider(bytes, IN6_IS_ADDR_LINKLOCAL(&ip), item->SuffixOrigin == IpSuffixOriginRandom);
            }
        }
        addresses.v6 = ipv6.address;
        if (addresses.v4 || addresses.v6)
            result.emplace(index, addresses);
    });
    return result;
}
using Instance = std::unique_ptr<DNS_SERVICE_INSTANCE, decltype(&DnsServiceFreeInstance)>;
Instance build(discovery::Service service, const Advertisement &addresses) {
    service.adapters = addresses.macs;
    auto name = instance_label(service.instance) + L"._desktoparc._tcp.local.";
    auto host = wide(service.hostname());
    std::vector<std::wstring> keys, values;
    for (auto &[key, value] : service.text()) {
        keys.push_back(wide(key));
        values.push_back(wide(value));
    }
    std::vector<PCWSTR> names, data;
    for (size_t i = 0; i < keys.size(); ++i) {
        names.push_back(keys[i].c_str());
        data.push_back(values[i].c_str());
    }
    IP4_ADDRESS ipv4 = addresses.v4.value_or(0);
    IP6_ADDRESS ipv6{};
    if (addresses.v6)
        std::memcpy(&ipv6, addresses.v6->data(), sizeof ipv6);
    Instance instance(DnsServiceConstructInstance(name.c_str(), host.c_str(),
                      addresses.v4 ? &ipv4 : nullptr, addresses.v6 ? &ipv6 : nullptr, service.port, 0,
                      0, DWORD(names.size()), names.data(), data.data()), DnsServiceFreeInstance);
    if (!instance)
        throw std::runtime_error("construct LAN advertisement");
    return instance;
}
// An async operation retains both its request and its instance, even when
// the interface disappears while Windows is still registering the name.
struct Registration : std::enable_shared_from_this<Registration> {
    Instance instance;
    DNS_SERVICE_REGISTER_REQUEST request{};
    std::promise<void> done;
    std::atomic<bool> retired{false}, registered{false}, failed{false}, removing{false};
    using Reference = std::shared_ptr<Registration>;
    Registration(uint32_t index, const discovery::Service &service, const Advertisement &addresses)
        : instance(build(service, addresses)) {
        request.Version = DNS_QUERY_REQUEST_VERSION1;
        request.InterfaceIndex = index;
        request.pServiceInstance = instance.get();
        request.pRegisterCompletionCallback = complete;
    }
    static void WINAPI complete(DWORD status, void *context, PDNS_SERVICE_INSTANCE result) {
        Instance released(result, DnsServiceFreeInstance);
        std::unique_ptr<Reference> owner(static_cast<Reference *>(context));
        auto &self = **owner;
        if (status != ERROR_SUCCESS) {
            self.failed = true;
            log::write(log::Level::Warning, "LAN completion failed " + std::to_string(status));
            self.done.set_value();
            return;
        }
        if (self.removing) {
            log::write(log::Level::Info, "LAN advertisement removed");
            self.done.set_value();
        } else {
            log::write(log::Level::Info, "LAN advertisement registered");
            if (released) {
                self.instance = std::move(released);
                self.request.pServiceInstance = self.instance.get();
            }
            self.registered = true;
            if (self.retired)
                self.remove();
        }
    }
    void submit(bool remove) {
        auto pending = new Reference(shared_from_this());
        request.pQueryContext = pending;
        auto status = remove ? DnsServiceDeRegister(&request, nullptr) : DnsServiceRegister(&request, nullptr);
        if (status != DNS_REQUEST_PENDING) {
            delete pending;
            failed = true;
            log::write(log::Level::Warning, "LAN request failed " + std::to_string(status));
            done.set_value();
        }
    }
    void remove() {
        retired = true;
        if (registered && !removing.exchange(true))
            submit(true);
    }
};
void run(std::stop_token cancel, discovery::Service service) {
    check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    struct Cleanup { ~Cleanup() { CoUninitialize(); } } cleanup;
    struct Record {
        Advertisement advertisement;
        Registration::Reference registration;
    };
    std::map<uint32_t, Record> active;
    PendingRemovals removing;
    std::mutex mutex;
    std::condition_variable_any wait;
    while (!cancel.stop_requested()) {
        std::map<uint32_t, Advertisement> wanted;
        log::attempt([&] { wanted = advertisements(); });
        std::erase_if(active, [&](auto &item) {
            auto &[index, record] = item;
            if (record.registration->failed)
                log::write(log::Level::Warning, "LAN registration failed");
            else if (wanted.contains(index) && record.advertisement == wanted.at(index))
                return false;
            removing.add(index, record.registration->done.get_future());
            record.registration->remove();
            return true;
        });
        // Share one deadline across interfaces. A slow goodbye remains
        // pending across refreshes, even if its interface comes back.
        removing.drain(std::chrono::steady_clock::now() + 2s);
        for (auto &[index, addresses] : wanted) {
            if (active.contains(index) || removing.contains(index))
                continue;
            log::attempt([&] {
                auto registration = std::make_shared<Registration>(index, service, addresses);
                active.emplace(index, Record{addresses, registration});
                registration->submit(false);
            });
        }
        std::unique_lock lock(mutex);
        wait.wait_for(lock, cancel, 5s, [] { return false; });
    }
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    for (auto &[index, record] : active) {
        removing.add(index, record.registration->done.get_future());
        record.registration->remove();
    }
    if (!removing.drain(deadline))
        log::write(log::Level::Warning, "LAN removal timed out");
}
} // namespace

void IPv6Choice::consider(const std::array<uint8_t, 16> &candidate, bool link_local, bool random_suffix) {
    auto rank = link_local ? Rank::LinkLocal : random_suffix ? Rank::Temporary : Rank::Stable;
    if (rank > best) {
        address = candidate;
        best = rank;
    }
}

void PendingRemovals::add(uint32_t index, std::future<void> completed) {
    pending.emplace(index, std::move(completed));
}
bool PendingRemovals::drain(std::chrono::steady_clock::time_point deadline) {
    std::erase_if(pending, [&](auto &item) {
        return item.second.wait_until(deadline) == std::future_status::ready;
    });
    return pending.empty();
}

std::set<uint32_t> eligible(std::span<const Interface> interfaces) {
    std::set<uint32_t> result, blocked;
    for (auto &entry : interfaces) {
        if (!entry.trusted || !entry.index)
            blocked.insert(entry.index);
        else
            result.insert(entry.index);
    }
    for (auto index : blocked)
        result.erase(index);
    return result;
}

std::vector<std::string> wake_mac_addresses() {
    MIB_IF_TABLE2 *raw;
    if (GetIfTable2(&raw) != NO_ERROR) {
        log::write(log::Level::Warning, "Wake-on-LAN adapter enumeration failed");
        return {};
    }
    std::unique_ptr<MIB_IF_TABLE2, decltype(&FreeMibTable)> table(raw, FreeMibTable);
    std::set<std::string> unique;
    for (auto &row : std::span(raw->Table, raw->NumEntries)) {
        auto flags = row.InterfaceAndOperStatusFlags;
        if (!flags.HardwareInterface || flags.FilterInterface || row.OperStatus != IfOperStatusUp ||
            (row.Type != IF_TYPE_ETHERNET_CSMACD && row.Type != IF_TYPE_IEEE80211) ||
            row.PhysicalAddressLength != 6)
            continue;
        constexpr auto digits = "0123456789abcdef";
        std::string mac;
        for (auto byte : std::span(row.PhysicalAddress, 6)) {
            if (!mac.empty())
                mac.push_back(':');
            mac.push_back(digits[byte >> 4]);
            mac.push_back(digits[byte & 15]);
        }
        unique.insert(std::move(mac));
    }
    return {unique.begin(), unique.end()};
}
std::wstring instance_label(std::string name) {
    if (name.size() > 63) {
        size_t length = 63;
        while ((uint8_t(name[length]) & 0xc0) == 0x80)
            --length;
        name.resize(length);
    }
    auto label = wide(name);
    std::replace_if(label.begin(), label.end(), [](wchar_t c) {
        return c == L'.' || c == wchar_t(92) || c < 32;
    }, L'-');
    return label.empty() ? L"DesktopArc" : label;
}
std::jthread advertise(discovery::Service service) {
    return std::jthread([service = std::move(service)](std::stop_token cancel) {
        log::attempt([&] { run(cancel, service); });
    });
}
} // namespace arc::host
