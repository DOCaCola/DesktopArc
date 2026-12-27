// SPDX-License-Identifier: MPL-2.0
#include "log.hpp"
#include "temp.hpp"
#include <fstream>
#include <iostream>
#include <regex>
#include <set>

using namespace arc;
static void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
int main() try {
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
