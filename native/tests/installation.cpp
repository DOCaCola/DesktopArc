// SPDX-License-Identifier: MPL-2.0
#include "setup.hpp"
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
struct Fake : Machine {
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
    void start() override {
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
void test() {
    arc::test::Temp temp;
    auto data = temp.root;
    Fake os;
    programs(data);
    rejected([] { parse({L"--advertise", L"--no-advertise"}); });
    rejected([] { parse({L"--unknown"}); });
    os.fail_start = true;
    rejected([&] { install(os, data, data, {}); });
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
    std::cout << "Installer checks passed" << std::endl;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
