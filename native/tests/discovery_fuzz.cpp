// SPDX-License-Identifier: MPL-2.0
#include "nearby.hpp"
#include <algorithm>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    using namespace arc::discovery;
    std::span record(data, size);
    if (auto found = location(record); found && (!found->port || !found->target.ends_with(".local")))
        std::abort();
    if (auto text = attributes(record)) {
        Host host{};
        host.read(*text);
        if (std::ranges::any_of(host.adapters, &std::string::empty))
            std::abort();
    }
    return 0;
}
