// SPDX-License-Identifier: MPL-2.0
#include <boost/asio/error.hpp>
#include "diagnostic.hpp"
#include "desktoparc.pb.h"
#include <iostream>

static std::string roundtrip(const std::exception &error) {
    desktoparc::v1::AgentEvent event, decoded;
    event.mutable_error()->set_message(arc::diagnostic(error));
    if (!decoded.ParseFromString(event.SerializeAsString()))
        throw std::runtime_error("diagnostic broke the event stream");
    return decoded.error().message();
}
int main() try {
    boost::system::system_error network(boost::asio::error::make_error_code(boost::asio::error::connection_reset));
    if (roundtrip(network).empty())
        throw std::runtime_error("missing network diagnostic");
    std::filesystem::filesystem_error file("copy", L"Bücher", L"Ziel-東京",
                                          std::error_code(ERROR_ACCESS_DENIED, std::system_category()));
    auto message = roundtrip(file);
    if (message.find("Bücher") == std::string::npos || message.find("Ziel-東京") == std::string::npos)
        throw std::runtime_error("lost a path in a filesystem diagnostic");
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
