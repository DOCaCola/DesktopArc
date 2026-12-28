// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "link.hpp"
#include "worker.pb.h"
#include <boost/asio/ssl/error.hpp>
#include <boost/beast/core/error.hpp>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <windows.h>

namespace arc::broker {
// Never forward network exceptions to the service. They can contain URLs,
// credentials and peer-controlled text.
inline auto failure_kind(std::exception_ptr error, bool discovering) {
    using Event = desktoparc::worker::v1::BrokerEvent;
    try {
        std::rethrow_exception(error);
    } catch (const ProxyRefused &) {
        return Event::PROXY;
    } catch (const boost::system::system_error &failure) {
        auto ec = failure.code();
        if (ec == boost::asio::error::timed_out || ec == boost::beast::error::timeout)
            return Event::TIMEOUT;
        if (ec.category() == boost::asio::error::get_ssl_category() &&
            ERR_GET_REASON(ec.value()) == SSL_R_CERTIFICATE_VERIFY_FAILED)
            return Event::CERTIFICATE;
        return Event::CONNECTION;
    } catch (const std::system_error &failure) {
        if (failure.code().value() == ERROR_TIMEOUT)
            return Event::TIMEOUT;
        return discovering ? Event::PROXY : Event::CONNECTION;
    } catch (const std::exception &) {
        return discovering ? Event::PROXY : Event::PROTOCOL;
    }
}
} // namespace arc::broker
