// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unistd.h>
namespace arc::test {
namespace fs = std::filesystem;
struct Temp {
    fs::path root;
    Temp() {
        std::string pattern = (fs::temp_directory_path() / "arc-files-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::runtime_error("temp directory");
        root = pattern;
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
