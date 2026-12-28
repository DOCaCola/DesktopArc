// SPDX-License-Identifier: MPL-2.0
#include "setup.hpp"
#include "identity.hpp"
#include <setupapi.h>
#include "provider_keys.hpp"
#include "state_file.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <thread>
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

void apply_rule(const wchar_t *name, const Rule *spec) {
    Apartment com;
    ComPtr<INetFwPolicy2> policy;
    require(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy)));
    ComPtr<INetFwRules> rules;
    require(policy->get_Rules(&rules));
    if (!spec) {
        require(rules->Remove(Text(name)));
        return;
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
namespace setup {
namespace {
struct Windows final : Machine {
    void prepare(const fs::path &data) override { prepare_directory(data); }
    HKEY registry() override { return HKEY_LOCAL_MACHINE; }
    bool stop() override {
        using namespace std::chrono;
        Sc manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
        check(manager.value != nullptr, "open service control manager");
        Sc service{OpenServiceW(manager, service_name, SERVICE_QUERY_STATUS | SERVICE_STOP)};
        if (!service.value) {
            if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST)
                return false;
            fail("open host service");
        }
        SERVICE_STATUS status{};
        bool requested = false;
        auto deadline = steady_clock::now() + seconds(30);
        for (;;) {
            check(QueryServiceStatus(service, &status), "query host service");
            if (status.dwCurrentState == SERVICE_STOPPED)
                return requested;
            if (steady_clock::now() >= deadline)
                throw std::runtime_error("host service did not stop in 30 seconds");
            if (!requested && status.dwCurrentState != SERVICE_STOP_PENDING &&
                status.dwCurrentState != SERVICE_START_PENDING) {
                if (!ControlService(service, SERVICE_CONTROL_STOP, &status)) {
                    if (GetLastError() == ERROR_SERVICE_NOT_ACTIVE)
                        return false;
                    fail("stop host service");
                }
                requested = true;
            }
            std::this_thread::sleep_for(milliseconds(250));
        }
    }
    bool driver_present() override { return bool(VirtualDriver::find()); }
    Published publish(const fs::path &inf) override {
        wchar_t path[MAX_PATH];
        bool added = SetupCopyOEMInfW(inf.c_str(), nullptr, SPOST_PATH, SP_COPY_NOOVERWRITE,
                                      path, MAX_PATH, nullptr, nullptr);
        if (!added && GetLastError() != ERROR_FILE_EXISTS)
            fail("publish virtual display package");
        return {fs::path(path).filename().string(), added};
    }
    void create_node() override { VirtualDriver::create_node(); }
    void bind(const fs::path &inf) override { VirtualDriver::update(inf); }
    void disable_node() override {
        auto device = VirtualDriver::find();
        if (!device)
            throw std::runtime_error("virtual display disappeared during installation");
        device->stop();
    }
    void remove_node() override {
        if (auto device = VirtualDriver::find())
            device->remove_node();
    }
    void remove_package(const std::string &name) override {
        auto inf = fs::path(name).native();
        if (inf.size() < 8 || _wcsnicmp(inf.c_str(), L"oem", 3) || _wcsicmp(inf.c_str() + inf.size() - 4, L".inf") ||
            inf.find_first_not_of(L"0123456789", 3) != inf.size() - 4)
            throw std::invalid_argument("invalid published INF name");
        if (!SetupUninstallOEMInfW(inf.c_str(), 0, nullptr)) {
            auto error = GetLastError();
            if (error == ERROR_INF_IN_USE_BY_DEVICES)
                throw std::runtime_error("another display device still uses the driver " + name +
                                         ", leaving the package for a later removal attempt");
            if (error != ERROR_FILE_NOT_FOUND)
                fail("remove virtual display package", error);
        }
    }
    void prepare_display_directory() override {
        auto previous = VirtualDriver::install_settings(VirtualDriver::settings_directory);
        if (!previous.empty())
            std::wcout << L"Previous virtual display settings preserved in " << previous << std::endl;
    }
    void account(const fs::path &data, bool install) override {
        if (install)
            install_account(data);
        else
            uninstall_account(data);
    }
    void firewall(const wchar_t *name, const Rule *rule) override { apply_rule(name, rule); }
    void configure(const fs::path &root, bool &created) override {
        Sc manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE)};
        check(manager.value != nullptr, "open service control manager");
        constexpr DWORD access = SERVICE_CHANGE_CONFIG | SERVICE_START;
        Sc service{OpenServiceW(manager, service_name, access)};
        if (!service.value && GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST)
            fail("open host service");
        auto command = L"\"" + (root / L"arc-host.exe").native() + L"\" run";
        if (service.value) {
            check(ChangeServiceConfigW(service, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                  command.c_str(), nullptr, nullptr, nullptr, L"LocalSystem", nullptr, L"DesktopArc Host"),
                  "update host service");
        } else {
            service.value = CreateServiceW(manager, service_name, L"DesktopArc Host", access, SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, command.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
            check(service.value != nullptr, "install host service");
            created = true;
        }
        wchar_t text[] = L"Hosts remote desktop sessions for DesktopArc clients.";
        SERVICE_DESCRIPTIONW description{text};
        check(ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description), "describe host service");
        configure_preshutdown(service, ChangeServiceConfig2W);
        SC_ACTION restart[]{{SC_ACTION_RESTART, 3000}, {SC_ACTION_RESTART, 15000}, {SC_ACTION_RESTART, 30000}};
        SERVICE_FAILURE_ACTIONSW recovery{86400, nullptr, nullptr, DWORD(std::size(restart)), restart};
        check(ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &recovery), "set host failure recovery");
        configure_failure_flag(service, ChangeServiceConfig2W);
    }
    void start(bool first_install) override {
        Sc manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
        check(manager.value != nullptr, "open service control manager");
        Sc service{OpenServiceW(manager, service_name, SERVICE_START | SERVICE_QUERY_STATUS)};
        check(service.value != nullptr, "open host service");
        const wchar_t *argument = first_install_argument;
        check(StartServiceW(service, first_install ? 1 : 0, first_install ? &argument : nullptr), "start host service");
        wait_for_running([&] {
            SERVICE_STATUS status{};
            check(QueryServiceStatus(service, &status), "query starting service");
            return status;
        }, host_directory());
    }
    void remove_service() override {
        Sc manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
        check(manager.value != nullptr, "open service control manager");
        Sc service{OpenServiceW(manager, service_name, DELETE)};
        if (service.value)
            check(DeleteService(service), "uninstall host service");
        else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST)
            fail("open host service");
    }
};

struct Failures {
    std::string message;
    void attempt(const char *step, auto action) {
        try {
            std::clog << step << std::endl;
            action();
        } catch (const std::exception &error) {
            if (!message.empty())
                message += "; ";
            message += std::string(step) + ": " + error.what();
        }
    }
    void finish() const {
        if (!message.empty())
            throw std::runtime_error(message);
    }
};
using Json = nlohmann::json;
constexpr auto file = "install-state.json";
std::string rule_name(std::wstring_view name) {
    return {name.begin(), name.end()};
}
} // namespace

void wait_for_running(const std::function<SERVICE_STATUS()> &query, const fs::path &data) {
    using namespace std::chrono;
    auto deadline = steady_clock::now() + seconds(30);
    for (;;) {
        auto status = query();
        if (status.dwCurrentState == SERVICE_RUNNING)
            return;
        if (status.dwCurrentState == SERVICE_STOPPED || steady_clock::now() >= deadline) {
            SYSTEMTIME now{};
            GetSystemTime(&now);
            wchar_t name[64];
            std::swprintf(name, std::size(name), L"arc-host.log.%04u-%02u-%02u",
                          unsigned(now.wYear), unsigned(now.wMonth), unsigned(now.wDay));
            auto path = (data / "logs" / name).u8string();
            std::string cause = status.dwCurrentState == SERVICE_STOPPED ? "host stopped during start" :
                                                                         "host start exceeded 30 seconds";
            throw std::runtime_error(cause + ", Windows exit " + std::to_string(status.dwWin32ExitCode) +
                ", service exit " + std::to_string(status.dwServiceSpecificExitCode) +
                ", see " + std::string(path.begin(), path.end()));
        }
        std::this_thread::sleep_for(milliseconds(200));
    }
}

Record Record::load(const fs::path &data) {
    Record record;
    if (auto text = state::read(data / file)) {
        auto json = Json::parse(*text);
        record.firewall_rules = json.value("firewall_rules", std::vector<std::string>{});
        record.sas_changed = json.value("sas_changed", false);
        if (!json["sas_previous"].is_null())
            record.sas_previous = json.at("sas_previous").get<DWORD>();
        record.vdd_installed_by_us = json.value("vdd_installed_by_us", false);
        if (!json["vdd_published_inf"].is_null())
            record.vdd_published_inf = json.at("vdd_published_inf").get<std::string>();
        if (!json["vdd_package_hash"].is_null())
            record.vdd_package_hash = json.at("vdd_package_hash").get<std::string>();
        record.service_installed = json.value("service_installed", false);
        record.credential_provider_registered = json.value("credential_provider_registered", false);
    }
    return record;
}
void Record::save(const fs::path &data) const {
    auto nullable = [](const auto &field) { return field ? Json(*field) : Json(nullptr); };
    Json json{{"firewall_rules", firewall_rules}, {"sas_changed", sas_changed},
              {"sas_previous", nullable(sas_previous)}, {"vdd_installed_by_us", vdd_installed_by_us},
              {"vdd_published_inf", nullable(vdd_published_inf)}, {"vdd_package_hash", nullable(vdd_package_hash)},
              {"service_installed", service_installed}, {"credential_provider_registered", credential_provider_registered}};
    state::publish(data / file, json.dump(2));
}
namespace {
constexpr wchar_t policy[] = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System)";
constexpr wchar_t sas[] = L"SoftwareSASGeneration";

void registry_result(LSTATUS result, const char *step) {
    if (result != ERROR_SUCCESS)
        fail(step, result);
}
void write_policy(HKEY hive, DWORD value) {
    registry_result(RegSetKeyValueW(hive, policy, sas, REG_DWORD, &value, sizeof value), "set SAS policy");
}
void enable_sas(HKEY hive, Record &record) {
    DWORD value = 0, bytes = sizeof value;
    auto status = RegGetValueW(hive, policy, sas, RRF_RT_REG_DWORD, nullptr, &value, &bytes);
    if (status != ERROR_FILE_NOT_FOUND)
        registry_result(status, "read SAS policy");
    constexpr DWORD services = 1;
    if (value & services)
        return;
    write_policy(hive, value | services);
    if (!record.sas_changed) {
        record.sas_previous = status == ERROR_SUCCESS ? std::optional<DWORD>(value) : std::nullopt;
        record.sas_changed = true;
    }
}
void restore_sas(HKEY hive, Record &record) {
    if (!record.sas_changed)
        return;
    if (record.sas_previous) {
        write_policy(hive, *record.sas_previous);
    } else {
        auto result = RegDeleteKeyValueW(hive, policy, sas);
        if (result != ERROR_FILE_NOT_FOUND)
            registry_result(result, "clear SAS policy");
    }
    record.sas_changed = false;
    record.sas_previous.reset();
}
bool registered(HKEY hive) {
    HKEY key;
    auto status = RegOpenKeyExW(hive, provider_key, 0, KEY_READ, &key);
    if (status == ERROR_FILE_NOT_FOUND)
        return false;
    registry_result(status, "read DesktopArc provider registration");
    RegCloseKey(key);
    return true;
}
void unregister_provider(HKEY hive, Record &record) {
    Failures errors;
    for (auto path : {provider_key, provider_class})
        errors.attempt("remove DesktopArc registration", [&] {
            auto result = RegDeleteTreeW(hive, path);
            if (result != ERROR_FILE_NOT_FOUND)
                registry_result(result, "delete DesktopArc registry key");
        });
    errors.finish();
    record.credential_provider_registered = false;
}
void register_provider(HKEY hive, const fs::path &dll, Record &record) {
    auto write = [&](const wchar_t *path, const wchar_t *name, std::wstring_view value) {
        registry_result(RegSetKeyValueW(hive, path, name, REG_SZ, value.data(),
                                         DWORD((value.size() + 1) * sizeof(wchar_t))),
                        "register DesktopArc sign-in");
    };
    auto server = std::wstring(provider_class) + LR"(\InprocServer32)";
    write(provider_class, nullptr, L"DesktopArc sign-in");
    write(server.c_str(), nullptr, dll.native());
    write(server.c_str(), L"ThreadingModel", L"Apartment");
    write(provider_key, nullptr, L"DesktopArc");
    record.credential_provider_registered = true;
}
} // namespace

namespace {
Options parse_options(std::span<const std::wstring_view> args, bool add) {
    Options opts;
    std::optional<fs::path> package;
    std::optional<std::wstring_view> pin;
    while (!args.empty()) {
        auto arg = args.front();
        args = args.subspan(1);
        auto value = [&] {
            if (args.empty() || args.front().empty() || args.front().starts_with(L"--"))
                throw std::invalid_argument("missing driver option value");
            auto text = args.front();
            args = args.subspan(1);
            return text;
        };
        if (arg == (add ? L"--package" : L"--vdd-package") && !package)
            package = value();
        else if (arg == (add ? L"--sha256" : L"--vdd-sha256") && !pin)
            pin = value();
        else if (!add && arg == L"--no-vdd" && !opts.virtual_displays)
            opts.virtual_displays = false;
        else if (!add && (arg == L"--advertise" || arg == L"--no-advertise") && !opts.advertise)
            opts.advertise = arg == L"--advertise";
        else if (!add && (arg == L"--console-sign-in" || arg == L"--no-console-sign-in") && !opts.console_sign_in)
            opts.console_sign_in = arg == L"--console-sign-in";
        else
            throw std::invalid_argument("unknown or conflicting installation options");
    }
    if (package || pin || add) {
        if (!package || !pin || opts.virtual_displays)
            throw std::invalid_argument("specify a driver package and SHA-256 together, without --no-vdd");
        if (pin->size() != 64 || pin->find_first_not_of(L"0123456789abcdefABCDEF") != pin->npos)
            throw std::invalid_argument("expected a SHA-256 in hexadecimal");
        opts.virtual_displays = true;
        opts.package = *package;
        opts.pin = identity::Fingerprint::parse(std::string(pin->begin(), pin->end())).hex();
    }
    return opts;
}
} // namespace
Options options(std::span<const std::wstring_view> args) {
    return parse_options(args, false);
}
Options driver_options(std::span<const std::wstring_view> args) {
    if (args.size() == 1 && args.front() == L"remove")
        return options(std::array<std::wstring_view, 1>{L"--no-vdd"});
    if (!args.empty() && args.front() == L"add")
        return parse_options(args.subspan(1), true);
    throw std::invalid_argument("expected vdd add --package DIR --sha256 HASH or vdd remove");
}

namespace {
// Hash the private copy SetupAPI will consume. Only the flat signed package
// is copied. Nothing outside it can supply a file after verification.
struct Package {
    fs::path directory, inf;
    std::string hash;
    ~Package() {
        if (!directory.empty()) {
            std::error_code error;
            fs::remove_all(directory, error);
            if (error)
                std::cerr << "Cannot clean driver staging directory: " << error.message() << std::endl;
        }
    }
    void verify(const fs::path &data, const Options &opts) {
        if (!opts.virtual_displays.value_or(false))
            return;
        std::vector<fs::path> files;
        for (auto &entry : fs::directory_iterator(opts.package)) {
            if (entry.is_regular_file())
                files.push_back(entry.path());
        }
        std::ranges::sort(files, {}, [](const auto &path) { return path.filename().u8string(); });
        auto staging = data / ("vdd-package-" + std::to_string(GetCurrentProcessId()) + "-" +
                               std::to_string(GetTickCount64()));
        if (!fs::create_directory(staging))
            throw std::runtime_error("driver staging directory already exists");
        directory = staging;
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("initialize package hash");
        auto append = [&](const void *bytes, size_t count) {
            if (EVP_DigestUpdate(digest.get(), bytes, count) != 1)
                throw std::runtime_error("hash driver package");
        };
        for (const auto &source : files) {
            auto path = directory / source.filename();
            fs::copy_file(source, path);
            if (!_wcsicmp(path.extension().c_str(), L".inf")) {
                if (!inf.empty())
                    throw std::invalid_argument("multiple driver INF files");
                inf = path;
            }
            auto name = path.filename().u8string();
            auto content = state::read(path).value();
            uint64_t length = content.size();
            append(name.c_str(), name.size() + 1);
            // Both Windows targets are little endian.
            append(&length, sizeof length);
            append(content.data(), content.size());
        }
        if (inf.empty())
            throw std::invalid_argument("missing driver INF");
        identity::Fingerprint result;
        if (EVP_DigestFinal_ex(digest.get(), result.bytes.data(), nullptr) != 1)
            throw std::runtime_error("finish package hash");
        hash = result.hex();
        if (hash != opts.pin)
            throw std::invalid_argument("driver package SHA-256 does not match the pin");
    }
};

void remove_driver(Machine &os, Record &record) {
    if (!record.vdd_installed_by_us)
        return;
    os.remove_node();
    if (record.vdd_published_inf)
        os.remove_package(*record.vdd_published_inf);
    record.vdd_installed_by_us = false;
    record.vdd_published_inf.reset();
    record.vdd_package_hash.reset();
}

void add_driver(Machine &os, Record &record, const Package &package) {
    bool found = os.driver_present();
    if (found && !record.vdd_installed_by_us) {
        std::clog << "Keeping existing third-party virtual display" << std::endl;
        return;
    }
    // The settings command can run during an active virtual session.
    if (found && record.vdd_package_hash == package.hash)
        return;
    auto old = record.vdd_published_inf;
    auto [name, added] = os.publish(package.inf);
    // SetupAPI returns the published name even if the package already exists.
    // Keep ownership when reusing our own package, never adopt someone else's.
    std::optional<std::string> published;
    if (added || old == name)
        published = name;
    bool created = false;
    try {
        if (!found) {
            os.create_node();
            created = true;
        }
        os.bind(package.inf);
    } catch (const std::exception &error) {
        Failures errors{error.what()};
        if (created)
            errors.attempt("remove incomplete virtual display", [&] { os.remove_node(); });
        if (published && published != old)
            errors.attempt("remove incomplete package", [&] { os.remove_package(*published); });
        errors.finish();
    }
    record.vdd_installed_by_us = true;
    record.vdd_published_inf = published;
    record.vdd_package_hash = package.hash;
    os.disable_node();
    if (old && old != published) {
        try {
            os.remove_package(*old);
        } catch (const std::exception &error) {
            std::cerr << "Previous driver package retained: " << *old << " " << error.what() << std::endl;
        }
    }
}
void driver_step(Machine &os, Record &record, const Options &opts, const Package &package) {
    if (opts.virtual_displays) {
        std::clog << "Virtual display driver" << std::endl;
        if (*opts.virtual_displays)
            add_driver(os, record, package);
        else
            remove_driver(os, record);
    }
}
} // namespace

void change_driver(Machine &os, const fs::path &data, const Options &opts) {
    auto record = Record::load(data);
    auto config = HostConfig::load(data);
    Package package;
    package.verify(data, opts);
    const bool owned = record.vdd_installed_by_us;
    try {
        if (*opts.virtual_displays)
            os.prepare_display_directory();
        driver_step(os, record, opts, package);
        record.save(data);
        if (config.virtual_displays != *opts.virtual_displays)
            HostConfig::update_installation(data, std::nullopt, opts.virtual_displays);
    } catch (const std::exception &error) {
        Failures errors{error.what()};
        if (!owned)
            errors.attempt("remove new driver", [&] { remove_driver(os, record); });
        errors.attempt("save driver state", [&] { record.save(data); });
        errors.finish();
    }
}

void install(Machine &os, const fs::path &root, const fs::path &data, const Options &opts) {
    for (auto name : {"arc-host.exe", "arc-network.exe", "arc-agent.exe", "arc-user.exe"})
        if (!fs::is_regular_file(root / name))
            throw std::runtime_error("incomplete DesktopArc installation directory");
    const auto path = data / "host.toml";
    const bool upgrade = fs::exists(path);
    if (!upgrade && !opts.virtual_displays)
        throw std::invalid_argument("first install requires --no-vdd or --vdd-package and --vdd-sha256");
    const bool had_provider = registered(os.registry());
    const bool enable_provider = opts.console_sign_in.value_or(upgrade && had_provider);
    const auto dll = root / "arc_credprov.dll";
    if (enable_provider && !fs::is_regular_file(dll))
        throw std::runtime_error("arc_credprov.dll is missing");
    os.prepare(data);
    Package package;
    package.verify(data, opts);
    const auto before = Record::load(data);
    auto record = before;
    bool created = false, account = false, edited = false;
    std::optional<std::string> original;
    bool new_provider = false, starting = false;
    record.credential_provider_registered = had_provider;
    std::vector<const wchar_t *> added;
    const bool running = os.stop();
    try {
        original = state::read(path);
        auto config = HostConfig::load(data);
        if (opts.virtual_displays.value_or(config.virtual_displays)) {
            std::clog << "Virtual display directory" << std::endl;
            os.prepare_display_directory();
        }
        std::clog << "Worker account" << std::endl;
        account = !fs::exists(data / account_record);
        os.account(data, true);
        std::clog << "Firewall rules" << std::endl;
        auto wanted = host_rules(root, config);
        for (auto name : {ice, tcp, mdns}) {
            auto rule = std::ranges::find(wanted, name, &Rule::name);
            os.firewall(name, rule == wanted.end() ? nullptr : &*rule);
            auto text = rule_name(name);
            std::erase(record.firewall_rules, text);
            if (rule != wanted.end()) {
                record.firewall_rules.push_back(text);
                if (std::ranges::find(before.firewall_rules, text) == before.firewall_rules.end())
                    added.push_back(name);
            }
        }
        std::clog << "SAS policy" << std::endl;
        enable_sas(os.registry(), record);
        driver_step(os, record, opts, package);
        std::clog << "Console sign-in" << std::endl;
        if (enable_provider) {
            new_provider = !had_provider;
            register_provider(os.registry(), dll, record);
        } else if (opts.console_sign_in || !original) {
            unregister_provider(os.registry(), record);
        }
        std::clog << "Host service" << std::endl;
        os.configure(root, created);
        record.service_installed = true;
        if (!original || opts.advertise || opts.virtual_displays) {
            HostConfig::update_installation(data, opts.advertise, opts.virtual_displays);
            edited = true;
        }
        record.save(data);
        starting = true;
        os.start(!upgrade);
    } catch (const std::exception &error) {
        Failures errors{std::string("install failed: ") + error.what()};
        if (starting)
            errors.attempt("stop incomplete start", [&] { os.stop(); });
        if (created) {
            record.service_installed = true;
            errors.attempt("remove new service", [&] {
                os.remove_service();
                record.service_installed = false;
            });
        }
        if (new_provider)
            errors.attempt("remove new provider", [&] { unregister_provider(os.registry(), record); });
        if (!before.vdd_installed_by_us)
            errors.attempt("remove new driver", [&] { remove_driver(os, record); });
        if (!before.sas_changed)
            errors.attempt("restore SAS policy", [&] { restore_sas(os.registry(), record); });
        for (auto name : added)
            errors.attempt("remove new firewall rule", [&] {
                os.firewall(name, nullptr);
                std::erase(record.firewall_rules, rule_name(name));
            });
        if (account)
            errors.attempt("remove new account", [&] { os.account(data, false); });
        if (edited)
            errors.attempt("restore settings", [&] {
                if (original)
                    state::publish(path, *original);
                else
                    fs::remove(path);
            });
        errors.attempt("save rollback state", [&] { record.save(data); });
        if (running)
            errors.attempt("restart previous service", [&] { os.start(false); });
        errors.finish();
    }
}

void uninstall(Machine &os, const fs::path &data) {
    bool present = fs::exists(data);
    auto record = present ? Record::load(data) : Record{};
    Failures errors;
    errors.attempt("service removal", [&] {
        os.stop();
        os.remove_service();
        record.service_installed = false;
    });
    errors.attempt("provider removal", [&] { unregister_provider(os.registry(), record); });
    errors.attempt("virtual display removal", [&] { remove_driver(os, record); });
    errors.attempt("restore SAS policy", [&] { restore_sas(os.registry(), record); });
    if (present)
        errors.attempt("account removal", [&] { os.account(data, false); });
    for (auto name : {ice, tcp, mdns})
        errors.attempt("firewall rule removal", [&] {
            os.firewall(name, nullptr);
            std::erase(record.firewall_rules, rule_name(name));
        });
    if (present)
        errors.attempt("save uninstall state", [&] { record.save(data); });
    errors.finish();
}

void command(const fs::path &root, std::span<const std::wstring_view> args) {
    Windows os;
    if (args.front() == L"stop" && args.size() == 1) {
        os.stop();
        return;
    }
    auto data = host_directory();
    if (args.front() == L"install") {
        auto opts = options(args.subspan(1));
        install(os, root, data, opts);
    } else if (args.front() == L"vdd") {
        auto opts = driver_options(args.subspan(1));
        check_directory(data);
        change_driver(os, data, opts);
    } else if (args.front() == L"uninstall" && args.size() == 1) {
        if (fs::exists(data))
            check_directory(data);
        uninstall(os, data);
    } else {
        throw std::invalid_argument("invalid setup command");
    }
}
} // namespace setup
} // namespace arc::host
