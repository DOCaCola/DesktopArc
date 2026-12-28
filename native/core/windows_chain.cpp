// SPDX-License-Identifier: MPL-2.0
#include "windows_policy.hpp"

namespace arc::tls {
HCERTCHAINENGINE server_chain_engine() {
    return HCCE_CURRENT_USER;
}
} // namespace arc::tls
