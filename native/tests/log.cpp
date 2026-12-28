// SPDX-License-Identifier: MPL-2.0
#include "log.hpp"
#include "temp.hpp"
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>
#include <cstdlib>

using namespace arc;
static void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
#ifdef _WIN32
// Fail inside the writer while its daily file is open. The previous handler
// exits without running destructors, so a queued diagnostic would be lost.
struct FailingTerminal : std::stringbuf {
    int sync() override {
        throw std::runtime_error("terminal failed\r\non flush");
    }
};
static void termination() {
    test::Temp temp;
    std::wstring exe(32768, 0);
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size())));
    auto args = L"\"" + exe + L"\" --terminate";
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    require(CreateProcessW(exe.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           temp.root.c_str(), &startup, &process), "start terminating child");
    CloseHandle(process.hThread);
    DWORD code = 0;
    if (WaitForSingleObject(process.hProcess, 5000) == WAIT_TIMEOUT)
        TerminateProcess(process.hProcess, ERROR_TIMEOUT);
    bool exited = GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    require(exited && code == 42, "previous termination handler");
    std::string text;
    for (auto &file : std::filesystem::directory_iterator(temp.root))
        text += test::read(file.path());
    require(text.find(" ERROR thread ") != text.npos &&
            text.find(" terminated with an uncaught exception. terminal failed  on flush\n") != text.npos,
            "missing or multiline terminal diagnostic");
}
#endif
int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) try {
#ifdef _WIN32
    if (argc == 2 && std::string_view(argv[1]) == "--terminate") {
        std::set_terminate([] { std::_Exit(42); });
        FailingTerminal buffer;
        std::ostream terminal(&buffer);
        terminal.exceptions(std::ios::badbit);
        log::Writer output(".", "arc-host.log", &terminal);
        log::write(log::Level::Info, "before failure");
        return 1;
    }
    auto previous = std::get_terminate();
#endif
    require(log::threshold("DEBUG") == log::Level::Debug && log::threshold("off") == log::Level::Off &&
            log::threshold("trace") == log::Level::Trace && log::threshold("unknown") == log::Level::Info,
            "log levels");
    auto level = [](const char *name) {
#ifdef _WIN32
        _putenv_s("DESKTOPARC_LOG", name);
#else
        setenv("DESKTOPARC_LOG", name, 1);
#endif
    };
    level("warn");
    {
        const test::Temp temp;
        std::ostringstream terminal;
        {
            log::Writer writer(temp.root, "console", &terminal);
            log::write(log::Level::Info, "hidden");
            log::write(log::Level::Warning, "visible");
        }
        auto lines = terminal.str();
        require(lines.find("hidden") == lines.npos && lines.find("visible") != lines.npos &&
                test::read(std::filesystem::directory_iterator(temp.root)->path()) == lines, "console level");
    }
    level("info");
#ifdef _WIN32
    require(std::get_terminate() == previous, "restore previous handler on writer shutdown");
    termination();
#endif
    // Without a writer
    log::write(log::Level::Info, "nowhere");

    const test::Temp directory;
    constexpr int threads = 4, lines = 1000;
    {
        log::Writer writer(directory.root, "arc-agent.log");
        std::vector<std::jthread> workers;
        for (int thread = 0; thread < threads; ++thread)
            workers.emplace_back([thread] {
                for (int line = 0; line < lines; ++line)
                    log::write(log::Level::Info, std::to_string(thread) + "/" + std::to_string(line));
            });
        workers.clear();
        log::write(log::Level::Error, "two\r\nlines");
        log::attempt([] { throw std::runtime_error("no such device"); });
    }
    log::write(log::Level::Info, "nowhere");

    // The test can run over midnight.
    std::set<std::filesystem::path> files;
    for (auto &entry : std::filesystem::directory_iterator(directory.root)) {
        require(std::regex_match(entry.path().filename().string(), std::regex(R"(arc-agent\.log\.\d{4}-\d\d-\d\d)")),
                "the name of a log file");
        files.insert(entry.path());
    }
    require(files.size() == 1 || files.size() == 2, "a file per day");
    std::vector<int> next(threads);
    std::vector<std::string> rest;
    for (auto &file : files) {
        const auto day = file.extension().string().substr(1);
        std::ifstream input(file, std::ios::binary);
        for (std::string line; std::getline(input, line);) {
            std::smatch match;
            require(std::regex_match(line, match,
                                     std::regex(R"((\d{4}-\d\d-\d\d)T\d\d:\d\d:\d\d\.\d{6}Z ( INFO| WARN|ERROR) (.*))")) &&
                        match[1] == day,
                    "the format of a line");
            const std::string text = match[3];
            if (const auto slash = text.find('/'); slash != text.npos)
                require(std::stoi(text.substr(slash + 1)) == next.at(size_t(std::stoi(text)))++,
                        "the order of the lines of a thread");
            else
                rest.push_back(match[2].str() + "|" + text);
        }
    }
    require(next == std::vector<int>(threads, lines), "all lines");
    require(rest == std::vector<std::string>{"ERROR|two  lines", " WARN|no such device"}, "the last lines");
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
