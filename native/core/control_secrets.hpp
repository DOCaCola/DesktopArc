// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <openssl/crypto.h>
#include <string>

namespace arc {
// Wipe the bytes owned here, including on exceptional exits. This does not
// cover internal allocations in protobuf or the RTC stack.
template <class Buffer> struct Wipe {
    Buffer &bytes;
    explicit Wipe(Buffer &value) : bytes(value) {}
    Wipe(const Wipe &) = delete;
    ~Wipe() {
        if (!bytes.empty())
            OPENSSL_cleanse(bytes.data(), bytes.size());
    }
};
struct ControlSecrets {
    desktoparc::v1::ControlMessage &message;
    ~ControlSecrets() {
        if (message.has_console_sign_in())
            wipe(*message.mutable_console_sign_in()->mutable_password());
        if (message.has_sign_in() && message.sign_in().has_host_account())
            wipe(*message.mutable_sign_in()->mutable_host_account()->mutable_password());
    }
    static void wipe(std::string &bytes) {
        if (!bytes.empty())
            OPENSSL_cleanse(bytes.data(), bytes.size());
    }
};
} // namespace arc
