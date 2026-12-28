// SPDX-License-Identifier: MPL-2.0
#include "supervisor.hpp"
#include "service_config.hpp"
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace arc::host;
using namespace std::chrono_literals;
void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}

int main() try {
    bool configured = false;
    configure_preshutdown(nullptr, [&](SC_HANDLE, DWORD level, SERVICE_PRESHUTDOWN_INFO *info) {
        configured = level == SERVICE_CONFIG_PRESHUTDOWN_INFO && info->dwPreshutdownTimeout >= 17000;
        return TRUE;
    });
    check(configured, "allow time for restore and agent exit");
    configured = false;
    configure_failure_flag(nullptr, [&](SC_HANDLE, DWORD level, SERVICE_FAILURE_ACTIONS_FLAG *flag) {
        configured = level == SERVICE_CONFIG_FAILURE_ACTIONS_FLAG && flag->fFailureActionsOnNonCrashFailures;
        return TRUE;
    });
    check(configured, "recover when the service reports a failed start or stop");
    RestartDelay retry;
    for (auto expected : {1s, 2s, 4s, 8s, 16s, 30s, 30s})
        check(retry.failed(59s) == expected, "bounded restart delay");
    check(retry.failed(60s) == 1s, "a stable run resets the delay");

    Supervisor supervisor;
    uint32_t active = 4;
    unsigned launches = 0, failures = 0;
    std::stop_token previous;
    supervisor.run([&] { return active; },
                   [&](uint32_t session, std::stop_token token) {
                       ++launches;
                       check(session == active && !token.stop_requested() && token != previous,
                             "new launch with independent cancellation");
                       previous = token;
                       if (launches == 1)
                           throw std::runtime_error("worker ended");
                       if (launches == 2) {
                           supervisor.console_changed(session);
                           check(!token.stop_requested(), "unrelated session notification");
                           active = 5;
                           supervisor.console_changed(active);
                           check(token.stop_requested(), "moving console cancels the old launch");
                           return;
                       }
                       supervisor.stop();
                       check(token.stop_requested(), "stop signal reaches the running session");
                   },
                   [&](const std::exception &error) {
                       check(std::string_view(error.what()) == "worker ended", "unexpected launch failure");
                       ++failures;
                   });
    check(launches == 3 && failures == 1, "relaunch after failure and change only");
    Supervisor ending;
    unsigned starts = 0;
    ending.run([] { return 1u; },
               [&](auto, auto) {
                   ++starts;
                   throw std::runtime_error("agent launch failed");
               },
               [&](const std::exception &) { ending.stop(); });
    check(starts == 1, "stop during recovery");
    Supervisor waiting;
    std::jthread stop([&] { waiting.stop(); });
    waiting.run([] { return UINT32_MAX; }, [&](auto, auto) { ++starts; }, [](auto &) {});
    check(starts == 1, "no launch without an active console");
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
