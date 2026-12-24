// SPDX-License-Identifier: MPL-2.0
#include "worker.hpp"
#include <algorithm>
#include <cerrno>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace arc::host {
namespace {
namespace fs = std::filesystem;
constexpr size_t tail_limit = 64 * 1024;
[[noreturn]] void unavailable() {
    throw std::system_error(std::make_error_code(std::errc::io_error));
}

// The service supplies the directory. Only the plain and daily log names
// belong here, even if a different file sorts later in the same directory.
bool daily(std::string_view suffix) {
    if (suffix.empty())
        return true;
    if (suffix.size() != 11 || suffix.front() != '.' || suffix[5] != '-' || suffix[8] != '-')
        return false;
    for (unsigned i = 1; i < suffix.size(); ++i)
        if (i != 5 && i != 8 && (suffix[i] < '0' || suffix[i] > '9'))
            return false;
    return true;
}

struct LogFile {
#ifdef _WIN32
    HANDLE file;
    explicit LogFile(const fs::path &path)
        : file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {
        if (file == INVALID_HANDLE_VALUE)
            unavailable();
    }
    ~LogFile() { CloseHandle(file); }
    uint64_t size() const {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file, &info) ||
            info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ||
            info.nNumberOfLinks != 1)
            unavailable();
        return uint64_t(info.nFileSizeHigh) << 32 | info.nFileSizeLow;
    }
    void read(uint64_t start, std::string &text) const {
        LARGE_INTEGER offset{};
        offset.QuadPart = static_cast<LONGLONG>(start);
        DWORD received = 0;
        if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN) ||
            !ReadFile(file, text.data(), DWORD(text.size()), &received, nullptr) || received != text.size())
            unavailable();
    }
#else
    int file;
    explicit LogFile(const fs::path &path)
        : file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)) {
        if (file < 0)
            unavailable();
    }
    ~LogFile() { close(file); }
    uint64_t size() const {
        struct stat info{};
        if (fstat(file, &info) || !S_ISREG(info.st_mode) || info.st_nlink != 1)
            unavailable();
        return uint64_t(info.st_size);
    }
    void read(uint64_t start, std::string &text) const {
        size_t pos = 0;
        while (pos < text.size()) {
            auto count = pread(file, text.data() + pos, text.size() - pos, off_t(start + pos));
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                unavailable();
            pos += size_t(count);
        }
    }
#endif
    LogFile(const LogFile &) = delete;
    LogFile &operator=(const LogFile &) = delete;
};

pb::HostLogTail tail(const fs::path &directory, std::string_view prefix) {
    std::string newest;
    for (const auto &entry : fs::directory_iterator(directory)) {
        auto filename = entry.path().filename().u8string();
        std::string_view name(reinterpret_cast<const char *>(filename.data()), filename.size());
        if (name.starts_with(prefix) && daily(name.substr(prefix.size())) && name > newest)
            newest = name;
    }
    if (newest.empty())
        unavailable();
    LogFile file(directory / newest);
    auto size = file.size();
    auto length = size_t(std::min<uint64_t>(tail_limit, size));
    std::string text(length, '\0');
    // Keep the original extent even when another line arrives during the read.
    file.read(size - length, text);
    if (size > length) {
        auto newline = text.find('\n');
        text.erase(0, newline == text.npos ? text.size() : newline + 1);
    }
    pb::HostLogTail result;
    result.set_name(newest);
    result.set_size(size);
    result.set_text(std::move(text));
    return result;
}
} // namespace

void Worker::logs(ConnectionId id, LogsRead request, ipc::Controls &reply) {
    events.action(id, std::move(request));
    for (auto prefix : {"arc-host.log", "arc-agent.log"}) {
        pb::ControlMessage message;
        try {
            *message.mutable_host_log() = tail(events.log_directory, prefix);
        } catch (const std::system_error &) {
            auto error = message.mutable_error();
            error->set_code(pb::ERROR_CODE_UNSPECIFIED);
            error->set_message(std::string("The ") + prefix + " file could not be read");
        }
        reply.add_messages(message.SerializeAsString());
    }
}
} // namespace arc::host
