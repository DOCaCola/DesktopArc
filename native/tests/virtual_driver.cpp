// SPDX-License-Identifier: MPL-2.0
#include "virtual_driver.hpp"
#include "agent_fixture.hpp"
#include "state_file.hpp"
#include "temp.hpp"
#include "win_pipe.hpp"
#include <iostream>

namespace {
using namespace arc::host;
using namespace arc::ipc::win;
namespace fs = std::filesystem;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
void create(const fs::path &path, const wchar_t *permissions) {
    PSECURITY_DESCRIPTOR raw;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(permissions, SDDL_REVISION_1, &raw, nullptr),
          "create test permissions");
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
    SECURITY_ATTRIBUTES security{sizeof security, raw, FALSE};
    check(CreateDirectoryW(path.c_str(), &security), "create test directory");
}
template <class Action> void refuse(const fs::path &path, Action action) {
    try {
        action(path);
    } catch (const std::system_error &) {
        throw;
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("unprotected settings directory accepted: " + path.filename().string());
}

void refuse(const fs::path &path) {
    refuse(path, VirtualDriver::prepare_settings);
}

// The installed driver reads the directory as LocalService. Only SYSTEM can
// create one that Administrators own and then act as that account.
void permissions() {
    arc::test::Temp temp;
    auto made = temp.root / "made";
    const arc::display::VirtualCatalog catalog{1, {{1920, 1080, 60}}};
    require(VirtualDriver::install_settings(made).empty(), "new installation created a backup");
    VirtualDriver::write_settings(made, catalog);
    require(VirtualDriver::install_settings(made).empty(), "upgrade moved a protected directory");
    VirtualDriver::prepare_settings(made);

    create(temp.root / "readable", L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;BU)");
    VirtualDriver::prepare_settings(temp.root / "readable");
    // The rights a directory inherits when it is created in C:\ by default
    create(temp.root / "inherited",
           L"O:BAD:(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;BU)(A;;0x1301bf;;;AU)(A;OICIIO;SDGXGWGR;;;AU)");
    auto inherited = temp.root / "inherited";
    refuse(inherited);
    state::publish(inherited / "vdd_settings.xml", "untrusted");
    auto previous = VirtualDriver::install_settings(inherited);
    require(previous.parent_path() == temp.root && previous.filename().native().starts_with(L"inherited.previous-"),
            "old directory not preserved alongside the new one");
    require(state::read(previous / "vdd_settings.xml") == "untrusted" && fs::is_empty(inherited),
            "old settings lost or imported");
    VirtualDriver::prepare_settings(inherited);
    VirtualDriver::write_settings(inherited, catalog);
    require(VirtualDriver::install_settings(inherited).empty(), "repeated installation moved settings");

    auto link = temp.root / "link";
    fs::create_directory_symlink(made, link);
    refuse(link);
    refuse(link, VirtualDriver::install_settings);
    require(fs::is_symlink(link), "installer moved a link");
    auto file = temp.root / "file";
    state::publish(file, "keep");
    refuse(file, VirtualDriver::install_settings);
    require(state::read(file) == "keep", "installer replaced a file");
    // LocalService may add entries here, as every signed-in user may in C:\ by default.
    create(temp.root / "open", L"D:P(A;OICI;FA;;;SY)(A;;FA;;;LS)");

    HANDLE raw;
    check(LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE, LOGON32_PROVIDER_DEFAULT, &raw),
          "create driver account logon");
    Handle token(raw);
    auto owned = temp.root / "open" / "owned";
    std::optional<std::string> settings;
    DWORD denied = ERROR_SUCCESS;
    check(ImpersonateLoggedOnUser(token.get()), "act as the driver account");
    try {
        settings = state::read(made / "vdd_settings.xml");
        require(state::read(inherited / "vdd_settings.xml") == catalog.settings_xml(),
                "driver account cannot read migrated directory");
        if (!CreateDirectoryW((made / "added").c_str(), nullptr))
            denied = GetLastError();
        create(owned, L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)");
    } catch (...) {
        RevertToSelf();
        throw;
    }
    check(RevertToSelf(), "return to the test account");
    require(settings == catalog.settings_xml(), "driver account cannot read the settings");
    require(denied == ERROR_ACCESS_DENIED, "driver account can change the settings directory");
    refuse(owned);
}
} // namespace

int main(int argc, char **argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--service") {
        if (!agent_test::system_user())
            return 77;
        permissions();
        return 0;
    }
    // Inspect the installed adapter without installing, enabling or disabling it.
    auto device = VirtualDriver::find();
    if (device && device->instance_id().empty())
        throw std::runtime_error("missing virtual adapter identity");
    std::cout << "Virtual adapter " << (!device ? "absent" : device->disabled() ? "disabled" : "enabled")
              << std::endl;
    arc::test::Temp temp;
    auto directory = temp.root / "driver";
    create(directory, L"D:P(A;OICI;FA;;;WD)");
    refuse(directory);
    auto file = directory / "vdd_settings.xml";
    arc::display::VirtualCatalog catalog{1, {{1920, 1080, 60}}};
    VirtualDriver::write_settings(directory, catalog);
    if (state::read(file) != catalog.settings_xml())
        throw std::runtime_error("initial catalog");
    catalog.outputs = 2;
    catalog.modes.push_back({2560, 1440, 120});
    VirtualDriver::write_settings(directory, catalog);
    if (state::read(file) != catalog.settings_xml() || std::filesystem::exists(directory / "vdd_settings.xml.tmp"))
        throw std::runtime_error("catalog replacement");
    try {
        VirtualDriver::write_settings(directory, {0, {}});
        throw std::runtime_error("empty driver settings accepted");
    } catch (const std::invalid_argument &) {
        if (state::read(file) != catalog.settings_xml())
            throw std::runtime_error("invalid layout disturbed existing catalog");
    }
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
