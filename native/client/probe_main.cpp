// SPDX-License-Identifier: MPL-2.0
#include "stream_session.hpp"
#include "media.hpp"
#include "channels.hpp"
#include "direct.hpp"
#include "build_info.hpp"
#include "link.hpp"
#include <csignal>
#include <charconv>
#include <iostream>

namespace {
int run(int argc, char **argv) {
    using namespace arc;
    constexpr std::string_view usage =
        "arc-probe HOST [--port PORT | --broker URL [--connection-mode automatic|direct|relay] "
        "[--proxy URL] [--bind IP]] [--pin HEX] [--key FILE] [--paired] [--video]";
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << version << '\n';
        return 0;
    }
    if (argc < 2 || std::string_view(argv[1]) == "--help") {
        std::cout
            << usage
            << "\nAn unpinned direct request stops after reading the host fingerprint.\n"
               "For a broker use the account host name or device ID. Unknown clients request web approval.\n";
        return argc == 2 ? 0 : 2;
    }
    client::SessionConfig config;
    config.host = argv[1];
    bool video = false, explicit_port = false;
    std::optional<broker::Address> address;
    std::optional<broker::Mode> mode;
    std::optional<std::string> proxy, bind;
    for (int i = 2; i < argc; ++i) {
        std::string_view option = argv[i];
        if (option == "--paired" || option == "--video") {
            video |= option == "--video";
            config.paired = true;
            continue;
        }
        if (++i == argc)
            throw std::invalid_argument(std::string(usage));
        std::string_view value = argv[i];
        if (option == "--port") {
            explicit_port = true;
            auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), config.port);
            if (error != std::errc{} || end != value.data() + value.size() || !config.port)
                throw std::invalid_argument("invalid port");
        } else if (option == "--broker")
            address = broker::Address::parse(value);
        else if (option == "--connection-mode") {
            if (value == "automatic")
                mode = broker::Mode::Automatic;
            else if (value == "direct")
                mode = broker::Mode::Direct;
            else if (value == "relay")
                mode = broker::Mode::Relay;
            else
                throw std::invalid_argument("invalid broker connection mode");
        } else if (option == "--proxy")
            proxy = value;
        else if (option == "--bind")
            bind = boost::asio::ip::make_address(std::string(value)).to_string();
        else if (option == "--pin")
            config.pin = identity::Fingerprint::parse(value);
        else if (option == "--key")
            config.key = value;
        else
            throw std::invalid_argument(std::string(usage));
    }
    if (address) {
        if (explicit_port)
            throw std::invalid_argument("specify the broker port in the URL");
        config.broker = client::BrokerRoute{*address, mode.value_or(broker::Mode::Automatic), proxy, bind,
                                            client::HostLookup::DeviceIDOrName};
    } else if (mode || proxy || bind)
        throw std::invalid_argument("connection mode, proxy and bind require a broker");
    configure_sctp();
    std::optional<client::Media> media;
    if (video) {
        media.emplace(2);
        arc_client_set_video_sink(
            media->id(),
            [](void *, uint32_t display, uint32_t codec, bool key, uint64_t time, const uint8_t *,
               size_t size) {
                std::cout << "Display " << display << " codec " << codec << (key ? " keyframe " : " frame ")
                          << size << " bytes at " << time << " us\n";
            },
            nullptr);
    }
    auto attempt = [&] { return client::probe(config, video ? &*media : nullptr); };
    auto result = [&] {
        try {
            return attempt();
        } catch (const broker::Refused &error) {
            if (!config.broker || error.status != 403)
                throw;
            client::enroll_device(config, [](auto origin, auto code, auto lifetime) {
                std::cout << "Open " << origin << "/device and enter " << code << " (valid for "
                          << lifetime.count() << " seconds)" << std::endl;
            });
            return attempt();
        }
    }();
    std::cout << "Host fingerprint " << result.fingerprint.hex() << '\n';
    if (!result.welcome) {
        std::cout << "Compare the fingerprint with the host before connecting with --pin.\n";
        return 0;
    }
    auto &hello = *result.welcome;
    std::cout << "Protocol " << hello.protocol_major() << '.' << hello.protocol_minor() << '\n';
    for (auto option : hello.sign_in_methods())
        std::cout << "Offered " << desktoparc::v1::SignInMethod_Name(desktoparc::v1::SignInMethod(option))
                  << '\n';
    if (result.signed_in) {
        std::cout << "Paired sign-in succeeded\n";
        for (auto &mac : result.signed_in->adapters)
            std::cout << "Wake adapter " << mac << '\n';
    }
    return 0;
}
} // namespace
int main(int argc, char **argv) {
    std::signal(SIGPIPE, SIG_IGN);
    int status = 1;
    try {
        status = run(argc, argv);
    } catch (const arc::direct::ChangedKey &error) {
        std::cerr << "Host key changed. Observed fingerprint " << error.observed.hex() << '\n';
    } catch (const std::exception &error) {
        std::cerr << "Probe failed - " << error.what() << '\n';
    }
    rtc::Cleanup().get();
    return status;
}
