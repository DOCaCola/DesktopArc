// SPDX-License-Identifier: MPL-2.0
// Driver wire layouts follow vigem-client 0.1.4. See LICENSE-vigem-client.txt.
#include "gamepad_host.hpp"
#include "log.hpp"
#include "win_pipe.hpp"
#include <cfgmgr32.h>
#include <atomic>
#include <cwchar>
#include <thread>
#include <utility>

namespace arc::host {
namespace {
using arc::ipc::win::fail;
using arc::ipc::win::Handle;
using arc::ipc::win::own;
constexpr DWORD plug = 0x2aa004, unplug = 0x2aa008, version = 0x2aa00c, ready = 0x2aa010, notify = 0x2ae804,
                report = 0x2aa808;
struct Request {
    uint32_t size, value;
};
struct Plugin {
    uint32_t size, serial, type;
    uint16_t vendor, product;
};
struct Update {
    uint32_t size, serial;
    XboxReport state;
};
struct Notification {
    uint32_t size, serial;
    uint8_t large, small, led, padding;
};
static_assert(sizeof(Request) == 8 && sizeof(Plugin) == 16 && sizeof(Update) == 20 &&
              sizeof(Notification) == 12 && sizeof(XboxReport) == 12);

Handle event() {
    return own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "create controller event");
}
// Never release the buffer or OVERLAPPED while a driver still owns the request.
// Each direction has its own event, so reports can run during a pending notification.
template <class Payload>
DWORD transfer(HANDLE device, HANDLE done, DWORD code, Payload &packet, DWORD timeout,
               HANDLE stop = nullptr) {
    OVERLAPPED io{};
    io.hEvent = done;
    DWORD bytes = 0;
    ResetEvent(done);
    bool read = code == notify;
    if (DeviceIoControl(device, code, &packet, sizeof packet, read ? &packet : nullptr,
                        read ? sizeof packet : 0, &bytes, &io))
        return ERROR_SUCCESS;
    DWORD error = GetLastError();
    if (error != ERROR_IO_PENDING)
        return error;
    HANDLE events[]{done, stop};
    DWORD status = WaitForMultipleObjects(stop ? 2 : 1, events, FALSE, timeout);
    if (status == WAIT_OBJECT_0)
        return GetOverlappedResult(device, &io, &bytes, FALSE) ? ERROR_SUCCESS : GetLastError();
    error = status == WAIT_FAILED    ? GetLastError()
            : status == WAIT_TIMEOUT ? ERROR_TIMEOUT
                                     : ERROR_OPERATION_ABORTED;
    CancelIoEx(device, &io);
    if (GetOverlappedResult(device, &io, &bytes, TRUE))
        return ERROR_SUCCESS;
    return error;
}
struct Bus {
    Handle file, done = event();
    explicit Bus(const wchar_t *path)
        : file(own(CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING |
                                   FILE_FLAG_WRITE_THROUGH,
                               nullptr),
                   "open controller bus")) {
        Request check{sizeof(Request), 1};
        if (DWORD error = transfer(file.get(), done.get(), version, check, 1000))
            fail("check controller bus version", error);
    }
};
struct Target : Bus {
    uint32_t serial;
    explicit Target(const wchar_t *path) : Bus(path) {
        Plugin request{sizeof(Plugin), 1, 0, 0x045e, 0x028e};
        // The bus reports occupied serials as ERROR_INVALID_PARAMETER.
        // Bound the entire search, including unexpected repeated rejections.
        auto deadline = Clock::now() + std::chrono::seconds(1);
        for (; request.serial < UINT16_MAX; ++request.serial) {
            DWORD timeout = arc::ipc::win::remaining(deadline);
            if (!timeout)
                fail("find free controller slot", ERROR_TIMEOUT);
            DWORD error = transfer(file.get(), done.get(), plug, request, timeout);
            if (!error) {
                serial = request.serial;
                return;
            }
            if (error != ERROR_INVALID_PARAMETER)
                fail("attach controller", error);
        }
        fail("no free controller slot", ERROR_BUSY);
    }
    ~Target() {
        Request request{sizeof(Request), serial};
        // Closing this per-target file also releases its driver session.
        if (DWORD error = transfer(file.get(), done.get(), unplug, request, 1000))
            log::write(log::Level::Warning, "controller unplug failed with Windows error " + std::to_string(error));
    }
};
class WiredPad final : public VirtualGamepad {
    Target target;
    Handle stop = event(), received = event();
    std::atomic<DWORD> failure{ERROR_SUCCESS};
    std::thread listener;
    void listen(const Motors &motors) {
        while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
            Notification packet{sizeof(Notification), target.serial, 0, 0, 0, 0};
            DWORD error = transfer(target.file.get(), received.get(), notify, packet, INFINITE, stop.get());
            if (error) {
                failure.store(error);
                motors(0, 0);
                return;
            }
            motors(packet.large, packet.small);
        }
    }

  public:
    WiredPad(const wchar_t *path, Motors motors) : target(path) {
        Request request{sizeof(Request), target.serial};
        if (DWORD error = transfer(target.file.get(), target.done.get(), ready, request, 2000))
            fail("wait for controller", error);
        listener = std::thread([this, motors = std::move(motors)] { listen(motors); });
    }
    ~WiredPad() override {
        SetEvent(stop.get());
        listener.join();
    }
    void submit(const XboxReport &state) override {
        if (DWORD error = failure.load())
            fail("read controller motors", error);
        Update packet{sizeof(Update), target.serial, state};
        if (DWORD error = transfer(target.file.get(), target.done.get(), report, packet, 1000))
            fail("send controller input", error);
    }
};
} // namespace

GamepadFactory windows_gamepads() try {
    GUID bus{0x96e42b22, 0xf5e9, 0x42f8, {0xb0, 0x43, 0xed, 0x0f, 0x93, 0x2f, 0x01, 0x4f}};
    constexpr ULONG present = CM_GET_DEVICE_INTERFACE_LIST_PRESENT;
    std::vector<wchar_t> paths;
    for (;;) {
        ULONG size;
        auto result = CM_Get_Device_Interface_List_SizeW(&size, &bus, nullptr, present);
        if (result != CR_SUCCESS)
            fail("size controller device list", CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE));
        paths.resize(size);
        result = CM_Get_Device_Interface_ListW(&bus, nullptr, paths.data(), size, present);
        if (result == CR_BUFFER_SMALL)
            continue;
        if (result != CR_SUCCESS)
            fail("enumerate controller devices", CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE));
        break;
    }
    for (auto path = paths.data(); *path; path += std::wcslen(path) + 1) {
        try {
            Bus probe(path);
            return [name = std::wstring(path)](Motors motors) {
                return std::make_unique<WiredPad>(name.c_str(), std::move(motors));
            };
        } catch (const std::system_error &error) {
            log::write(log::Level::Warning, "controller bus probe failed: " + arc::diagnostic(error));
        }
    }
    log::write(log::Level::Info, "gamepad input unavailable: no compatible ViGEmBus found");
    return {};
} catch (const std::system_error &error) {
    log::write(log::Level::Warning, "controller bus discovery failed: " + arc::diagnostic(error));
    return {};
}
} // namespace arc::host
