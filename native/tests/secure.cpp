// SPDX-License-Identifier: MPL-2.0
#include "loopback.hpp"
#include "session.hpp"
using namespace arc;
int main() {
    auto device = identity::Device::generate();
    auto expected = device.public_key().fingerprint();
    bool asked = false;
    test::Loopback first(device, {}, [&](auto observed) {
        asked = true;
        return observed == expected;
    });
    if (!asked || first.client->host_key().fingerprint() != expected)
        throw std::runtime_error("first use");
    first.host->send(R"({"type":"candidate","candidate":null})");
    if (first.client->receive() != R"({"type":"candidate","candidate":null})")
        throw std::runtime_error("candidate");
    bool changed = false;
    try {
        test::Loopback mismatch(device, identity::Device::generate().public_key().fingerprint(), [](auto) {
            throw std::logic_error("pin bypass");
            return true;
        });
    } catch (const direct::ChangedKey &change) {
        changed = change.observed == expected;
    }
    if (!changed)
        throw std::runtime_error("replacement host accepted");
    bool refused = false;
    try {
        test::Loopback untrusted(device, {}, [&](auto) {
            refused = true;
            return false;
        });
        return 1;
    } catch (const std::runtime_error &) {
        if (!refused)
            throw;
    }
    test::Loopback known(device, expected);
    std::string large(75000, 't');
    auto write = std::async(std::launch::async, [&] { known.client->send(large); });
    if (known.host->receive() != large)
        throw std::runtime_error("fragmented message");
    write.get();
    try {
        known.client->send(std::string(max_frame + 1, 'x'));
        return 1;
    } catch (const std::length_error &) {
    }
}
