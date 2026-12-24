// SPDX-License-Identifier: MPL-2.0
// Standalone timeout measurement. No media or network callbacks run here.
#include "session_wake.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <random>
#include <string_view>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

namespace {
#ifdef _WIN32
void require(BOOL ok, const char *operation) {
    if (!ok)
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
}

// Run each policy in a fresh process. Only this diagnostic and its
// calling thread change priority. No GPU or input scheduling changes.
void stream_policy() {
    HANDLE process = GetCurrentProcess();
    HANDLE thread = GetCurrentThread();
    require(SetPriorityClass(process, ABOVE_NORMAL_PRIORITY_CLASS), "SetPriorityClass");
    require(SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL), "SetThreadPriority");
    constexpr ULONG mask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    PROCESS_POWER_THROTTLING_STATE state{PROCESS_POWER_THROTTLING_CURRENT_VERSION, mask, 0};
    require(SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state)),
            "SetProcessInformation");
    PROCESS_POWER_THROTTLING_STATE actual{PROCESS_POWER_THROTTLING_CURRENT_VERSION, 0, 0};
    require(GetProcessInformation(process, ProcessPowerThrottling, &actual, sizeof(actual)),
            "GetProcessInformation");
    if (GetPriorityClass(process) != ABOVE_NORMAL_PRIORITY_CLASS ||
        GetThreadPriority(thread) != THREAD_PRIORITY_ABOVE_NORMAL || !(actual.ControlMask & mask) ||
        (actual.StateMask & mask))
        throw std::runtime_error("stream scheduling readback mismatch");
}

class OneMillisecond {
  public:
    OneMillisecond() {
        if (timeBeginPeriod(1) != TIMERR_NOERROR)
            throw std::runtime_error("timeBeginPeriod failed");
    }
    OneMillisecond(const OneMillisecond &) = delete;
    ~OneMillisecond() {
        if (timeEndPeriod(1) != TIMERR_NOERROR) {
            std::fputs("timeEndPeriod failed\n", stderr);
            std::terminate();
        }
    }
};
#endif

struct Sample {
    int requested;
    double elapsed;
};

std::vector<Sample> collect(int rounds) {
    using namespace std::chrono;
    arc::SessionWake wake;
    std::array requests{250, 800, 1000, 2000, 3000, 5000};
    std::mt19937 order(71527);
    std::vector<Sample> samples;
    samples.reserve(rounds * requests.size());
    for (int round = 0; round < rounds; ++round) {
        std::shuffle(requests.begin(), requests.end(), order);
        for (auto us : requests) {
            auto start = arc::Clock::now();
            auto deadline = start + ceil<arc::Clock::duration>(microseconds(us));
            bool notified = wake.wait(deadline);
            auto end = arc::Clock::now();
            if (notified || end < deadline)
                throw std::runtime_error("unexpected early wake");
            samples.push_back({us, duration<double, std::micro>(end - start).count()});
        }
    }
    return samples;
}

std::vector<Sample> probe(std::string_view mode, int rounds) {
    if (mode == "baseline")
        return collect(rounds);
#ifdef _WIN32
    if (mode == "stream" || mode == "timer") {
        if (mode == "stream")
            stream_policy();
        OneMillisecond timer;
        return collect(rounds);
    }
#endif
    throw std::invalid_argument("unsupported wait policy");
}
} // namespace

int main(int argc, char **argv) try {
    if (argc != 2 && !(argc == 3 && std::string_view(argv[2]) == "--smoke"))
        throw std::invalid_argument("usage: arc-wait-probe MODE [--smoke]");
    auto samples = probe(argv[1], argc == 3 ? 1 : 1000);
    std::puts("policy,request_us,elapsed_us,late_us");
    for (auto sample : samples)
        std::printf("%s,%d,%.3f,%.3f\n", argv[1], sample.requested, sample.elapsed,
                    sample.elapsed - sample.requested);
    return std::fflush(stdout) != 0 || std::ferror(stdout);
} catch (const std::exception &error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
