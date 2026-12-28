// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <boost/asio/ip/tcp.hpp>
#include <chrono>
#include <optional>
#include <stop_token>

namespace arc::broker {
// One setup operation at a time on the dial thread. Only that thread touches
// the socket. Drain cancellation before releasing the operation's buffers.
template <class Start>
void dial_step(boost::asio::ip::tcp::socket &socket, std::stop_token stop, std::chrono::seconds limit, Start start) {
    auto &io = static_cast<boost::asio::io_context &>(socket.get_executor().context());
    io.restart();
    std::stop_callback withdraw(stop, [&] { io.stop(); });
    if (stop.stop_requested())
        throw boost::system::system_error(boost::asio::error::operation_aborted);
    std::optional<boost::system::error_code> status;
    start([&](boost::system::error_code error, auto...) { status = error; });
    auto deadline = std::chrono::steady_clock::now() + limit;
    while (!status && io.run_one_until(deadline)) {}
    if (!status || stop.stop_requested()) {
        boost::system::error_code unused;
        socket.close(unused);
        io.restart();
        while (!status && io.run_one()) {}
        throw boost::system::system_error(stop.stop_requested() ? boost::asio::error::operation_aborted
                                                                : boost::asio::error::timed_out);
    }
    if (*status)
        throw boost::system::system_error(*status);
}
} // namespace arc::broker
