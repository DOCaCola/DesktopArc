// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <string>
#include <system_error>
#ifdef _WIN32
#include <filesystem>
#include <windows.h>
#endif

namespace arc {
// Protobuf strings require UTF-8. On Windows the system category renders
// localized messages in the process ANSI code page, including HRESULTs.
inline std::string diagnostic(const std::exception &error) {
#ifdef _WIN32
    if (const auto *file = dynamic_cast<const std::filesystem::filesystem_error *>(&error)) {
        // A filesystem exception can mix a localized system message with
        // UTF-8 filenames. Convert the native paths independently.
        auto message = diagnostic(std::system_error(file->code(), "filesystem"));
        for (auto *path : {&file->path1(), &file->path2()}) {
            if (!path->empty()) {
                auto name = path->u8string();
                message += " [";
                message.append(reinterpret_cast<const char *>(name.data()), name.size());
                message += "]";
            }
        }
        return message;
    }
    const auto *system = dynamic_cast<const std::system_error *>(&error);
    if (system && system->code().category() == std::system_category()) {
        const auto text = error.what();
        int length = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
        std::wstring wide(length, 0);
        MultiByteToWideChar(CP_ACP, 0, text, -1, wide.data(), length);
        int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
        std::string utf8(size, 0);
        if (!WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, utf8.data(), size, nullptr, nullptr))
            return "Windows error " + std::to_string(system->code().value());
        utf8.pop_back();
        return utf8;
    }
#endif
    return error.what();
}
} // namespace arc
