// SPDX-License-Identifier: MPL-2.0
#include "worker_errors.hpp"
#include "log.hpp"
#include <utility>

namespace arc::ipc {
using namespace win;
using namespace std::chrono_literals;

bool WorkerLogBudget::take(Deadline now, uint64_t &suppressed) {
    std::lock_guard lock(mutex);
    constexpr auto interval = 5s;
    if (credits == burst) {
        refill = now;
    } else if (now >= refill + interval) {
        auto count = (now - refill) / interval;
        credits = int(std::min<int64_t>(burst, credits + count));
        refill = credits == burst ? now : refill + count * interval;
    }
    if (!credits) {
        ++dropped;
        return false;
    }
    --credits;
    suppressed = std::exchange(dropped, 0);
    return true;
}

void WorkerErrors::append(std::string_view bytes, Deadline now) {
    while (!bytes.empty()) {
        auto end = bytes.find('\n');
        auto part = bytes.substr(0, end);
        auto count = std::min(limit - line.size(), part.size());
        line.append(part.data(), count);
        truncated |= count < part.size();
        if (end == bytes.npos)
            return;
        flush(now);
        bytes.remove_prefix(end + 1);
    }
}

void WorkerErrors::flush(Deadline now) {
    if (line.ends_with('\r'))
        line.pop_back();
    uint64_t suppressed;
    if (!line.empty() && budget.take(now, suppressed)) {
        // Preserve localized diagnostics. Replace invalid UTF-8, including
        // a partial character at the cap, and remove control/format codes.
        wchar_t wide[limit];
        int n = MultiByteToWideChar(CP_UTF8, 0, line.data(), int(line.size()), wide, limit);
        for (auto &c : std::span(wide, n))
            if (c < 32 || (c >= 127 && c <= 159) || (c >= 0x2028 && c <= 0x202e) ||
                (c >= 0x2066 && c <= 0x2069))
                c = ' ';
        char text[3 * limit];
        auto size = WideCharToMultiByte(CP_UTF8, 0, wide, n, text, sizeof text, nullptr, nullptr);
        if (size > int(limit)) {
            size = int(limit);
            while ((text[size] & 0xc0) == 0x80)
                --size;
            truncated = true;
        }
        std::string message = "arc-network stderr ";
        if (suppressed)
            message += "[" + std::to_string(suppressed) + " suppressed] ";
        message.append(text, size);
        if (truncated)
            message += " [truncated]";
        log::write(log::Level::Warning, message);
    }
    line.clear();
    truncated = false;
}

WorkerErrorPipe::WorkerErrorPipe(const std::wstring &name, SECURITY_ATTRIBUTES &security)
    : input(name, false, &security), stop(own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "worker log stop")) {
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    output = own(CreateFileW(name.c_str(), GENERIC_WRITE, 0, &inherit, OPEN_EXISTING,
                             SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr), "open worker stderr");
    input.accept(GetCurrentProcess(), GetCurrentProcessId(), steady_clock::now() + 5s);
}

void WorkerErrorPipe::launched() {
    output.reset();
    reader = std::jthread([this](std::stop_token token) {
        static WorkerLogBudget budget;
        WorkerErrors lines(budget);
        std::stop_callback cancel(token, [this] { SetEvent(stop.get()); });
        char buffer[8192];
        try {
            // Drain even when throttled. Bound teardown if a writer survives
            // job closure or there is a continuous stream of synchronous reads.
            auto deadline = Deadline::max();
            for (;;) {
                if (token.stop_requested() && deadline == Deadline::max())
                    deadline = steady_clock::now() + 100ms;
                auto count = input.transfer_some(std::span<char>(buffer), deadline, stop.get());
                lines.append({buffer, count}, steady_clock::now());
            }
        } catch (const std::system_error &error) {
            auto code = error.code().value();
            if (code != ERROR_BROKEN_PIPE && !token.stop_requested())
                log::write(log::Level::Warning, "worker stderr read failed " + diagnostic(error));
        }
        lines.flush(steady_clock::now());
        input.close();
    });
}
} // namespace arc::ipc
