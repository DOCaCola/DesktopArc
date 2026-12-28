// SPDX-License-Identifier: MPL-2.0
#include "setup.hpp"
#include "provider_keys.hpp"
#include "temp.hpp"
#include <iostream>
#include <set>
#include <utility>

namespace {
using namespace arc::host;
using namespace arc::host::setup;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
std::string rejected(auto action) {
    try {
        action();
    } catch (const std::exception &error) {
        return error.what();
    }
    throw std::runtime_error("expected rejection");
}
struct Scratch {
    std::wstring name = L"Software\\DesktopArc-Installer-Test-" + std::to_wstring(GetCurrentProcessId());
    HKEY key = nullptr;
    Scratch() {
        DWORD disposition;
        auto code = RegCreateKeyExW(HKEY_CURRENT_USER, name.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                                    &key, &disposition);
        require(code == ERROR_SUCCESS && disposition == REG_CREATED_NEW_KEY, "new scratch registry root");
    }
    ~Scratch() {
        RegCloseKey(key);
        if (RegDeleteTreeW(HKEY_CURRENT_USER, name.c_str()) != ERROR_SUCCESS)
            std::terminate();
    }
};
struct Fake : Machine {
    bool present = false, disabled = false, fail_bind = false;
    int binds = 0, publishes = 0, creates = 0, deletes = 0;
    std::optional<std::string> package = "oem8.inf";
    std::vector<std::string> packages_removed;
    bool driver_present() override { return present; }
    Published publish(const fs::path &inf) override {
        require(fs::is_regular_file(inf), "driver staging");
        ++publishes;
        return {package.value_or("oem33.inf"), package.has_value()};
    }
    void create_node() override {
        ++creates;
        present = true;
    }
    void bind(const fs::path &) override {
        ++binds;
        if (fail_bind)
            throw std::runtime_error("fixture driver bind");
    }
    void disable_node() override { disabled = true; }
    void remove_node() override {
        ++deletes;
        present = false;
    }
    bool in_use = false;
    void remove_package(const std::string &name) override {
        if (in_use)
            throw std::runtime_error("driver in use");
        packages_removed.push_back(name);
    }
    Scratch scratch;
    bool prepared = false;
    void prepare(const fs::path &) override { prepared = true; }
    HKEY registry() override { return scratch.key; }
    bool running = false, service = false, fail_start = false, fail_remove = false;
    int stops = 0, starts = 0, removed = 0;
    std::set<std::wstring> rules;
    bool stop() override {
        ++stops;
        return std::exchange(running, false);
    }
    void prepare_display_directory() override {}
    void account(const fs::path &data, bool install) override {
        if (install)
            std::ofstream(data / account_record) << "fixture";
        else
            fs::remove(data / account_record);
    }
    void firewall(const wchar_t *name, const Rule *rule) override {
        if (rule) {
            rules.emplace(name);
        } else {
            ++removed;
            if (fail_remove && removed == 1)
                throw std::runtime_error("fixture firewall");
            rules.erase(name);
        }
    }
    void configure(const fs::path &, bool &created) override {
        created = !service;
        service = true;
    }
    bool first_install = false;
    void start(bool first) override {
        first_install = first;
        ++starts;
        if (std::exchange(fail_start, false))
            throw std::runtime_error("fixture start");
        running = true;
    }
    void remove_service() override {
        if (fail_remove)
            throw std::runtime_error("fixture service");
        service = false;
    }
};
Options parse(std::initializer_list<std::wstring_view> args) {
    return options({args.begin(), args.size()});
}
void programs(const fs::path &root) {
    for (auto program : {"arc-host.exe", "arc-network.exe", "arc-agent.exe", "arc-user.exe"})
        std::ofstream(root / program) << "fixture";
}
void policy() {
    constexpr auto path = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System)";
    constexpr auto value = L"SoftwareSASGeneration";
    for (int previous : {-1, 0, 1, 2, 3}) {
        arc::test::Temp temp;
        const auto &data = temp.root;
        programs(data);
        Fake os;
        auto hive = os.registry();
        if (previous >= 0)
            require(!RegSetKeyValueW(hive, path, value, REG_DWORD, &previous, sizeof previous), "prior SAS");
        auto read = [&] {
            int result = 0;
            DWORD size = sizeof result;
            auto status = RegGetValueW(hive, path, value, RRF_RT_REG_DWORD, nullptr, &result, &size);
            if (status == ERROR_FILE_NOT_FOUND)
                return -1;
            require(!status, "read policy");
            return result;
        };
        os.fail_start = true;
        rejected([&] { install(os, data, data, parse({L"--no-vdd"})); });
        require(read() == previous, "rollback SAS");
        install(os, data, data, parse({L"--no-vdd"}));
        install(os, data, data, {});
        auto saved = Record::load(data);
        bool changed = previous == -1 || !(previous & 1);
        require(read() == (previous < 0 ? 1 : previous | 1) && saved.sas_changed == changed, "service bit");
        if (changed && previous >= 0)
            require(saved.sas_previous == DWORD(previous), "preserve prior policy");
        uninstall(os, data);
        require(read() == previous && !Record::load(data).sas_changed, "uninstall SAS");
    }
}
void provider() {
    arc::test::Temp temp;
    const auto &data = temp.root;
    Fake os;
    SERVICE_STATUS status{};
    status.dwCurrentState = SERVICE_STOPPED;
    status.dwWin32ExitCode = 1066;
    status.dwServiceSpecificExitCode = 82;
    auto stopped = rejected([&] { wait_for_running([&] { return status; }, data); });
    require(stopped.find("1066") != stopped.npos && stopped.find("82") != stopped.npos &&
            stopped.find("arc-host.log.") != stopped.npos, "startup failure not reported");
    status.dwCurrentState = SERVICE_RUNNING;
    wait_for_running([&] { return status; }, data);
    programs(data);
    auto hive = os.registry();
    auto enable = parse({L"--console-sign-in", L"--no-vdd"});
    rejected([] { parse({L"--console-sign-in", L"--no-console-sign-in"}); });
    rejected([&] { install(os, data, data, enable); });
    require(!os.stops && !os.prepared && !fs::exists(data / "install-state.json"), "missing DLL changed state");
    const auto dll = data / "arc_credprov.dll";
    std::ofstream(dll) << "fixture";
    auto value = [&](const wchar_t *path, const wchar_t *name = nullptr) {
        wchar_t text[1024];
        DWORD size = sizeof text;
        auto code = RegGetValueW(hive, path, name, RRF_RT_REG_SZ, nullptr, text, &size);
        if (code == ERROR_FILE_NOT_FOUND)
            return std::wstring{};
        require(!code, "provider value");
        return std::wstring(text);
    };
    os.fail_start = true;
    rejected([&] { install(os, data, data, enable); });
    require(value(provider_key).empty() && value(provider_class).empty(), "new provider rollback");
    install(os, data, data, enable);
    auto server = std::wstring(provider_class) + LR"(\InprocServer32)";
    require(value(provider_key) == L"DesktopArc" && value(provider_class) == L"DesktopArc sign-in" &&
            value(server.c_str()) == dll.native() && value(server.c_str(), L"ThreadingModel") == L"Apartment" &&
            Record::load(data).credential_provider_registered, "provider registration");
    auto moved = data / "upgrade";
    fs::create_directory(moved);
    programs(moved);
    fs::copy_file(dll, moved / dll.filename());
    install(os, moved, data, {});
    require(value(server.c_str()) == (moved / dll.filename()).native(), "upgrade provider DLL location");
    install(os, moved, data, parse({L"--no-console-sign-in"}));
    require(value(provider_key).empty() && value(provider_class).empty(), "explicit removal");
    install(os, data, data, enable);
    require(!RegDeleteTreeW(hive, provider_key) && !RegDeleteTreeW(hive, provider_class), "external removal");
    fs::remove(dll);
    install(os, data, data, {});
    require(value(provider_key).empty() && !Record::load(data).credential_provider_registered,
            "stale state must not re-enable sign-in");
    install(os, moved, data, enable);
    uninstall(os, data);
    require(value(provider_key).empty() && value(provider_class).empty(), "uninstall provider");
}
void driver() {
    arc::test::Temp temp;
    const auto &data = temp.root;
    programs(data);
    Fake os;
    auto directory = data / "driver package";
    fs::create_directory(directory);
    std::ofstream(directory / "display.cat") << "signature";
    std::ofstream(directory / "Driver.inf") << "first";
    constexpr auto first = L"BDF4DF730A27DCE74A6D8FB9756C53C83BB73AF5EC28BFBD5139247E8857D26E";
    constexpr auto second = L"4874a44cafdee18d8a81a8f1b40a586fa7484ea485308b62c3da8c0a992ec38d";
    auto add = parse({L"--vdd-package", directory.native(), L"--vdd-sha256", first, L"--no-advertise"});
    auto remove = driver_options(std::array<std::wstring_view, 1>{L"remove"});
    auto later = [&](auto pin) {
        return driver_options(std::array<std::wstring_view, 5>{L"add", L"--sha256", pin, L"--package",
                                                               directory.native()});
    };
    rejected([&] { install(os, data, data, {}); });
    rejected([&] { parse({L"--vdd-package", directory.native()}); });
    rejected([&] { parse({L"--no-vdd", L"--vdd-package", directory.native(), L"--vdd-sha256", first}); });
    rejected([&] { install(os, data, data, later(second)); });
    require(!os.stops && !os.publishes, "reject missing choice or wrong pin before stop");
    os.fail_bind = true;
    rejected([&] { install(os, data, data, add); });
    require(!os.present && os.packages_removed == std::vector<std::string>{"oem8.inf"}, "bind failure cleanup");
    os.fail_bind = false;
    os.fail_start = true;
    rejected([&] { install(os, data, data, add); });
    require(!os.present && !Record::load(data).vdd_installed_by_us && os.deletes == 2, "driver rollback");
    install(os, data, data, add);
    require(os.disabled && os.present && !HostConfig::load(data).advertise &&
            HostConfig::load(data).virtual_displays && Record::load(data).vdd_installed_by_us, "first driver");
    auto count = os.publishes;
    install(os, data, data, {});
    os.disabled = false; // The host has activated the display for a session.
    auto binds = os.binds;
    change_driver(os, data, later(first));
    require(os.present && !os.disabled && os.binds == binds, "repeated add interrupted active display");
    require(os.publishes == count && !HostConfig::load(data).advertise, "preserve upgrade settings");
    std::ofstream(directory / "Driver.inf") << "second";
    os.package = "oem9.inf";
    change_driver(os, data, later(second));
    require(os.packages_removed.back() == "oem8.inf" && Record::load(data).vdd_published_inf == "oem9.inf",
            "driver upgrade");
    os.in_use = true;
    rejected([&] { uninstall(os, data); });
    require(!os.present && !os.service && os.rules.empty() && Record::load(data).vdd_published_inf == "oem9.inf",
            "busy driver lost its record or blocked other cleanup");
    os.in_use = false;
    change_driver(os, data, remove);
    require(!HostConfig::load(data).virtual_displays && os.packages_removed.back() == "oem9.inf" && !os.present,
            "driver removal");
    os.packages_removed.clear();
    os.package.reset();
    change_driver(os, data, later(second));
    require(!Record::load(data).vdd_published_inf && os.present, "shared package");
    install(os, data, data, parse({L"--no-vdd"}));
    require(!os.present && os.packages_removed.empty(), "preserve pre-existing package");
    os.present = true;
    count = os.publishes;
    change_driver(os, data, later(second));
    uninstall(os, data);
    require(os.present && os.publishes == count && os.packages_removed.empty(), "preserve third-party driver");
}
void test() {
    arc::test::Temp temp;
    auto data = temp.root;
    Fake os;
    programs(data);
    rejected([] { parse({L"--advertise", L"--no-advertise"}); });
    rejected([] { parse({L"--unknown"}); });
    os.fail_start = true;
    rejected([&] { install(os, data, data, parse({L"--no-vdd"})); });
    require(os.first_install, "missing first-install argument");
    require(!os.service && os.rules.empty() && !fs::exists(data / account_record) &&
            !fs::exists(data / "host.toml"), "first install rollback");
    std::ofstream(data / "install-state.json") << R"json({"sas_changed":true,"sas_previous":2,
        "vdd_installed_by_us":true,"vdd_published_inf":"oem123.inf","vdd_package_hash":"abc",
        "firewall_rules":["DesktopArc Host (local discovery UDP)"],"credential_provider_registered":true})json";
    auto record = Record::load(data);
    record.save(data);
    record = Record::load(data);
    require(record.sas_changed && record.sas_previous == 2 && record.vdd_installed_by_us &&
            record.vdd_published_inf == "oem123.inf" && record.vdd_package_hash == "abc" &&
            record.credential_provider_registered, "previous state format");
    Record{}.save(data);
    std::ofstream(data / "host.toml") << "# custom\nadvertise = false\nother = 17\n";
    install(os, data, data, {});
    require(!os.first_install, "upgrade requested provisioning");
    require(!HostConfig::load(data).advertise && os.running && os.rules.size() == 2, "upgrade");
    os.fail_start = true;
    auto starts = os.starts;
    rejected([&] { install(os, data, data, parse({L"--advertise"})); });
    require(os.running && os.service && os.starts == starts + 2 && os.rules.size() == 2 &&
            fs::exists(data / account_record) && !HostConfig::load(data).advertise, "failed upgrade");
    install(os, data, data, parse({L"--advertise"}));
    require(HostConfig::load(data).advertise && arc::test::read(data / "host.toml").find("other = 17") !=
            std::string::npos, "edit only requested settings");
    os.fail_remove = true;
    os.removed = 0;
    auto error = rejected([&] { uninstall(os, data); });
    require(error.find("fixture service") != error.npos && error.find("fixture firewall") != error.npos &&
            os.removed == 3 && !fs::exists(data / account_record), "aggregate removal errors");
    record = Record::load(data);
    require(record.firewall_rules.size() == 1 && record.service_installed, "retain failed steps");
    os.fail_remove = false;
    uninstall(os, data);
    require(os.rules.empty() && !os.service && !Record::load(data).service_installed, "retry uninstall");
}
} // namespace
int main() try {
    test();
    policy();
    provider();
    driver();
    std::cout << "Installer checks passed" << std::endl;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
