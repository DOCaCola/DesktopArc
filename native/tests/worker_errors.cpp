// SPDX-License-Identifier: MPL-2.0
#include "worker_errors.hpp"
#include "log.hpp"
#include "temp.hpp"
#include <iostream>
#include <sstream>

namespace {
using namespace arc::ipc;
using namespace arc::ipc::win;
using namespace std::chrono_literals;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

void framing() {
    WorkerLogBudget budget;
    WorkerErrors first(budget), next(budget);
    auto now = steady_clock::now();
    first.append("Gr\xc3", now);
    first.append("\xbc\xc3\x9f" "e\r", now);
    first.append("\n\n\r\n", now);
    first.append(std::string_view("a\0b\x1b\r", 5), now);
    first.append("\xe2\x80\xa8" "end\n", now);
    first.append(std::string(1023, 'x') + "\xc3\xbc", now);
    first.append(std::string(1 << 20, 'X') + "\n", now);
    first.append("bad\xff\n", now);
    next.append("1\n2\n3\n4\n", now);
    first.append("drop\ndrop\n", now + 4999ms);
    next.append("resumed\ndrop\n", now + 5s);
    first.append("partial", now + 10s);
    first.flush(now + 10s);
}

// Exercise a real synchronous writer and an overlapped reader without
// a service logon. Keep a second writer open through cancellation.
void pipe_test() {
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    auto name = LR"(\\.\pipe\DesktopArc-Errors-Test-)" + std::to_wstring(GetCurrentProcessId());
    Handle writer;
    for (bool keep : {false, true}) {
        WorkerErrorPipe pipe(name, security);
        HANDLE duplicate;
        check(DuplicateHandle(GetCurrentProcess(), pipe.writer(), GetCurrentProcess(), &duplicate,
                              0, FALSE, DUPLICATE_SAME_ACCESS), "duplicate test writer");
        writer.reset(duplicate);
        pipe.launched();
        if (keep)
            continue;
        auto send = [&](const std::string &text) {
            DWORD written = 0;
            check(WriteFile(writer.get(), text.data(), DWORD(text.size()), &written, nullptr), "test stderr");
            require(written == text.size(), "incomplete test write");
        };
        send("from the pipe\r\n");
        send(std::string(1 << 20, 'z') + "\ntail");
        check(FlushFileBuffers(writer.get()), "flush test pipe");
        writer.reset();
    }
}
} // namespace

int main() try {
    _putenv_s("DESKTOPARC_LOG", "warn");
    arc::test::Temp temp;
    std::ostringstream result;
    {
        arc::log::Writer writer(temp.root, "arc-host.log", &result);
        framing();
        pipe_test();
    }
    auto lines = result.str();
    auto contains = [&](const std::string &part) { return lines.find(part) != lines.npos; };
    require(std::count(lines.begin(), lines.end(), '\n') == 13, "line count after rate limit");
    require(contains(" WARN arc-network stderr Gr\xc3\xbc\xc3\x9f" "e\n"), "split UTF-8 and CRLF");
    require(contains("stderr a b   end\n"), "control characters");
    require(contains(std::string(1023, 'x') + " [truncated]\n"), "truncate at character boundary");
    require(contains("bad\xef\xbf\xbd\n"), "invalid UTF-8");
    require(contains("[2 suppressed] resumed\n") && contains("[1 suppressed] partial\n") &&
            !contains("drop"), "shared budget and trailing line");
    require(contains("stderr from the pipe\n") && contains("stderr tail\n"), "drain and EOF");
    require(lines.size() < 4096, "bounded output");
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
