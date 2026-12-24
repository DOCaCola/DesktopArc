// SPDX-License-Identifier: MPL-2.0
#include "test_signer.hpp"
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <future>
#include <iostream>
using namespace arc::identity;

namespace {
using namespace arc::test;
void reject_mismatch() {
    auto signer = std::make_shared<TestKey>();
    signer->advertised = TestKey().point();
    try {
        platform_device(signer);
    } catch (const std::runtime_error &) {
        require(signer->calls == 1);
        ERR_clear_error();
        return;
    }
    throw std::runtime_error("accepted a signer with an unrelated public key");
}
void exercise() {
    auto signer = std::make_shared<TestKey>();
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    require(bool(server));
    auto pin = [&] {
        auto device = platform_device(signer);
        auto pub = device.public_key();
        auto proof = Proof::description(Role::Host, "a=fingerprint:sha-256 01:23:AB");
        require(pub.verify(proof, device.sign(proof)));
        const std::string host = "localhost";
        device.configure_server(server.get(), {&host, 1});
        return pub.fingerprint();
    }();
    auto key = SSL_CTX_get0_privatekey(server.get());
    BIGNUM *scalar = nullptr;
    require(key && EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_PRIV_KEY, &scalar) != 1);
    OSSL_PARAM *params = nullptr;
    require(EVP_PKEY_todata(key, EVP_PKEY_KEYPAIR, &params) != 1);
    ERR_clear_error();
    for (int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        auto calls = signer->calls.load();
        handshake(server.get(), pin, version);
        require(signer->calls == calls + 1);
    }
    std::array<std::future<void>, 4> requests;
    auto before = signer->calls.load();
    for (auto &request : requests)
        request = std::async(std::launch::async, [&] { handshake(server.get(), pin, TLS1_3_VERSION); });
    for (auto &request : requests)
        request.get();
    require(signer->calls == before + requests.size());
    signer->fail = true;
    auto calls = signer->calls.load();
    try {
        handshake(server.get(), pin, TLS1_3_VERSION);
    } catch (const ServerHandshakeFailure &) {
        require(signer->calls == calls + 1);
        ERR_clear_error();
        return;
    }
    throw std::runtime_error("handshake succeeded after losing the signing key");
}
} // namespace
int main() {
    try {
        reject_mismatch();
        exercise();
        std::array<std::future<void>, 4> tasks;
        for (auto &task : tasks)
            task = std::async(std::launch::async, exercise);
        for (auto &task : tasks)
            task.get();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        ERR_print_errors_fp(stderr);
        return 1;
    }
}
