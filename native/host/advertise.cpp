// SPDX-License-Identifier: MPL-2.0
#include "advertise.hpp"
#include "log.hpp"
#include "adapters.hpp"
#include <netlistmgr.h>
#include <windns.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <filesystem>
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
        interfaces.push_back({index, trusted, {}});
    }
    std::vector<Interface> up;
    visit_adapters([&](auto &adapter) {
        if (!adapter.FirstUnicastAddress || adapter.IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            return;
        auto index = adapter.IfIndex ? adapter.IfIndex : adapter.Ipv6IfIndex;
        for (auto item : interfaces) {
            if (item.index != index)
                continue;
            if (adapter.PhysicalAddressLength == 6 &&
                (adapter.IfType == IF_TYPE_ETHERNET_CSMACD || adapter.IfType == IF_TYPE_IEEE80211)) {
                constexpr auto digits = "0123456789abcdef";
                for (int i = 0; i < 6; ++i) {
                    if (i)
                        item.mac.push_back(':');
                    auto byte = adapter.PhysicalAddress[i];
                    item.mac.push_back(digits[byte >> 4]);
                    item.mac.push_back(digits[byte & 15]);
                }
            }
            up.push_back(std::move(item));
        }
    });
    return up;
}
using Instance = std::unique_ptr<DNS_SERVICE_INSTANCE, decltype(&DnsServiceFreeInstance)>;
Instance build(const discovery::Service &service) {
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
    Instance instance(DnsServiceConstructInstance(name.c_str(), host.c_str(), nullptr, nullptr, service.port, 0,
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
    std::atomic<bool> retired{false}, registered{false}, failed{false}, removing{false};
    using Reference = std::shared_ptr<Registration>;
    Registration(uint32_t index, discovery::Service service) : instance(build(service)) {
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
            return;
        }
        if (!self.removing) {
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
        std::vector<std::string> macs;
        Registration::Reference registration;
    };
    std::map<uint32_t, Record> active;
    std::mutex mutex;
    std::condition_variable_any wait;
    while (!cancel.stop_requested()) {
        std::map<uint32_t, std::vector<std::string>> wanted;
        log::attempt([&] { wanted = eligible(profiles()); });
        std::erase_if(active, [&](auto &item) {
            auto &[index, record] = item;
            if (record.registration->failed)
                log::write(log::Level::Warning, "LAN registration failed");
            else if (wanted.contains(index) && record.macs == wanted.at(index))
                return false;
            record.registration->remove();
            return true;
        });
        for (auto &[index, macs] : wanted) {
            if (active.contains(index))
                continue;
            log::attempt([&] {
                service.adapters = macs;
                auto registration = std::make_shared<Registration>(index, service);
                active.emplace(index, Record{macs, registration});
                registration->submit(false);
            });
        }
        std::unique_lock lock(mutex);
        wait.wait_for(lock, cancel, 5s, [] { return false; });
    }
    for (auto &[index, record] : active)
        record.registration->remove();
}
} // namespace

std::map<uint32_t, std::vector<std::string>> eligible(std::span<const Interface> interfaces) {
    std::map<uint32_t, std::vector<std::string>> result;
    std::set<uint32_t> blocked;
    for (auto &entry : interfaces) {
        if (!entry.trusted || !entry.index) {
            blocked.insert(entry.index);
            continue;
        }
        auto &macs = result[entry.index];
        if (!entry.mac.empty() && std::ranges::find(macs, entry.mac) == macs.end())
            macs.push_back(entry.mac);
    }
    for (auto index : blocked)
        result.erase(index);
    return result;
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
