// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "signin.hpp"

namespace arc::host {
// Only the trusted dispatcher supplies identity, origin, authorization and
// ownership. No credential, clipboard body or file path crosses this API.
struct SessionAudit {
    virtual ~SessionAudit() = default;
    virtual void begin(uint64_t, const Fingerprint &, std::string origin) = 0;
    virtual void connected(uint64_t, const std::string &name) = 0;
    virtual void end(uint64_t, std::string_view reason) = 0;
    virtual void owner(uint64_t) = 0;
    virtual void approval(uint64_t, std::string_view outcome) = 0;
    virtual void clipboard_request(uint64_t, bool to_client, const pb::ClipboardMessage &) = 0;
    virtual void secure_attention(uint64_t) = 0;
    virtual void restore() = 0;
    virtual void action(uint64_t, const Action &) = 0;
    virtual void file(uint64_t, const pb::FileTransferReport &) = 0;
};
} // namespace arc::host
