// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <openssl/ssl.h>
#include <windows.h>
#include <wincrypt.h>
#include <string>

namespace arc::tls {
// The restricted worker test links a private chain engine with an isolated fixture root.
HCERTCHAINENGINE server_chain_engine();
bool evaluate_server(X509_STORE_CTX *, std::wstring name, HCERTCHAINENGINE);
} // namespace arc::tls
