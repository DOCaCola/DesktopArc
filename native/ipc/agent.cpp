// SPDX-License-Identifier: MPL-2.0
#include "agent.hpp"
#include "framing.hpp"
#include <algorithm>
#include <bcrypt.h>
#include "win_pipe.hpp"
#include <cwchar>
#include <iterator>
#include <mutex>
#include <system_error>
#include <type_traits>

namespace arc::ipc {
namespace {
using namespace win;
constexpr size_t mapping_size = sizeof(Header) + default_capacity;
AgentNames unique_names() {
    uint64_t random;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&random), sizeof random,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("agent name generation failed");
    wchar_t suffix[32];
    swprintf(suffix, std::size(suffix), L"%lu-%016llx", GetCurrentProcessId(),
             static_cast<unsigned long long>(random));
    return {suffix};
}

struct Unmap {
    void operator()(uint8_t *p) const { UnmapViewOfFile(p); }
};
using View = std::unique_ptr<uint8_t, Unmap>;
View map(HANDLE mapping) {
    auto data = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, mapping_size);
    if (!data)
        fail("map media ring");
    return View(static_cast<uint8_t *>(data));
}
} // namespace

uint64_t now_micros() {
    static const uint64_t frequency = [] {
        LARGE_INTEGER value;
        check(QueryPerformanceFrequency(&value), "performance counter frequency");
        return uint64_t(value.QuadPart);
    }();
    LARGE_INTEGER value;
    check(QueryPerformanceCounter(&value), "performance counter");
    auto ticks = uint64_t(value.QuadPart);
    return ticks / frequency * 1'000'000 + ticks % frequency * 1'000'000 / frequency;
}

std::wstring AgentNames::commands() const {
    return L"\\\\.\\pipe\\DesktopArc-" + suffix + L"-commands";
}
std::wstring AgentNames::events() const {
    return L"\\\\.\\pipe\\DesktopArc-" + suffix + L"-events";
}
std::wstring AgentNames::ring() const {
    return L"Global\\DesktopArc-" + suffix + L"-ring";
}
std::wstring AgentNames::signal() const {
    return ring() + L"-event";
}

struct AgentLink::State {
    bool producer;
    Pipe tx, rx;
    Handle mapping, signal;
    View view;
    Ring ring;
    std::mutex writer;

    State(const AgentNames &names, SystemOnly &security)
        : producer(false), tx(names.commands(), true, &security.attributes),
          rx(names.events(), false, &security.attributes),
          mapping(created(CreateFileMappingW(INVALID_HANDLE_VALUE, &security.attributes, PAGE_READWRITE, 0,
                                             mapping_size, names.ring().c_str()),
                          "create media ring")),
          signal(created(CreateEventW(&security.attributes, FALSE, FALSE, names.signal().c_str()),
                         "create media event")),
          view(map(mapping.get())), ring(Ring::initialize({view.get(), mapping_size})) {}

    State(const AgentNames &names, DWORD pid)
        : producer(true), tx(names.events(), true, pid), rx(names.commands(), false, pid),
          mapping(own(OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, names.ring().c_str()), "open media ring")),
          signal(own(OpenEventW(EVENT_MODIFY_STATE, FALSE, names.signal().c_str()), "open media event")),
          view(map(mapping.get())), ring(Ring::attach({view.get(), mapping_size})) {}
};

AgentListener::AgentListener() : names_(unique_names()) {
    SystemOnly security;
    state = std::make_unique<AgentLink::State>(names_, security);
}
AgentListener::~AgentListener() = default;
AgentLink AgentListener::accept(HANDLE process, Deadline deadline) && {
    auto connected = std::move(state);
    DWORD pid = GetProcessId(process);
    if (!pid)
        fail("identify console agent process");
    connected->tx.accept(process, pid, deadline);
    connected->rx.accept(process, pid, deadline);
    return AgentLink(std::move(connected));
}
AgentLink::AgentLink(std::unique_ptr<State> value) : state(std::move(value)) {
}
AgentLink::~AgentLink() = default;
AgentLink::AgentLink(AgentLink &&) noexcept = default;
AgentLink AgentLink::connect(const AgentNames &names, DWORD service_pid) {
    return AgentLink(std::make_unique<State>(names, service_pid));
}
void AgentLink::send(std::string_view framed, Deadline deadline) {
    if (framed.size() != frame_size(framed) + 4)
        throw std::invalid_argument("invalid outgoing agent frame");
    try {
        state->tx.transfer(std::span<const char>(framed), deadline);
    } catch (...) {
        state->tx.close();
        throw;
    }
}
std::string AgentLink::receive(Deadline deadline, HANDLE cancelled) {
    try {
        std::string result(4, '\0');
        state->rx.transfer(std::span<char>(result), deadline, cancelled);
        result.resize(4 + frame_size(result));
        state->rx.transfer(std::span<char>(result).subspan(4), deadline, cancelled);
        return result;
    } catch (...) {
        state->rx.close();
        throw;
    }
}
bool AgentLink::wait_media(Deadline deadline) {
    if (state->producer)
        throw std::logic_error("only the service can wait for media");
    auto status = WaitForSingleObject(state->signal.get(), remaining(deadline));
    if (status == WAIT_FAILED)
        fail("wait for media");
    return status == WAIT_OBJECT_0;
}
std::optional<Frame> AgentLink::pop() {
    if (state->producer)
        throw std::logic_error("only the service can consume media");
    return state->ring.pop();
}
void AgentLink::forward_media(HANDLE process, std::stop_token stop, host::AgentMedia &media) {
    if (state->producer)
        throw std::logic_error("only the service can forward media");
    try {
        HANDLE handles[] = {process, state->signal.get()};
        std::stop_callback cancel(stop, [signal = state->signal.get()] { SetEvent(signal); });
        while (!stop.stop_requested()) {
            auto status = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (status == WAIT_FAILED)
                fail("wait for console agent media");
            if (status == WAIT_OBJECT_0)
                break;
            while (!stop.stop_requested()) {
                auto record = pop();
                if (!record)
                    break;
                media.publish(std::move(*record));
            }
        }
    } catch (...) {
        media.detach();
        throw;
    }
    media.detach();
}
WriteResult AgentLink::push(const Frame &frame) {
    if (!state->producer)
        throw std::logic_error("only the agent can publish media");
    std::lock_guard lock(state->writer);
    auto result = state->ring.push(frame);
    if (result == WriteResult::Written)
        check(SetEvent(state->signal.get()), "publish agent media");
    return result;
}
} // namespace arc::ipc
