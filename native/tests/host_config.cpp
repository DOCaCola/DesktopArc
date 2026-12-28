// SPDX-License-Identifier: MPL-2.0
#include "config.hpp"
#include "worker_settings.hpp"
#include "temp.hpp"
#include <iostream>

using namespace arc::host;
namespace pb = desktoparc::v1;
static void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}
int main() try {
    arc::test::Temp temp;
    auto path = temp.root / "host.toml";
    auto config = HostConfig::load(temp.root);
    check(!std::filesystem::exists(path) && config.signaling_port == 40400 &&
              config.ice_port_first == 40401 && config.ice_port_last == 40499 &&
              config.receives_files() && config.sends_files(), "default settings");
    auto setup = WorkerSettings{config.ice_port_first, config.ice_port_last}.encode();
    auto ports = WorkerSettings::decode(setup);
    check(ports.first == 40401 && ports.last == 40499, "worker port range");
    for (auto [first, last] : {std::pair{0, 1}, {40499, 40401}, {40000, 65536}}) {
        setup.set_ice_port_first(first);
        setup.set_ice_port_last(last);
        try {
            WorkerSettings::decode(setup);
        } catch (const std::invalid_argument &) {
            continue;
        }
        throw std::runtime_error("invalid worker range");
    }
    pb::Hello hello;
    config.sign_in_methods(hello);
    check(hello.sign_in_methods_size() == 3, "default sign-in methods");
    config.save(temp.root);
    check(HostConfig::load(temp.root) == config, "default round trip");
    std::ofstream(path) << R"(display_name = "Büro 東京"
signaling_port = 41400
file_transfer_max_bytes = 5_000_000_000
file_transfer = "client_to_host"
connection_mode = "direct_only"
restore_shortcut = [0x11, 0x7b]
openh264_path = 'D:\Media files\codec.dll'
sign_in_host_account = false
attended_approval = false
clipboard_to_client = false
clipboard_max_format_bytes = 4096
clipboard_sync_sensitive = true
future_option = 1
)";
    config = HostConfig::load(temp.root);
    check(config.display_name == "Büro 東京" && config.signaling_port == 41400 &&
              config.file_transfer_max_bytes == 5000000000ULL && config.receives_files() &&
              !config.sends_files() && config.connection_mode == ConnectionMode::DirectOnly &&
              config.restore_shortcut == std::vector<uint32_t>{17, 123} &&
              config.openh264_path == R"(D:\Media files\codec.dll)", "installed settings");
    config.sign_in_methods(hello);
    check(hello.sign_in_methods_size() == 1 && hello.sign_in_methods(0) == pb::SIGN_IN_METHOD_PAIRED_DEVICE,
          "replace advertised methods");
    auto clipboard = config.clipboard(true);
    check(!clipboard.to_client() && clipboard.from_client() && clipboard.sync_sensitive() &&
              clipboard.max_format_bytes() == 4096 && !config.clipboard(false).from_client(), "clipboard policy");
    {
        arc::test::Temp account;
        auto settings = account.root / "host.toml";
        std::string original = "# Büro 東京\r\nbroker_account = 'Üser'  # keep\r\n"
                               "broker_url = '''https://old.test''' # here\r\n"
                               "[future]\r\nunknown = 0xff\r\n";
        std::ofstream(settings, std::ios::binary) << original;
        auto updated = HostConfig::update_broker(account.root, "https://new.test", "abc", "O'Neil@example.test");
        auto text = arc::test::read(settings);
        check(updated == HostConfig::load(account.root) && updated.broker_account == "O'Neil@example.test" &&
              updated.broker_device_id == "abc" && updated.broker_url == "https://new.test" &&
              text.find("# Büro 東京\r\n") != text.npos && text.find("  # keep\r\n") != text.npos &&
              text.ends_with(" # here\r\n[future]\r\nunknown = 0xff\r\n"), "edit only broker values");
        std::filesystem::create_directory(account.root / "host.toml.tmp");
        bool blocked = false;
        try {
            HostConfig::update_broker(account.root, {}, {}, {});
        } catch (const std::system_error &) {
            blocked = true;
        }
        check(blocked && arc::test::read(settings) == text, "failed broker publication preserves settings");
    }
    config.file_transfer = FileTransfer::HostToClient;
    config.connection_mode = ConnectionMode::RelayOnly;
    config.save(temp.root);
    auto saved = arc::test::read(path);
    check(HostConfig::load(temp.root) == config && config.sends_files() && !config.receives_files() &&
              saved.find("host_to_client") != std::string::npos && saved.find("relay_only") != std::string::npos,
          "changed settings");
    config.file_transfer_max_bytes = UINT64_MAX;
    bool refused = false;
    try {
        config.save(temp.root);
    } catch (const std::out_of_range &) {
        refused = true;
    }
    check(refused && arc::test::read(path) == saved, "refuse out-of-range save before publication");
    for (auto setting : {"ice_port_first = 40500", "ice_port_last = 40400", "ice_port_first = 0"}) {
        std::ofstream(path) << setting;
        try {
            HostConfig::load(temp.root);
        } catch (const std::invalid_argument &error) {
            check(std::string_view(error.what()).find("ice_port_") != std::string_view::npos, "name invalid range");
            continue;
        }
        throw std::runtime_error("invalid service range");
    }
    for (auto invalid : {"[", "signaling_port = 65536", "ice_port_last = -1", "advertise = 1",
                         "file_transfer = 'unknown'", "connection_mode = 'invalid'", "display_name = false",
                         "restore_shortcut = [1, '2']", "restore_shortcut = 1", "idle_timeout_minutes = 2.0"}) {
        std::ofstream(path) << invalid;
        try {
            HostConfig::load(temp.root);
        } catch (const std::exception &) {
            continue;
        }
        throw std::runtime_error(invalid);
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
