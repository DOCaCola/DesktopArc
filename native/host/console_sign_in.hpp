// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "runtime.hpp"

namespace arc::host {
bool console_provider_registered();
class ConsoleSignIn {
    struct State;
    std::unique_ptr<State> state;
  public:
    using Reply = std::function<void(pb::ConsoleSignInResult)>;
    struct Settings {
        std::wstring pipe;
        std::function<uint32_t()> active_session;
        std::chrono::milliseconds io_timeout{5000}, result_timeout{60000};
    };
    explicit ConsoleSignIn(Audit &);
    ConsoleSignIn(Audit &, Settings);
    ~ConsoleSignIn();
    void request(const Fingerprint &, const std::string &device_name, const pb::ConsoleSignIn &, Reply);
};
} // namespace arc::host
