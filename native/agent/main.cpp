// SPDX-License-Identifier: MPL-2.0
#include "events.hpp"
#include "applications.hpp"
#include "console_audio.hpp"
#include "console_input.hpp"
#include "display_stream.hpp"
#include "duplication.hpp"
#include "encoders.hpp"
#include "hints.hpp"
#include "priority.hpp"
#include "configuration.hpp"
#include "restore_keys.hpp"
#include "inventory_refresh.hpp"
#include "clipboard_window.hpp"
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

pb::AgentReady identity() {
    pb::AgentReady ready;
    DWORD session;
    ipc::win::check(ProcessIdToSessionId(GetCurrentProcessId(), &session), "identify console session");
    ready.set_session_id(session);
    ready.set_process_id(GetCurrentProcessId());
    return ready;
}
pb::AgentReady inventory(std::vector<pb::HostMonitor> screens, const encode::Catalog &catalog) {
    auto ready = identity();
    if (!screens.empty()) {
        auto primary = std::ranges::find_if(screens, &pb::HostMonitor::primary);
        const auto &name = (primary == screens.end() ? screens.front() : *primary).device_name();
        auto adapter = capture::adapter_of(std::wstring(name.begin(), name.end()));
        for (auto &candidate : catalog.find(adapter))
            *ready.add_encoders() = std::move(candidate.capability);
    }
    for (auto &monitor : screens)
        *ready.add_monitors() = std::move(monitor);
    return ready;
}

class Console {
    const encode::Catalog catalog;
    std::wstring instance;
    display::TargetOrder targets;
    Events events;
    std::unique_ptr<ClipboardWindow> clipboard;
    ConsoleInput input{open_input, ipc::now_micros, report};
    ConsoleAudio audio;
    std::atomic<bool> suppressed = false;
    InventoryRefresh refresh;
    StreamSink sink;
    std::map<uint32_t, std::unique_ptr<DisplayStream>> streams;

    RestoreKeys shortcut;
    std::atomic<bool> watch_shortcut = false;
    std::mutex snapshots, layout_mutex;
    std::map<uint8_t, std::string> input_targets;

    static Area bounds(const pb::HostMonitor &monitor) {
        return {monitor.x(), monitor.y(), monitor.x() + int(monitor.width_px()),
                monitor.y() + int(monitor.height_px())};
    }
    void monitors_changed() {
        std::lock_guard sequence(snapshots);
        std::string app;
        log::attempt([&] { app = apps::full_screen(); });
        publish_inventory(std::move(app));
    }
    void publish_inventory(std::string app = {}) {
        pb::AgentEvent event;
        // An initially headless agent has no adapter to probe until a
        // monitor arrives. Refresh capabilities with the monitor list.
        std::vector<pb::HostMonitor> monitors;
        {
            std::lock_guard lock(layout_mutex);
            monitors = display::monitors(instance);
            std::map<uint8_t, Area> areas;
            for (const auto &[id, name] : input_targets) {
                auto screen = std::ranges::find(monitors, name, &pb::HostMonitor::device_name);
                if (screen != monitors.end())
                    areas[id] = bounds(*screen);
            }
            input.set_displays(std::move(areas));
        }
        // Probing a newly active adapter can take longer than a frame.
        // Never block the input and command thread on this lookup.
        *event.mutable_ready() = inventory(std::move(monitors), catalog);
        event.mutable_ready()->set_full_screen_app(std::move(app));
        events.publish(std::move(event));
    }
    void watch(std::stop_token stop, bool changed) try {
        DesktopWatch watch([this](auto event) { events.publish(std::move(event)); });
        // A hidden top-level window receives broadcast display notifications.
        HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
        ipc::win::check(window != nullptr, "create display notification window");
        bool registered = false;
        if (changed)
            refresh.request();
        while (!stop.stop_requested()) {
            if (!registered && watch_shortcut) {
                RAWINPUTDEVICE keyboard{1, 6, RIDEV_INPUTSINK, window};
                ipc::win::check(RegisterRawInputDevices(&keyboard, 1, sizeof keyboard), "watch local restore shortcut");
                registered = true;
            }
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_DISPLAYCHANGE)
                    refresh.request();
                if (message.message == WM_INPUT && shortcut.pressed(reinterpret_cast<HRAWINPUT>(message.lParam))) {
                    pb::AgentEvent event;
                    event.set_local_restore_requested(true);
                    events.publish(std::move(event));
                }
                DispatchMessageW(&message);
            }
            // Windows can announce the mode before DXGI exposes its output.
            // Only a complete snapshot, including a real empty catalog, clears the change.
            log::attempt([&] { refresh.poll(Clock::now(), [&] { monitors_changed(); }); });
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
    void failed(uint64_t stream, uint32_t display, const std::exception &error) {
        pb::AgentEvent failure;
        auto reason = failure.mutable_error();
        reason->set_stream_id(stream);
        reason->set_display(display);
        reason->set_code(stream ? pb::ERROR_CODE_DISPLAY_UNAVAILABLE : pb::ERROR_CODE_INVALID_MESSAGE);
        reason->set_message(arc::diagnostic(error));
        events.publish(std::move(failure));
    }
    void start(const pb::StartStream &request) {
        if (!request.stream_id() || !request.has_encoder() || !request.targets_size() || request.targets_size() > max_displays)
            throw std::invalid_argument("invalid display stream request");
        stop_streams();
        std::lock_guard lock(layout_mutex);
        const auto monitors = display::monitors(instance);
        std::map<uint8_t, Area> areas;
        for (const auto &target : request.targets()) try {
            auto monitor = std::ranges::find(monitors, target.device_name(), &pb::HostMonitor::device_name);
            if (monitor == monitors.end())
                throw std::runtime_error("requested monitor is unavailable");
            if (target.display() >= max_displays || streams.contains(target.display()))
                throw std::invalid_argument("invalid display number");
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
            streams.emplace(target.display(), std::make_unique<DisplayStream>(
                request.stream_id(), target, request.encoder(),
                [this] { return open_screens(catalog); }, std::move(output)));
            areas[uint8_t(target.display())] = bounds(*monitor);
            input_targets.emplace(uint8_t(target.display()), target.device_name());
        } catch (const std::exception &error) {
            failed(request.stream_id(), target.display(), error);
        }
        input.set_displays(std::move(areas));
    }
    static std::filesystem::path utf8_path(const std::string &name) {
        std::u8string text(name.begin(), name.end());
        return std::filesystem::path(text);
    }
    void topology(const pb::AgentCommand &command) {
        pb::AgentEvent event;
        std::lock_guard sequence(snapshots);
        try {
            if (command.has_apply_topology())
                instance = utf8_path(command.apply_topology().vdd_instance_id()).native();
            display::WindowsDisplays os(instance);
            if (command.has_restore_topology()) {
                display::restore(os, utf8_path(command.restore_topology()));
                event.set_topology_restored(true);
            } else if (command.has_save_topology()) {
                display::save(os, utf8_path(command.save_topology()));
                event.set_topology_saved(true);
            } else {
                const bool apply = command.has_apply_topology();
                const auto &specs = apply ? command.apply_topology().virtual_displays()
                                          : command.resize_virtual_displays().virtual_displays();
                if (instance.empty() || specs.empty() || specs.size() > max_displays)
                    throw std::invalid_argument("invalid virtual desktop");
                if (apply) {
                    const auto until = Clock::now() + 5s;
                    while ((targets = display::activate(os, unsigned(specs.size()))).empty()) {
                        if (Clock::now() >= until)
                            throw std::runtime_error("virtual displays did not appear");
                        std::this_thread::sleep_for(100ms);
                    }
                } else if (targets.empty() && specs.size() == 1) {
                    // After an agent restart live fit is only legal for a single output.
                    display::monitors(instance, &targets);
                }
                try {
                    if (!display::resize(os, specs, targets))
                        log::write(log::Level::Warning, "Windows declined virtual display scaling");
                } catch (const std::exception &) {
                    if (apply)
                        throw;
                    // A running resize can be refused. Report the actual mode.
                    report(std::current_exception());
                }
                display::TargetOrder actual;
                auto screens = display::monitors(instance, &actual);
                *event.mutable_topology_applied() = display::applied(screens, actual, targets);
                // The first active display on a headless PC also supplies
                // the adapter on which we can discover available encoders.
                publish_inventory();
            }
        } catch (const std::exception &error) {
            event.mutable_error()->set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
            event.mutable_error()->set_message(arc::diagnostic(error));
        }
        events.publish(std::move(event));
    }
    void dispatch(const pb::AgentCommand &command) {
        using Command = pb::AgentCommand;
        if (input.dispatch(command) || audio.dispatch(command))
            return;
        switch (command.body_case()) {
        case Command::kClipboardFileList:
        case Command::kClipboardSettings:
        case Command::kClipboard:
            if (!clipboard)
                clipboard = std::make_unique<ClipboardWindow>([this](auto event) { events.publish(std::move(event)); });
            clipboard->post(command);
            break;
        case Command::kLocalRestoreShortcut:
            shortcut.configure(command.local_restore_shortcut());
            watch_shortcut = true;
            break;
        case Command::kSaveTopology:
        case Command::kApplyTopology:
        case Command::kResizeVirtualDisplays:
        case Command::kRestoreTopology:
            topology(command);
            break;
        case Command::kListMonitors:
            refresh.request();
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
        bool pending = true;
        *event.mutable_ready() = identity();
        log::attempt([&] {
            *event.mutable_ready() = inventory(display::monitors(instance), catalog);
            pending = false;
        });
        events.publish(std::move(event));
        std::jthread devices([this](std::stop_token stop) { audio.run(stop); });
        std::jthread desktop([this, pending](std::stop_token stop) { watch(stop, pending); });
        for (;;) {
            auto command = events.receive();
            if (command.has_shutdown())
                return;
            try {
                dispatch(command);
            } catch (const std::exception &error) {
                if (command.has_start_stream()) {
                    for (const auto &target : command.start_stream().targets())
                        failed(command.start_stream().stream_id(), target.display(), error);
                } else {
                    failed(0, 0, error);
                }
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
