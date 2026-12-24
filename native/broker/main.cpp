// SPDX-License-Identifier: MPL-2.0
#include "server.hpp"
#include <toml++/toml.hpp>
#include <boost/asio/ip/address.hpp>
#include <iostream>
#include <ctime>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include <openssl/crypto.h>

namespace arc::broker {
Config load(const std::string &path) {
    auto file = toml::parse_file(path);
    auto required = [&](auto field) {
        auto value = field.template value<std::string>();
        if (!value || value->empty())
            throw std::invalid_argument("missing broker configuration value");
        return *value;
    };
    for (auto &[key, value] : file)
        if (key != "listen" && key != "database" && key != "public_url" && key != "tls" && key != "relays" &&
            key != "registration" && key != "trusted_proxies")
            throw std::invalid_argument("unknown broker configuration key " + std::string(key.str()));
    Config config;
    config.listen = required(file["listen"]);
    config.database = required(file["database"]);
    config.address = Address::parse(required(file["public_url"]));
    if (file.contains("tls")) {
        config.certificate = required(file["tls"]["certificate"]);
        config.key = required(file["tls"]["key"]);
    }
    if (file.contains("relays")) {
        RelayConfig relays;
        relays.secret = required(file["relays"]["secret"]);
        auto urls = file["relays"]["urls"].as_array();
        if (!urls)
            throw std::invalid_argument("missing relay URLs");
        for (auto &url : *urls)
            relays.urls.push_back(required(toml::node_view(url)));
        config.relay = std::move(relays);
    }
    if (file.contains("registration")) {
        auto policy = required(file["registration"]);
        if (policy != "open" && policy != "closed")
            throw std::invalid_argument("invalid registration policy");
        config.registration = policy == "open";
    }
    if (file.contains("trusted_proxies")) {
        auto proxies = file["trusted_proxies"].as_array();
        if (!proxies)
            throw std::invalid_argument("expected trusted proxy list");
        for (auto &proxy : *proxies)
            config.proxies.push_back(
                boost::asio::ip::make_address(required(toml::node_view(proxy))).to_string());
    }
    return config;
}
int run(std::span<char *> args) {
    std::string file = "broker.toml";
    if (args.size() >= 2 && View(args.front()) == "--config") {
        file = args[1];
        args = args.subspan(2);
    }
    if (!args.empty() && View(args.front()) == "certificate") {
        std::vector<std::string> names;
        std::string cert, key;
        args = args.subspan(1);
        while (args.size() >= 2) {
            View flag(args[0]);
            if (flag == "--name")
                names.emplace_back(args[1]);
            else if (flag == "--certificate" && cert.empty())
                cert = args[1];
            else if (flag == "--key" && key.empty())
                key = args[1];
            else
                throw std::invalid_argument("invalid certificate option");
            args = args.subspan(2);
        }
        if (!args.empty() || names.empty() || cert.empty() || key.empty())
            throw std::invalid_argument("expected --name NAME ... --certificate FILE --key FILE");
        auto fingerprint = certificate(names, cert, key);
        std::cout << "certificate SHA-256 " << fingerprint << '\n';
        return 0;
    }
    auto config = load(file);
    if (args.size() == 1 && View(args[0]) == "serve") {
        serve(config);
        return 0;
    }
    Store store(config.database);
    if (args.size() == 2 && View(args[0]) == "account" && View(args[1]) == "list") {
        for (auto &account : store.accounts()) {
            std::cout << account.email << " (" << account.name << ")\n";
            for (auto &device : store.devices(account.id))
                std::cout << "  " << device.id << " " << device.role << " " << device.name << " "
                          << device.platform << '\n';
        }
        return 0;
    }
    if (args.size() == 6 && View(args[0]) == "account" && View(args[1]) == "add") {
        std::map<View, View> options{{args[2], args[3]}, {args[4], args[5]}};
        auto email = options.at("--email"), name = options.at("--name");
        if (email.empty() || name.empty())
            throw std::invalid_argument("expected account email and name");
        std::array<char, 1024> password{};
        struct Wipe {
            std::span<char> buffer;
            ~Wipe() { OPENSSL_cleanse(buffer.data(), buffer.size()); }
        } wipe{password};
#ifdef _WIN32
        auto terminal = _isatty(_fileno(stdin));
#else
        auto terminal = isatty(STDIN_FILENO);
#endif
        if (terminal) {
            if (EVP_read_pw_string(password.data(), int(password.size()), "Password: ", 0) != 0)
                throw std::runtime_error("reading account password");
        } else if (!std::cin.getline(password.data(), password.size())) {
            throw std::runtime_error("reading account password");
        }
        View secret(password.data());
        if (secret.ends_with('\r'))
            secret.remove_suffix(1);
        if (std::ranges::count_if(secret, [](unsigned char c) { return (c & 0xc0) != 0x80; }) < 10)
            throw std::invalid_argument("account passwords need at least ten characters");
        if (!store.add_account(email, name, secret, std::time(nullptr)))
            throw std::runtime_error("email already registered");
        return 0;
    }
    if (args.size() == 3 && View(args[0]) == "device" && View(args[1]) == "remove") {
        if (!store.remove(args[2], true))
            throw std::runtime_error("unknown device");
        return 0;
    }
    throw std::invalid_argument("expected serve, certificate, account add, account list or device remove");
}
} // namespace arc::broker
int main(int argc, char **argv) {
    try {
        return arc::broker::run({argv + 1, static_cast<size_t>(argc - 1)});
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
