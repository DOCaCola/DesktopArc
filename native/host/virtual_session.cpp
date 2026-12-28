// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include "log.hpp"
#include <format>

namespace arc::host {
namespace {
std::string utf8(const std::filesystem::path &path) {
    auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}
void log_modes(const pb::TopologyApplied &result, const pb::VirtualDisplaySpec *before_resize = nullptr) {
    std::string line = "virtual desktop running";
    for (const auto &target : result.targets()) {
        auto monitor = std::ranges::find(result.monitors(), target.device_name(), &pb::HostMonitor::device_name);
        if (monitor == result.monitors().end() || !monitor->is_virtual())
            return;
        if (before_resize && before_resize->width_px() == monitor->width_px() &&
            before_resize->height_px() == monitor->height_px() &&
            display::hz(before_resize->refresh_mhz()) == display::hz(monitor->refresh_mhz()))
            return;
        line += std::format(", display {} {}x{} at {:.3f} Hz", target.display(), monitor->width_px(),
                            monitor->height_px(), monitor->refresh_mhz() / 1000.0);
    }
    log::write(log::Level::Info, line);
}
pb::DisplayRequest primary() {
    pb::DisplayRequest request;
    request.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    return request;
}
ServiceResponse error(std::string reason, pb::ErrorCode code = pb::ERROR_CODE_DISPLAY_UNAVAILABLE) {
    pb::ControlMessage result;
    result.mutable_error()->set_code(code);
    result.mutable_error()->set_message(std::move(reason));
    return {{std::move(result)}, {}};
}
} // namespace

Sessions::Sessions(const HostConfig &config, std::filesystem::path data, Lookup lookup) {
    desktop.journal = data / "display-restore.json";
    desktop.discover = std::move(lookup);
    desktop.enabled = config.virtual_displays;
    discover();
    desktop.keep_allowed = config.keep_virtual_displays;
    desktop.shortcut = config.restore_shortcut;
}
Sessions::~Sessions() {
    if (desktop.recovering || (desktop.phase != Phase::Idle && desktop.phase != Phase::Refreshing))
        stop_adapter();
}
std::wstring Sessions::adapter() const {
    std::lock_guard lock(desktop.adapter_mutex);
    return desktop.adapter;
}
void Sessions::discover() {
    // Pin the device for the complete transaction, including recovery.
    if (!desktop.discover || desktop.phase != Phase::Idle)
        return;
    try {
        desktop.device = desktop.discover();
        desktop.lookup_failed = false;
    } catch (const std::exception &failure) {
        log::write(log::Level::Warning, arc::diagnostic(failure));
        desktop.lookup_failed = true;
        desktop.device.reset();
    }
    std::lock_guard lock(desktop.adapter_mutex);
    desktop.adapter = desktop.device ? desktop.device->instance_id() : std::wstring{};
}
bool Sessions::stop_adapter() noexcept {
    desktop.catalog.reset();
    try {
        if (desktop.lookup_failed)
            return false;
        if (desktop.device)
            desktop.device->stop();
        return true;
    } catch (const std::exception &failure) {
        log::write(log::Level::Error, arc::diagnostic(failure));
        return false;
    }
}

void Sessions::topology_attached() {
    if (desktop.journal.empty())
        return;
    if (desktop.enabled) {
        pb::AgentCommand command;
        for (auto key : desktop.shortcut)
            command.mutable_local_restore_shortcut()->add_virtual_keys(key);
        if (!desktop.shortcut.empty())
            send(std::move(command));
    }
    const bool first = !std::exchange(desktop.attached, true);
    if (desktop.phase == Phase::Running || desktop.phase == Phase::Refreshing) {
        topology_updated();
        return;
    }
    if (!first && !desktop.recovering)
        return;
    desktop.recovering = false;
    std::error_code ec;
    if (std::filesystem::exists(desktop.journal, ec)) {
        restore_layout("Windows restored the physical monitors after a console restart.");
    } else {
        if (ec)
            log::write(log::Level::Error, ec.message());
        if (desktop.device)
            log::attempt([&] {
                if (!desktop.device->disabled())
                    stop_adapter();
            });
    }
}
void Sessions::topology_lost() {
    desktop.missing = Time::max();
    // All outstanding replies die with their command queue. A running
    // desktop belongs to the service, independently of the console process.
    if (desktop.phase == Phase::Running || desktop.phase == Phase::Resizing) {
        desktop.resizing.reset();
        desktop.phase = Phase::Running;
        if (std::exchange(desktop.cancel, false))
            desktop.recovering = true;
        else
            return;
    }
    if (desktop.phase == Phase::Idle || desktop.phase == Phase::Refreshing)
        return;
    if (desktop.phase != Phase::Restoring)
        fallback("Returning to the primary monitor.", "The console restarted during a display change.");
    desktop.phase = Phase::Idle;
    desktop.recovering = true;
    desktop.expires = Time::max();
    desktop.cancel = desktop.keep = false;
    desktop.catalog.reset();
}
ServiceResponse Sessions::display_request(ConnectionId id, const pb::DisplayRequest &request) {
    auto &viewer = viewers.at(id);
    auto accept = [&]() -> ServiceResponse {
        if (desktop.stopping)
            return error("The host is stopping.");
        if (request.host_monitor_indexes_size() > max_displays || request.virtual_displays_size() > max_displays)
            return error("Too many displays requested.", pb::ERROR_CODE_INVALID_MESSAGE);
        display::VirtualLayout layout;
        if (request.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS) {
            if (request.virtual_displays_size() || request.fit_running_modes())
                return error("Invalid host display request.", pb::ERROR_CODE_INVALID_MESSAGE);
        } else {
            discover();
            if (!desktop.available())
                return error("Virtual displays are unavailable.");
            if (request.host_monitor_indexes_size() || !pb::VirtualDisplaySizing_IsValid(request.sizing()))
                return error("Invalid virtual display request.", pb::ERROR_CODE_INVALID_MESSAGE);
            std::vector<pb::ClientScreen> screens(viewer.hello.screens().begin(), viewer.hello.screens().end());
            try {
                layout = display::VirtualLayout::plan(request, screens);
            } catch (const std::invalid_argument &reason) {
                return error(reason.what(), pb::ERROR_CODE_INVALID_MESSAGE);
            }
            if (request.fit_running_modes()) {
                if (signed_in.front() != id || !viewer.choice ||
                    viewer.choice->request.mode() != pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY)
                    return watching(viewer) ? resume(id) : ServiceResponse{};
                viewer.pending_fit = std::move(layout);
                return fit_pending();
            }
        }
        viewer.choice = Choice{request, std::move(layout), next_revision++};
        viewer.pending_fit.reset();
        viewer.pending = signed_in.front() == id;
        viewer.notice.clear();
        if (desktop.owner == id)
            desktop.error.clear();
        if (!commands)
            return resume(id);
        return reselect(id);
    };
    auto response = accept();
    if (response.messages.size() == 1 && response.messages.front().has_error()) {
        auto reason = response.messages.front().mutable_error();
        if (reason->code() != pb::ERROR_CODE_AGENT_UNAVAILABLE && reason->displays().empty()) {
            const int count = std::max({1, request.host_monitor_indexes_size(), request.virtual_displays_size()});
            for (int i = 0; i < count; ++i)
                reason->add_displays(i);
            if (streaming == id && !viewer.failed) {
                auto current = status(viewer);
                if (!current.displays().empty())
                    *response.messages.emplace_back().mutable_display_status() = std::move(current);
            }
        }
    }
    return response;
}

ServiceResponse Sessions::select(ConnectionId id) {
    auto &viewer = viewers.at(id);
    const auto &request = viewer.choice->request;
    const bool running = streaming && !viewers.at(*streaming).failed;
    auto capture = [&](bool same) {
        viewer.pending = false;
        ServiceResponse response;
        if (same && running && streaming != id) {
            response = reclaim(id, request);
        } else if (same && running && streaming == id) {
            take_layout(id);
            viewer.active = request;
            for (auto &[slot, screen] : viewer.screens)
                response.input_displays.set(slot);
            response.stream_id = viewer.stream;
            // While an output is missing, its return publishes the status.
            auto layout = status(viewer);
            if (!layout.displays().empty())
                *response.messages.emplace_back().mutable_display_status() = std::move(layout);
            fit_pending();
        } else {
            response = start(id, request);
        }
        if (!response.stream_id) {
            if (desktop.phase == Phase::Running && !running)
                restore_layout("The virtual display could not be streamed.");
            else if (inventory.monitors().empty())
                viewer.pending = true;
        }
        return response;
    };
    if (request.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS) {
        if (desktop.phase == Phase::Running) {
            desktop.owner = id;
            desktop.revision = viewer.choice->revision;
            restore_layout();
            return {};
        }
        bool same = false;
        if (running) {
            auto &lead = viewers.at(*streaming);
            auto &monitors = inventory.monitors();
            size_t count = std::max(1, request.host_monitor_indexes_size());
            same = lead.active.mode() == request.mode() && count == lead.screens.size();
            for (auto &[slot, screen] : lead.screens) {
                auto monitor = std::ranges::find(monitors, screen.device, &pb::HostMonitor::device_name);
                if (monitor == monitors.end() || slot >= count ||
                    (request.host_monitor_indexes_size() ? request.host_monitor_indexes(slot) != monitor->index()
                                                         : !monitor->primary()))
                    same = false;
            }
        }
        return capture(same);
    }

    std::vector<pb::ClientScreen> screens(viewer.hello.screens().begin(), viewer.hello.screens().end());
    const auto &layout = viewer.choice->layout;
    if (desktop.phase == Phase::Running && desktop.owner && !desktop.targets.empty() &&
        std::ranges::equal(layout.displays, desktop.layout.displays, [](auto &a, auto &b) {
            return a.SerializeAsString() == b.SerializeAsString();
        }))
        return capture(true);
    std::error_code ec;
    const bool save_needed = desktop.phase == Phase::Idle && !std::filesystem::exists(desktop.journal, ec);
    if (ec)
        return error("Windows could not check the saved display layout.");
    const bool reuse = desktop.catalog && desktop.catalog->serves(layout);
    if (!reuse)
        desktop.catalog = display::VirtualCatalog::build(layout, screens);
    desktop.owner = id;
    desktop.revision = viewer.choice->revision;
    desktop.targets.clear();
    desktop.missing = desktop.expires = Time::max();
    desktop.confirm_physical = false;
    desktop.error.clear();
    desktop.layout = layout;
    desktop.keep = desktop.keep_allowed && request.keep_after_disconnect();
    viewer.offered = true;
    if (save_needed) {
        desktop.phase = Phase::Saving;
        pb::AgentCommand save;
        save.set_save_topology(utf8(desktop.journal));
        send(std::move(save));
    } else {
        apply_layout(reuse);
    }
    return {};
}
void Sessions::stop_capture() {
    if (!streaming)
        return;
    pb::AgentCommand stop;
    stop.set_stop_stream(true);
    send(std::move(stop));
    auto &carrier = viewers.at(*streaming);
    carrier.failed = true;
    carrier.interrupted = false;
}
void Sessions::apply_layout(bool reuse) {
    desktop.phase = Phase::Applying;
    stop_capture();
    try {
        if (!reuse)
            desktop.device->start(*desktop.catalog);
        pb::AgentCommand command;
        auto change = command.mutable_apply_topology();
        change->set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
        change->set_vdd_instance_id(utf8(adapter()));
        change->set_restore_file(utf8(desktop.journal));
        for (auto &spec : desktop.layout.displays)
            *change->add_virtual_displays() = spec;
        if (send(std::move(command)))
            return;
    } catch (const std::exception &failure) {
        log::write(log::Level::Error, arc::diagnostic(failure));
    }
    desktop.phase = Phase::Running;
    restore_layout("The virtual adapter could not start.");
}

void Sessions::fallback(std::string notice, std::string error) {
    if (!desktop.owner)
        return;
    auto &viewer = viewers.at(*desktop.owner);
    // A reply from a superseded operation must not discard a newer choice.
    if (viewer.pending && viewer.choice->revision != desktop.revision)
        return;
    viewer.choice = Choice{primary(), {}, next_revision++};
    viewer.pending = true;
    viewer.pending_fit.reset();
    viewer.notice = std::move(notice);
    desktop.error = std::move(error);
}

void Sessions::restore_layout(std::string notice) {
    desktop.missing = desktop.expires = Time::max();
    desktop.keep = false;
    desktop.resizing.reset();

    if (desktop.phase == Phase::Restoring || desktop.phase == Phase::Refreshing)
        return;
    if (!notice.empty())
        fallback(std::move(notice));
    if (desktop.busy()) {
        // Commands are ordered. Wait for this reply before admitting a
        // restore reply, including failures without a transaction ID.
        desktop.cancel = true;
        return;
    }
    stop_capture();
    desktop.phase = Phase::Restoring;
    pb::AgentCommand restore;
    restore.set_restore_topology(utf8(desktop.journal));
    if (!send(std::move(restore)))
        restored(false);
}

void Sessions::forget_journal() {
    std::error_code ec;
    std::filesystem::remove(desktop.journal, ec);
    if (ec)
        log::write(log::Level::Error, ec.message());
    desktop.confirm_physical = false;
}

void Sessions::restored(bool success) {
    const bool stopped = stop_adapter();
    desktop.confirm_physical = stopped && !success;
    if (success && stopped) {
        forget_journal();
    } else {
        log::write(log::Level::Warning, "Display recovery unconfirmed. Keeping the restore file.");
        if (desktop.owner)
            viewers.at(*desktop.owner).notice = "Windows could not restore the saved layout. Using the available monitors.";
    }
    desktop.phase = Phase::Idle;
    if (commands && (!desktop.stopping || desktop.confirm_physical)) {
        pb::AgentCommand list;
        list.set_list_monitors(true);
        if (send(std::move(list)))
            desktop.phase = Phase::Refreshing;
    }
}
void Sessions::topology_event(const pb::AgentEvent &event) {
    if (event.has_local_restore_requested()) {
        if (audit)
            audit->restore();
        if (desktop.phase != Phase::Idle)
            restore_layout("The local restore shortcut returned the session to the primary monitor.");
        return;
    }
    if (event.has_error())
        log::write(log::Level::Warning, event.error().message());
    if (desktop.phase == Phase::Restoring) {
        restored(event.topology_restored());
        return;
    }
    const auto previous = desktop.phase;
    if (previous != Phase::Saving && previous != Phase::Applying && previous != Phase::Resizing)
        return;
    const bool cancel = std::exchange(desktop.cancel, false);
    if (previous == Phase::Saving && !event.topology_saved()) {
        desktop.phase = Phase::Idle;
        desktop.catalog.reset();
        desktop.keep = false;
        desktop.expires = Time::max();
        fallback("Returning to the primary monitor.", "Windows could not save the physical desktop.");
        return;
    }
    desktop.phase = Phase::Running;
    if (cancel) {
        restore_layout();
        return;
    }
    if (previous == Phase::Saving)
        return apply_layout(false);
    const auto &result = event.topology_applied();
    if (!event.has_topology_applied() || result.targets_size() != int(desktop.layout.displays.size())) {
        restore_layout("Windows could not apply the virtual desktop. Returning to the primary monitor.");
        return;
    }
    *inventory.mutable_monitors() = result.monitors();
    inventory.clear_full_screen_app();
    if (previous == Phase::Resizing) {
        auto mode = std::exchange(desktop.resizing, {});
        auto &target = result.targets(0);
        if (mode && mode->width_px() == target.width_px() && mode->height_px() == target.height_px()) {
            log_modes(result, &desktop.layout.displays.front());
            desktop.layout.displays = {*mode};
        }
        check_outputs();
        fit_pending();
        return;
    }
    if (desktop.owner) {
        if (inventory.encoders().empty()) {
            fallback("Returning to the primary monitor.", "No encoder is available on the virtual desktop.");
            restore_layout();
            return;
        }
        desktop.targets.clear();
        for (auto &target : result.targets()) {
            auto found = std::ranges::find(inventory.monitors(), target.device_name(), &pb::HostMonitor::device_name);
            if (found == inventory.monitors().end() || !found->is_virtual()) {
                restore_layout("The virtual display disappeared.");
                return;
            }
            desktop.targets.push_back(found->device_name());
        }
        log_modes(result);
    }
}

ServiceResponse Sessions::fit_pending() {
    if (!commands || desktop.phase != Phase::Running || !desktop.owner || desktop.owner != streaming ||
        desktop.missing != Time::max() || !desktop.catalog)
        return {};
    auto &viewer = viewers.at(*streaming);
    if (viewer.pending || !viewer.pending_fit || viewer.failed || viewer.interrupted)
        return {};
    auto current = status(viewer);
    if (current.displays().empty() || size_t(current.displays_size()) != desktop.layout.displays.size())
        return {};
    auto mode = desktop.catalog->fit(*viewer.pending_fit, current);
    viewer.pending_fit.reset();
    if (mode) {
        pb::AgentCommand command;
        *command.mutable_resize_virtual_displays()->add_virtual_displays() = *mode;
        if (send(std::move(command))) {
            desktop.phase = Phase::Resizing;
            desktop.resizing = *mode;
            return {}; // Publish the confirmed mode after the topology reply.
        }
        return error("The console agent is unavailable.", pb::ERROR_CODE_AGENT_UNAVAILABLE);
    }
    pb::ControlMessage reply;
    *reply.mutable_display_status() = std::move(current);
    return {{std::move(reply)}, {}};
}
void Sessions::update_mode(ConnectionId id, pb::StreamedDisplay &track, const std::string &app) {
    const auto &expected = desktop.layout.displays.at(track.display());
    const bool changed = track.width_px() != expected.width_px() ||
                         track.height_px() != expected.height_px() ||
                         display::hz(track.refresh_mhz()) != display::hz(expected.refresh_mhz());
    // Stream starts also reach every viewer. Log transitions only for the owner.
    // A restarted capture can report the mode before inventory identifies the app.
    const bool new_app = changed && !app.empty() && app != track.resolution_app_name();
    if (desktop.owner == id && (changed != track.resolution_set_by_app() || new_app)) {
        auto mode = std::format("virtual display {} {} at {}x{} {:.3f} Hz", track.display(),
                                changed ? "set by app" : "back in host mode", track.width_px(),
                                track.height_px(), track.refresh_mhz() / 1000.0);
        if (changed && !app.empty())
            mode += ", app " + app;
        log::write(log::Level::Info, mode);
    }
    track.set_resolution_set_by_app(changed);
    if (!changed)
        track.clear_resolution_app_name();
    else if (!app.empty())
        track.set_resolution_app_name(app);
}
void Sessions::update_modes() {
    if (!desktop.owner || desktop.owner != streaming || viewers.at(*streaming).failed)
        return;
    auto &viewer = viewers.at(*desktop.owner);
    for (auto &[number, screen] : viewer.screens) {
        auto actual = std::ranges::find(inventory.monitors(), screen.device, &pb::HostMonitor::device_name);
        if (actual == inventory.monitors().end() || !actual->is_virtual())
            return;
        auto &track = screen.track;
        track.set_width_px(actual->width_px());
        track.set_height_px(actual->height_px());
        track.set_refresh_mhz(actual->refresh_mhz());
        update_mode(*desktop.owner, track, inventory.full_screen_app());
    }
}

void Sessions::check_outputs() {
    const auto &monitors = inventory.monitors();
    bool present = std::ranges::count_if(monitors, &pb::HostMonitor::is_virtual) >=
                   int(desktop.layout.displays.size());
    if (present && desktop.owner && desktop.owner == streaming && !viewers.at(*streaming).failed) {
        for (auto &[slot, screen] : viewers.at(*streaming).screens) {
            auto match = std::ranges::find(monitors, screen.device, &pb::HostMonitor::device_name);
            if (match == monitors.end() || !match->is_virtual()) {
                present = false;
                break;
            }
        }
    }
    if (!present) {
        // A mode change can temporarily remove a DXGI output. Keep the
        // original deadline across repeated incomplete inventories.
        if (desktop.missing == Time::max())
            desktop.missing = Clock::now() + std::chrono::seconds(5);
        return;
    }
    desktop.missing = Time::max();
    update_modes();
}
void Sessions::topology_updated() {
    if (desktop.phase == Phase::Refreshing)
        desktop.phase = Phase::Idle;
    if (desktop.phase == Phase::Idle && desktop.confirm_physical &&
        std::ranges::any_of(inventory.monitors(), [](const auto &monitor) { return !monitor.is_virtual(); }))
        forget_journal();
    if (desktop.phase == Phase::Running) {
        check_outputs();
        fit_pending();
    }
}
void Sessions::expire_displays(Time now) {
    if (desktop.missing != Time::max() && now >= desktop.missing)
        restore_layout("A virtual display was removed. Returning to the primary monitor.");
    else if (desktop.holds_layout() && desktop.expires != Time::max() && now >= desktop.expires)
        restore_layout();
}
bool Sessions::shutdown_displays() {
    desktop.stopping = true;
    if (!commands && (desktop.phase != Phase::Idle || desktop.recovering)) {
        stop_adapter();
        desktop.phase = Phase::Idle;
        desktop.recovering = false;
        return true;
    }
    if (desktop.phase == Phase::Idle)
        return true;
    if (desktop.phase == Phase::Refreshing)
        return !desktop.confirm_physical;
    restore_layout();
    return desktop.phase == Phase::Idle;
}
} // namespace arc::host
