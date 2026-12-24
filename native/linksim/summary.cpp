// SPDX-License-Identifier: MPL-2.0
#include "summary.hpp"
#include <nlohmann/json.hpp>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>

namespace arc::sim {
namespace {
namespace fs = std::filesystem;
constexpr std::array columns = {"scroll fps",   "scroll age ms", "scroll age p95",    "video fps",
                                "video age ms", "video age p95", "video latency p50", "video Mbps",
                                "frozen s",     "link drops %",  "loss cuts",         "delay cuts"};
struct Mean {
    double sum = 0;
    size_t count = 0;
    void add(double number) {
        sum += number;
        ++count;
    }
    double value() const { return sum / count; }
};
struct Row {
    std::string folder;
    size_t count = 0;
    std::array<Mean, columns.size()> metrics;
};
std::ifstream input(const fs::path &path) {
    std::ifstream in(path);
    if (!in)
        throw std::runtime_error("opening " + path.string());
    in.exceptions(std::ios::badbit);
    return in;
}
double drops(const fs::path &path) {
    auto in = input(path);
    uint64_t arrivals = 0, departures = 0;
    std::string line;
    while (std::getline(in, line)) {
        auto start = line.find_first_not_of(" \t");
        if (start == line.npos)
            continue;
        auto at = line.find_first_not_of(" \t", line.find_first_of(" \t", start));
        if (at == line.npos ||
            (at + 1 < line.size() && line[at + 1] != ' ' && line[at + 1] != '\t' && line[at + 1] != '\r'))
            continue;
        if (line[at] == '+')
            ++arrivals;
        if (line[at] == '-')
            ++departures;
    }
    return arrivals > departures ? 100. * double(arrivals - departures) / arrivals : 0.;
}
void collect(Row &row, const nlohmann::json &report, fs::path file) {
    ++row.count;
    std::array<Mean, 8> sample;
    double frozen = 0;
    for (auto &phase : report.at("phases")) {
        frozen += phase.at("frozen_ms").get<double>() / 1000.;
        auto &activity = phase.at("activity");
        if (activity != "scroll" && activity != "video")
            continue;
        unsigned index = activity == "scroll" ? 0 : 3;
        sample[index].add(phase.at("shown_fps"));
        auto &age = phase.at("screen_age_ms");
        sample[index + 1].add(age.is_null() ? 0. : age.at("mean").get<double>());
        sample[index + 2].add(age.is_null() ? 0. : age.at("p95").get<double>());
        if (index == 3) {
            sample[6].add(phase.at("latency_ms").at("p50"));
            sample[7].add(phase.at("sent_mbps"));
        }
    }
    // A scene with several scroll phases contributes one mean per run.
    for (unsigned i = 0; i < sample.size(); i++)
        if (sample[i].count)
            row.metrics[i].add(sample[i].value());
    row.metrics[8].add(frozen);
    auto stem = file.replace_extension("").string();
    row.metrics[9].add(drops(stem + ".downlink.log"));
    auto log = input(stem + ".send.log");
    std::string line;
    size_t loss = 0, delay = 0;
    while (std::getline(log, line)) {
        loss += line.find("cut for loss") != line.npos;
        delay += line.find("cut for delay") != line.npos;
    }
    row.metrics[10].add(double(loss));
    row.metrics[11].add(double(delay));
}
} // namespace
void summarize(std::span<char *> folders, std::ostream &out) {
    if (folders.empty())
        throw std::invalid_argument("summarize requires at least one folder");
    using Key = std::pair<std::string, std::string>;
    std::map<Key, std::vector<Row>> rows;
    for (auto name : folders) {
        fs::path folder(name);
        while (!folder.has_filename() && folder.has_relative_path())
            folder = folder.parent_path();
        auto label = folder.has_filename() ? folder.filename().string() : folder.string();
        std::map<Key, Row> group;
        for (auto &file : fs::directory_iterator(folder)) {
            if (file.path().extension() != ".json")
                continue;
            auto in = input(file.path());
            auto report = nlohmann::json::parse(in);
            auto &row =
                group[{report.at("profile").get<std::string>(), report.at("scene").get<std::string>()}];
            row.folder = label;
            collect(row, report, file.path());
        }
        for (auto &[key, row] : group)
            rows[key].push_back(std::move(row));
    }
    out << "| profile | scene | folder | runs |";
    for (auto column : columns)
        out << ' ' << column << " |";
    out << "\n|";
    for (size_t i = 0; i < columns.size() + 4; ++i)
        out << "---|";
    out << '\n' << std::fixed << std::setprecision(1);
    for (auto &[key, list] : rows)
        for (auto &row : list) {
            out << "| " << key.first << " | " << key.second << " | " << row.folder << " | " << row.count
                << " |";
            for (auto &m : row.metrics) {
                if (m.count)
                    out << ' ' << m.value() << " |";
                else
                    out << " - |";
            }
            out << '\n';
        }
}
} // namespace arc::sim
