// SPDX-License-Identifier: MPL-2.0
#include "mdns.hpp"
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    using namespace arc::discovery;
    Answers answers;
    if (answers.add({data, size})) {
        for (auto &packet : answers.missing())
            if (packet.size() > 1400 || packet.size() <= 12)
                std::abort();
        for (auto &host : answers.hosts({}))
            if (host.instance.empty() || host.hostname.empty() || !host.port)
                std::abort();
    } else if (!answers.hosts({}).empty() || !answers.missing().empty()) {
        std::abort();
    }
    return 0;
}
