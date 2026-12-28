// SPDX-License-Identifier: MPL-2.0
#include <openssl/ssl.h>
#include <iostream>
#include <memory>
#include <string_view>

#ifndef OPENSSL_NO_AUTOLOAD_CONFIG
#error Windows programs require OpenSSL built with no-autoload-config
#endif

int main(int argc, char **argv) {
    // The control process deliberately reads the test file. The ordinary
    // process takes the application's first-context path without init flags.
    const bool control = argc == 2 && std::string_view(argv[1]) == "--control";
    if (control && OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG, nullptr) != 1)
        return 1;
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    if (!context) {
        std::cerr << "TLS context creation failed\n";
        return 1;
    }
    const auto *dir = OPENSSL_info(OPENSSL_INFO_CONFIG_DIR);
    if (!dir || std::string_view(dir) != "C:/Program Files/DesktopArc/ssl") {
        std::cerr << "Unexpected OpenSSL configuration directory\n";
        return 1;
    }
    const auto minimum = SSL_CTX_get_min_proto_version(context.get());
    if (minimum != (control ? TLS1_3_VERSION : 0)) {
        std::cerr << "Unexpected minimum TLS version " << minimum << " (control=" << control << ")\n";
        return 1;
    }
}
