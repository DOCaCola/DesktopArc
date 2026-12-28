// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "host_dial.hpp"
#include <ws2tcpip.h>

// This Winsock import is missing from the MinGW headers.
#ifdef __MINGW32__
extern "C" int WSAAPI GetAddrInfoExCancel(LPHANDLE);
#endif

namespace arc::broker::win {
Proxy automatic(const Address &, std::stop_token, const wchar_t *script);
struct Resolver {
    decltype(&GetAddrInfoExW) start = GetAddrInfoExW;
    decltype(&GetAddrInfoExCancel) cancel = GetAddrInfoExCancel;
};
std::vector<boost::asio::ip::tcp::endpoint> resolve(const std::string &, uint16_t, std::stop_token,
                                                   Resolver = {});
} // namespace arc::broker::win
