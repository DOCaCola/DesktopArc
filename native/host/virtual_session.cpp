// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include "log.hpp"

namespace arc::host {
namespace {
std::string utf8(const std::filesystem::path &path) {
    auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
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

Sessions::Sessions(const HostConfig &config, std::filesystem::path data, std::unique_ptr<VirtualDevice> device) {
    desktop.journal = data / "display-restore.json";
    desktop.device = std::move(device);
    desktop.keep_allowed = config.keep_virtual_displays;
    desktop.shortcut = config.restore_shortcut;
}
Sessions::~Sessions() {
    if (desktop.recovering || (desktop.phase != Phase::Idle && desktop.phase != Phase::Refreshing))
        stop_adapter();
}
std::wstring Sessions::adapter() const {
    return desktop.device ? desktop.device->instance_id() : std::wstring{};
}
bool Sessions::stop_adapter() noexcept {
    desktop.catalog.reset();
    try {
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
    if (desktop.device) {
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
    // All outstanding replies die with their command queue. A running
    // desktop belongs to the service, independently of the console process.
    if (desktop.phase == Phase::Running || desktop.phase == Phase::Resizing) {
        desktop.resizing.reset();
        desktop.phase = Phase::Running;
        desktop.queued.reset();
        if (std::exchange(desktop.cancel, false))
            desktop.recovering = true;
        else
            return;
    }
    if (desktop.phase == Phase::Idle || desktop.phase == Phase::Refreshing)
        return;
    if (desktop.owner && desktop.phase != Phase::Restoring) {
        desktop.selection = primary();
        desktop.error = "The console restarted during a display change.";
        desktop.notice = "Returning to the primary monitor.";
    }
    desktop.phase = Phase::Idle;
    desktop.recovering = true;
    desktop.expires = Time::max();
    desktop.cancel = desktop.keep = false;
    desktop.queued.reset();
    desktop.catalog.reset();
}
ServiceResponse Sessions::select(ConnectionId id, const pb::DisplayRequest &request) {
    if (!commands)
        return resume(id);
    if (desktop.stopping || (streaming && streaming != id) || (desktop.owner && desktop.owner != id))
        return error("The desktop is in use.");
    if (request.host_monitor_indexes_size() > max_displays || request.virtual_displays_size() > max_displays)
        return error("Too many displays requested.", pb::ERROR_CODE_INVALID_MESSAGE);
    const bool restoring = desktop.phase == Phase::Restoring || desktop.phase == Phase::Refreshing;
    auto defer = [&] {
        desktop.owner = id;
        desktop.waiting = request;
        desktop.selection.reset();
        return ServiceResponse{};
    };
    if (request.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS) {
        if (request.virtual_displays_size() || request.fit_running_modes())
            return error("Invalid host display request.", pb::ERROR_CODE_INVALID_MESSAGE);
        if (restoring)
            return defer();
        if (desktop.busy())
            return error("A display change is in progress.");
        if (desktop.phase == Phase::Idle) {
            desktop.selection.reset();
            desktop.owner.reset();
            return start(id, request);
        }
        desktop.owner = id;
        desktop.selection = request;
        restore_layout();
        return {};
    }
    if (!desktop.device)
        return error("Virtual displays are unavailable.");
    if (request.host_monitor_indexes_size() || !pb::VirtualDisplaySizing_IsValid(request.sizing()))
        return error("Invalid virtual display request.", pb::ERROR_CODE_INVALID_MESSAGE);
    auto &viewer = viewers.at(id);
    std::vector<pb::ClientScreen> screens(viewer.hello.screens().begin(), viewer.hello.screens().end());
    display::VirtualLayout layout;
    try {
        layout = display::VirtualLayout::plan(request, screens);
    } catch (const std::invalid_argument &reason) {
        return error(reason.what(), pb::ERROR_CODE_INVALID_MESSAGE);
    }
    if (restoring)
        return defer();
    if (request.fit_running_modes()) {
        if (desktop.phase == Phase::Saving || desktop.phase == Phase::Applying ||
            desktop.phase == Phase::Resizing || desktop.selection)
            desktop.queued = std::move(layout);
        else if (desktop.phase == Phase::Running && desktop.owner == id)
            fit(std::move(layout));
        // Even a no-op fit is acknowledged. A successful resize also
        // publishes the resulting mode when the console confirms it.
        pb::ControlMessage reply;
        auto current = reply.mutable_display_status();
        if (streaming == id)
            *current = status(viewer);
        else
            *current->mutable_monitors() = inventory.monitors();
        return {{std::move(reply)}, {}};
    }
    if (desktop.busy())
        return error("A display change is in progress.");
    std::error_code ec;
    const bool save_needed = desktop.phase == Phase::Idle && !std::filesystem::exists(desktop.journal, ec);
    if (ec)
        return error("Windows could not check the saved display layout.");
    const bool reuse = desktop.catalog && desktop.catalog->serves(layout);
    if (!reuse)
        desktop.catalog = display::VirtualCatalog::build(layout, screens);
    desktop.owner = id;
    desktop.expires = Time::max();
    desktop.selection.reset();
    desktop.queued.reset();
    desktop.notice.clear();
    desktop.error.clear();
    desktop.layout = std::move(layout);
    desktop.request = request;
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
    viewers.at(*streaming).failed = true;
}
void Sessions::apply_layout(bool reuse) {
    desktop.phase = Phase::Applying;
    stop_capture();
    try {
        if (!reuse)
            desktop.device->start(*desktop.catalog);
        pb::AgentCommand command;
        auto change = command.mutable_apply_topology();
        change->set_mode(desktop.request.mode());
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

void Sessions::restore_layout(std::string notice) {
    desktop.expires = Time::max();
    desktop.keep = false;
    desktop.resizing.reset();
    desktop.queued.reset();
    if (desktop.phase == Phase::Restoring || desktop.phase == Phase::Refreshing)
        return;
    if (desktop.owner && !notice.empty()) {
        desktop.selection = primary();
        desktop.notice = std::move(notice);
    }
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
            desktop.notice = "Windows could not restore the saved layout. Using the available monitors.";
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
        desktop.selection.reset();
        desktop.keep = false;
        desktop.expires = Time::max();
        if (desktop.owner)
            desktop.error = "Windows could not save the physical desktop.";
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
    if (previous == Phase::Resizing) {
        auto mode = std::exchange(desktop.resizing, {});
        auto &target = result.targets(0);
        if (mode && mode->width_px() == target.width_px() && mode->height_px() == target.height_px())
            desktop.layout.displays = {*mode};
        update_modes();
        if (desktop.queued)
            fit(std::move(*std::exchange(desktop.queued, {})));
        return;
    }
    if (desktop.owner) {
        if (inventory.encoders().empty()) {
            desktop.error = "No encoder is available on the virtual desktop.";
            restore_layout("The virtual desktop has no available encoder.");
            return;
        }
        desktop.selection = desktop.request;
        for (auto &target : result.targets()) {
            auto found = std::ranges::find(inventory.monitors(), target.device_name(), &pb::HostMonitor::device_name);
            if (found == inventory.monitors().end() || !found->is_virtual()) {
                restore_layout("The virtual display disappeared.");
                return;
            }
            desktop.selection->add_host_monitor_indexes(found->index());
        }
    }
}

void Sessions::fit(display::VirtualLayout layout) {
    if (!desktop.owner || desktop.owner != streaming || !desktop.catalog)
        return;
    auto mode = desktop.catalog->fit(layout, status(viewers.at(*desktop.owner)));
    if (!mode)
        return;
    pb::AgentCommand command;
    *command.mutable_resize_virtual_displays()->add_virtual_displays() = *mode;
    if (send(std::move(command))) {
        desktop.phase = Phase::Resizing;
        desktop.resizing = *mode;
    }
}

void Sessions::update_modes() {
    if (!desktop.owner || desktop.owner != streaming || desktop.selection)
        return;
    auto &viewer = viewers.at(*desktop.owner);
    for (auto &[number, screen] : viewer.screens) {
        auto actual = std::ranges::find(inventory.monitors(), screen.device, &pb::HostMonitor::device_name);
        if (actual == inventory.monitors().end() || !actual->is_virtual()) {
            restore_layout("A virtual display was removed. Returning to the primary monitor.");
            return;
        }
        auto &track = screen.track;
        auto &expected = desktop.layout.displays.at(number);
        track.set_resolution_set_by_app(actual->width_px() != expected.width_px() ||
                                        actual->height_px() != expected.height_px() ||
                                        display::hz(actual->refresh_mhz()) != display::hz(expected.refresh_mhz()));
        track.set_width_px(actual->width_px());
        track.set_height_px(actual->height_px());
        track.set_refresh_mhz(actual->refresh_mhz());
    }
}

void Sessions::topology_updated() {
    if (desktop.phase == Phase::Refreshing) {
        desktop.phase = Phase::Idle;
        if (desktop.confirm_physical && std::ranges::any_of(inventory.monitors(),
                [](const auto &monitor) { return !monitor.is_virtual(); }))
            forget_journal();
    }
    if (desktop.phase == Phase::Running) {
        if (std::ranges::count_if(inventory.monitors(), &pb::HostMonitor::is_virtual) <
            int(desktop.layout.displays.size()))
            restore_layout("A virtual display was removed. Returning to the primary monitor.");
        else
            update_modes();
    }
}
void Sessions::expire_displays(Time now) {
    if (desktop.expires != Time::max() && now >= desktop.expires)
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
