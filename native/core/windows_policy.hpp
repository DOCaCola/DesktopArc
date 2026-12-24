// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <openssl/ssl.h>
#include <windows.h>
#include <wincrypt.h>
#include <string>

namespace arc::tls {
// Only the platform test supplies a private chain engine with a fixture root.
bool evaluate_server(X509_STORE_CTX *, std::wstring name, HCERTCHAINENGINE);
} // namespace arc::tls
