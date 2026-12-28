// SPDX-License-Identifier: MPL-2.0
#include "events.hpp"
#include "console_audio.hpp"
#include "console_input.hpp"
#include "display_stream.hpp"
#include "duplication.hpp"
#include "encoders.hpp"
#include "hints.hpp"
#include "priority.hpp"
#include "topology.hpp"
#include "wasapi.hpp"
#include <atomic>
#include <iostream>
#include <map>
#include <mutex>

namespace arc::agent {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;
using namespace console;

void report(std::exception_ptr error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception &failure) {
        log::write(log::Level::Warning, arc::diagnostic(failure));
    }
}

pb::AgentReady inventory(std::wstring_view instance, const encode::Catalog &catalog) {
    pb::AgentReady ready;
    DWORD session;
    ipc::win::check(ProcessIdToSessionId(GetCurrentProcessId(), &session), "identify console session");
    ready.set_session_id(session);
    ready.set_process_id(GetCurrentProcessId());
    auto screens = display::monitors(instance);
    if (!screens.empty()) {
        auto primary = std::ranges::find_if(screens, &pb::HostMonitor::primary);
        const auto &name = (primary == screens.end() ? screens.front() : *primary).device_name();
        log::attempt([&] {
            auto adapter = capture::adapter_of(std::wstring(name.begin(), name.end()));
            for (auto &candidate : catalog.find(adapter))
                *ready.add_encoders() = std::move(candidate.capability);
        });
    }
    for (auto &monitor : screens)
        *ready.add_monitors() = std::move(monitor);
    return ready;
}

class Console {
    const encode::Catalog catalog;
    const std::wstring instance;
    Events events;
    ConsoleInput input{open_input, ipc::now_micros, report};
    ConsoleAudio audio;
    std::atomic<bool> suppressed = false;
    StreamSink sink;
    std::map<uint32_t, std::unique_ptr<DisplayStream>> streams;

    std::mutex layout_mutex;
    std::map<uint8_t, std::string> input_targets;

    static Area bounds(const pb::HostMonitor &monitor) {
        return {monitor.x(), monitor.y(), monitor.x() + int(monitor.width_px()),
                monitor.y() + int(monitor.height_px())};
    }
    void monitors_changed() {
        pb::AgentEvent event;
        // An initially headless agent has no adapter to probe until a
        // monitor arrives. Refresh capabilities with the monitor list.
        *event.mutable_ready() = inventory(instance, catalog);
        {
            std::lock_guard lock(layout_mutex);
            std::map<uint8_t, Area> areas;
            const auto &monitors = event.ready().monitors();
            for (const auto &[id, name] : input_targets) {
                auto screen = std::ranges::find(monitors, name, &pb::HostMonitor::device_name);
                if (screen != monitors.end())
                    areas[id] = bounds(*screen);
            }
            input.set_displays(std::move(areas));
        }
        events.publish(std::move(event));
    }
    void watch(std::stop_token stop) try {
        DesktopWatch watch([this](auto event) { events.publish(std::move(event)); });
        // A hidden top-level window receives broadcast display notifications.
        HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
        ipc::win::check(window != nullptr, "create display notification window");
        while (!stop.stop_requested()) {
            MSG message;
            bool changed = false;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_DISPLAYCHANGE)
                    changed = true;
                DispatchMessageW(&message);
            }
            if (changed)
                log::attempt([&] { monitors_changed(); });
            const auto state = desktop_state();
            if (state.cursor)
                suppressed = state.cursor->suppressed;
            watch.update(state, {input.last_pointer_input(), input.last_key_input()}, ipc::now_micros());
            MsgWaitForMultipleObjectsEx(0, nullptr, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        DestroyWindow(window);
    } catch (...) {
        report(std::current_exception());
        events.abort();
    }
    void stop_streams() {
        streams.clear();
        std::lock_guard lock(layout_mutex);
        input_targets.clear();
        input.set_displays({});
    }
    void start(const pb::StartStream &request) {
        if (!request.stream_id() || !request.has_encoder() || !request.targets_size() || request.targets_size() > max_displays)
            throw std::invalid_argument("invalid display stream request");
        auto monitors = display::monitors(instance);
        std::map<uint8_t, Area> areas;
        std::vector<const pb::HostMonitor *> selected;
        for (const auto &target : request.targets()) {
            auto monitor = std::ranges::find(monitors, target.device_name(), &pb::HostMonitor::device_name);
            if (monitor == monitors.end())
                throw std::runtime_error("requested monitor is unavailable");
            if (target.display() >= max_displays || areas.contains(uint8_t(target.display())))
                throw std::invalid_argument("invalid display number");
            areas[uint8_t(target.display())] = bounds(*monitor);
            selected.push_back(&*monitor);
        }
        stop_streams();
        std::map<uint32_t, std::unique_ptr<DisplayStream>> next;
        for (int i = 0; i < request.targets_size(); ++i) {
            const auto &target = request.targets(i);
            auto output = sink;
            output.video = [write = sink.video, id = request.stream_id(), first = true](const auto &frame) mutable {
                const auto result = write(frame);
                if (first && result == ipc::WriteResult::Written) {
                    first = false;
                    log::write(log::Level::Info, "first picture stream " + std::to_string(id) +
                               (frame.keyframe ? " keyframe" : " delta"));
                }
                return result;
            };
            next.emplace(target.display(), std::make_unique<DisplayStream>(
                request.stream_id(), target, request.encoder(), selected[i]->refresh_mhz(), selected[i]->scale_percent(),
                [this] { return open_screens(catalog); }, std::move(output)));
        }
        {
            std::lock_guard lock(layout_mutex);
            for (const auto &target : request.targets())
                input_targets.emplace(uint8_t(target.display()), target.device_name());
            input.set_displays(std::move(areas));
        }
        streams = std::move(next);
    }
    void dispatch(const pb::AgentCommand &command) {
        using Command = pb::AgentCommand;
        if (input.dispatch(command) || audio.dispatch(command))
            return;
        switch (command.body_case()) {
        case Command::kListMonitors:
            monitors_changed();
            break;
        case Command::kStartStream:
            start(command.start_stream());
            break;
        case Command::kStopStream:
            stop_streams();
            break;
        case Command::kSetBitrate: {
            const auto &rate = command.set_bitrate();
            if (auto it = streams.find(rate.display()); it != streams.end())
                it->second->set_bitrate(rate.bitrate_kbps());
            break;
        }
        case Command::kRequestKeyframe:
            if (auto it = streams.find(command.request_keyframe().display()); it != streams.end())
                it->second->request_keyframe();
            break;
        case Command::kPauseCapture:
            if (auto it = streams.find(command.pause_capture().display()); it != streams.end())
                it->second->pause(command.pause_capture().paused());
            break;
        case Command::kFrameRateLimit:
            for (auto &[id, stream] : streams)
                stream->set_frame_rate_limit(command.frame_rate_limit());
            break;
        case Command::kQualityPreference:
            for (auto &[id, stream] : streams)
                stream->set_quality(command.quality_preference());
            break;
        case Command::kLockWorkstation:
            ipc::win::check(LockWorkStation(), "lock workstation");
            break;
        default:
            throw std::invalid_argument("unsupported console command");
        }
    }

  public:
    Console(ipc::AgentLink &link, std::filesystem::path codec, std::wstring adapter,
            std::optional<std::string> microphone)
        : catalog(std::move(codec)), instance(std::move(adapter)), events(link),
          audio(link, std::move(microphone), [this](auto event) { events.publish(std::move(event)); }, report),
          sink{[this](auto event) { events.publish(std::move(event)); },
               [&link](const auto &picture) { return link.push(picture); },
               [this] { return PointerInput{input.last_pointer_sequence(), suppressed.load()}; },
               ipc::now_micros} {}
    void run() {
        pb::AgentEvent event;
        *event.mutable_ready() = inventory(instance, catalog);
        events.publish(std::move(event));
        std::jthread devices([this](std::stop_token stop) { audio.run(stop); });
        std::jthread desktop([this](std::stop_token stop) { watch(stop); });
        for (;;) {
            auto command = events.receive();
            if (command.has_shutdown())
                return;
            try {
                dispatch(command);
            } catch (const std::exception &error) {
                pb::AgentEvent failure;
                failure.mutable_error()->set_code(command.has_start_stream() ? pb::ERROR_CODE_DISPLAY_UNAVAILABLE
                                                                            : pb::ERROR_CODE_INVALID_MESSAGE);
                if (command.has_start_stream())
                    failure.mutable_error()->set_stream_id(command.start_stream().stream_id());
                failure.mutable_error()->set_message(arc::diagnostic(error));
                events.publish(std::move(failure));
            }
        }
    }
};
} // namespace arc::agent

int wmain(int argc, wchar_t **argv) try {
    using namespace arc;
    if (argc != 7)
        throw std::invalid_argument("expected pipe suffix, service PID, log directory, codec, adapter and microphone");
    log::Writer output(argv[3], "arc-agent.log");
    try {
        ipc::win::check(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2),
                        "set console DPI awareness");
        auto link = ipc::AgentLink::connect({argv[1]}, std::stoul(argv[2]));
        console::wasapi::Apartment apartment;
        log::attempt(console::raise_process);
        log::attempt(console::keep_timer_resolution);
        log::attempt([] { console::raise_gpu_process(console::choose_gpu_class()); });
        std::optional<std::string> microphone;
        if (*argv[6]) {
            auto id = std::filesystem::path(argv[6]).u8string();
            microphone.emplace(id.begin(), id.end());
        }
        agent::Console(link, argv[4], argv[5], std::move(microphone)).run();
    } catch (const std::exception &error) {
        log::write(log::Level::Error, arc::diagnostic(error));
        return 1;
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return 1;
}
