// SPDX-License-Identifier: MPL-2.0
#include "installation.hpp"
#include "service_config.hpp"
#include "virtual_driver.hpp"
#include "win_pipe.hpp"
#include <aclapi.h>
#include <lm.h>
#include <shlobj.h>
#include <netfw.h>
#include <wrl/client.h>
#include <array>
#include <iostream>

namespace arc::host {
using namespace arc::ipc::win;
using Microsoft::WRL::ComPtr;
namespace {
void require(HRESULT result) {
    if (FAILED(result))
        throw std::system_error(int(result), std::system_category(), "configure Windows host");
}
struct Apartment {
    Apartment() { require(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~Apartment() { CoUninitialize(); }
};
struct Text {
    BSTR value;
    explicit Text(const wchar_t *text) : value(SysAllocString(text)) {
        if (!value)
            throw std::bad_alloc();
    }
    operator BSTR() const { return value; }
    ~Text() { SysFreeString(value); }
};
struct Sc {
    SC_HANDLE value;
    ~Sc() { if (value) CloseServiceHandle(value); }
    operator SC_HANDLE() const { return value; }
};
constexpr auto ice = L"DesktopArc Host (WebRTC UDP)";
constexpr auto tcp = L"DesktopArc Host (direct connections TCP)";
constexpr auto mdns = L"DesktopArc Host (local discovery UDP)";

void firewall(const std::vector<Rule> &wanted) {
    Apartment com;
    ComPtr<INetFwPolicy2> policy;
    require(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy)));
    ComPtr<INetFwRules> rules;
    require(policy->get_Rules(&rules));
    for (auto name : {ice, tcp, mdns}) {
        auto spec = std::ranges::find(wanted, name, &Rule::name);
        if (spec == wanted.end()) {
            require(rules->Remove(Text(name)));
            continue;
        }
        ComPtr<INetFwRule> entry;
        require(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&entry)));
        require(entry->put_Name(Text(name)));
        require(entry->put_ApplicationName(Text(spec->application.c_str())));
        require(entry->put_Protocol(spec->udp ? NET_FW_IP_PROTOCOL_UDP : NET_FW_IP_PROTOCOL_TCP));
        require(entry->put_LocalPorts(Text(spec->ports.c_str())));
        require(entry->put_Direction(NET_FW_RULE_DIR_IN));
        require(entry->put_Action(NET_FW_ACTION_ALLOW));
        require(entry->put_Profiles(spec->public_profile ? NET_FW_PROFILE2_ALL :
                                    NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_DOMAIN));
        require(entry->put_Grouping(Text(L"DesktopArc")));
        require(entry->put_Enabled(VARIANT_TRUE));
        require(rules->Remove(Text(name)));
        require(rules->Add(entry.Get()));
    }
}
// Existing installations can retain the installing administrator as owner.
// Check direct membership by SID, independently of the localized group name.
// This does not allow individual accounts in the directory's protected DACL.
bool administrator_owner(PSID owner) {
    alignas(SID) BYTE admins[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof admins;
    check(CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &size), "identify administrators group");
    wchar_t group[256], domain[256];
    DWORD length = std::size(group), scope = std::size(domain);
    SID_NAME_USE kind;
    check(LookupAccountSidW(nullptr, admins, group, &length, domain, &scope, &kind), "locate administrators group");
    DWORD_PTR resume = 0;
    bool found = false;
    for (;;) {
        LPBYTE buffer = nullptr;
        DWORD read, total;
        auto result = NetLocalGroupGetMembers(nullptr, group, 0, &buffer, MAX_PREFERRED_LENGTH, &read, &total, &resume);
        std::unique_ptr<void, decltype(&NetApiBufferFree)> release(buffer, NetApiBufferFree);
        if (result != NERR_Success && result != ERROR_MORE_DATA)
            fail("check host directory owner", result);
        auto members = reinterpret_cast<LOCALGROUP_MEMBERS_INFO_0 *>(buffer);
        for (DWORD i = 0; i < read; ++i)
            found |= EqualSid(owner, members[i].lgrmi0_sid) != FALSE;
        if (result == NERR_Success)
            return found;
    }
}
void prepare_directory(const fs::path &data) {
    PSECURITY_DESCRIPTOR raw;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              L"O:BAD:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)", SDDL_REVISION_1, &raw, nullptr),
          "create host permissions");
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
    SECURITY_ATTRIBUTES security{sizeof security, raw, FALSE};
    if (!CreateDirectoryW(data.c_str(), &security) && GetLastError() != ERROR_ALREADY_EXISTS)
        fail("create protected host directory");
    check_directory(data);
}
void stopped(SC_HANDLE service) {
    SERVICE_STATUS status{};
    check(QueryServiceStatus(service, &status), "query host service");
    if (status.dwCurrentState != SERVICE_STOPPED)
        throw std::runtime_error("stop DesktopArc Host before changing the installation");
}
} // namespace

std::vector<Rule> host_rules(const fs::path &root, const HostConfig &config) {
    auto program = root / "arc-host.exe";
    std::vector<Rule> rules;
    if (config.ice_port_first) {
        auto ports = std::to_wstring(config.ice_port_first);
        if (config.ice_port_last != config.ice_port_first)
            ports += L"-" + std::to_wstring(config.ice_port_last);
        rules.push_back({ice, root / "arc-network.exe", ports, true, true});
    }
    if (config.signaling_port)
        rules.push_back({tcp, program, std::to_wstring(config.signaling_port), false, false});
    // Windows DNS Client owns the multicast sockets. The old application
    // rule remains in the removal list for upgrades and uninstall.
    return rules;
}
fs::path host_directory() {
    PWSTR path = nullptr;
    require(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &path));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> guard(path, CoTaskMemFree);
    return fs::path(path) / L"DesktopArc";
}
void require_system() {
    HANDLE raw;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "identify host service");
    Handle token(raw);
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size;
    check(GetTokenInformation(raw, TokenUser, buffer, sizeof buffer, &size), "read host service account");
    if (!IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buffer)->User.Sid, WinLocalSystemSid))
        throw std::runtime_error("the host must run as LocalSystem");
}
void check_directory(const fs::path &data) {
    auto folder = own(CreateFileW(data.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr), "open host data directory");
    BY_HANDLE_FILE_INFORMATION info;
    check(GetFileInformationByHandle(folder.get(), &info), "check host data directory");
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        throw std::runtime_error("expected a local host directory");
    PSECURITY_DESCRIPTOR raw;
    PACL acl;
    PSID owner;
    auto error = GetSecurityInfo(folder.get(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION,
                                 &owner, nullptr, &acl, nullptr, &raw);
    if (error)
        fail("check host permissions", error);
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
    SECURITY_DESCRIPTOR_CONTROL control;
    DWORD revision;
    auto trusted = [](PSID sid) {
        return IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
    };
    if ((!trusted(owner) && !administrator_owner(owner)) || !GetSecurityDescriptorControl(raw, &control, &revision) ||
        !(control & SE_DACL_PROTECTED) || !acl || acl->AceCount == 0)
        throw std::runtime_error("host directory requires protected permissions");
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void *entry;
        check(GetAce(acl, i, &entry), "inspect host permissions");
        auto ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || !trusted(&ace->SidStart))
            throw std::runtime_error("host directory grants access outside SYSTEM and Administrators");
    }
}
void install_host(const fs::path &root) {
    for (auto name : {"arc-host.exe", "arc-network.exe", "arc-agent.exe", "arc-user.exe"})
        if (!fs::is_regular_file(root / name))
            throw std::runtime_error("incomplete DesktopArc installation directory");
    Sc manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE)};
    check(manager.value != nullptr, "open service control manager");
    constexpr DWORD access = SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG | SERVICE_START;
    Sc service{OpenServiceW(manager, service_name, access)};
    if (service.value)
        stopped(service);
    else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST)
        fail("open host service");
    auto data = host_directory();
    prepare_directory(data);
    auto previous = VirtualDriver::install_settings(VirtualDriver::settings_directory);
    if (!previous.empty())
        std::wcout << L"Previous virtual display settings preserved in " << previous << std::endl;
    auto config = HostConfig::load(data);
    if (!fs::exists(data / L"host.toml"))
        config.save(data);
    install_account(data);
    firewall(host_rules(root, config));
    auto command = L"\"" + (root / L"arc-host.exe").native() + L"\" run";
    if (service.value) {
        check(ChangeServiceConfigW(service, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
              command.c_str(), nullptr, nullptr, nullptr, L"LocalSystem", nullptr, L"DesktopArc Host"),
              "update host service");
    } else {
        service.value = CreateServiceW(manager, service_name, L"DesktopArc Host", access, SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, command.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
        check(service.value != nullptr, "install host service");
    }
    wchar_t text[] = L"Hosts remote desktop sessions for DesktopArc clients.";
    SERVICE_DESCRIPTIONW description{text};
    check(ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description), "describe host service");
    configure_preshutdown(service, ChangeServiceConfig2W);
    SC_ACTION restart[]{{SC_ACTION_RESTART, 3000}, {SC_ACTION_RESTART, 15000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW recovery{86400, nullptr, nullptr, DWORD(std::size(restart)), restart};
    check(ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &recovery), "set host failure recovery");
    configure_failure_flag(service, ChangeServiceConfig2W);
    check(StartServiceW(service, 0, nullptr), "start host service");
}
void uninstall_host() {
    Sc manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    check(manager.value != nullptr, "open service control manager");
    Sc service{OpenServiceW(manager, service_name, SERVICE_QUERY_STATUS | DELETE)};
    if (service.value)
        stopped(service);
    else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST)
        fail("open host service");
    auto data = host_directory();
    if (fs::exists(data)) {
        check_directory(data);
        uninstall_account(data);
    }
    firewall({});
    if (service.value)
        check(DeleteService(service), "uninstall host service");
}
} // namespace arc::host
