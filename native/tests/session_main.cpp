// SPDX-License-Identifier: MPL-2.0
#include "session_fixture.hpp"
#include <csignal>
#include <iostream>

int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    std::string mode = argc > 1 ? argv[1] : "";
    addresses();
    exercise_session(mode);
    if (mode == "proxy-cut-tls") {
        // This backend requires new ICE agents for a new ICE generation.
        for (int generation = 1; generation <= 2; generation++) {
            std::cout << "fresh peers " << generation << std::endl;
            exercise_session("proxy-tls");
        }
    }
    rtc::Cleanup().get();
} catch (const std::exception &e) {
    std::cerr << "Failed at " << e.what() << '\n';
    return 1;
}
