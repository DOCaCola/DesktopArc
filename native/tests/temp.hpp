// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <filesystem>
#include <fstream>
#include <stdexcept>
#ifdef _WIN32
#include <random>
#else
#include <unistd.h>
#endif
namespace arc::test {
namespace fs = std::filesystem;
struct Temp {
    fs::path root;
    Temp() {
#ifdef _WIN32
        std::random_device random;
        root = fs::temp_directory_path() / ("arc-files-" + std::to_string(random()) + "-" + std::to_string(random()));
        if (!fs::create_directory(root))
            throw std::runtime_error("temp directory");
#else
        std::string pattern = (fs::temp_directory_path() / "arc-files-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::runtime_error("temp directory");
        root = pattern;
#endif
    }
    ~Temp() { fs::remove_all(root); }
};
inline std::string read(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("expected file");
    return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace arc::test
