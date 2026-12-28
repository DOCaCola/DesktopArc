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
    desktop.saving_failure = false;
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
    if (desktop.owner && desktop.phase != Phase::Restoring) {
        desktop.selection = primary();
        desktop.error = "The console restarted during a display change.";
        desktop.notice = "Returning to the primary monitor.";
    }
    desktop.phase = Phase::Idle;
    desktop.recovering = true;
    desktop.expires = Time::max();
    desktop.cancel = desktop.keep = false;
    desktop.catalog.reset();
}
ServiceResponse Sessions::select(ConnectionId id, const pb::DisplayRequest &request, SelectionOrigin origin) {
    if (!commands && !request.fit_running_modes())
        return resume(id);
    if (desktop.stopping)
        return error("The host is stopping.");
    if (request.host_monitor_indexes_size() > max_displays || request.virtual_displays_size() > max_displays)
        return error("Too many displays requested.", pb::ERROR_CODE_INVALID_MESSAGE);
    if (origin == SelectionOrigin::Client && signed_in.front() != id) {
        if (streaming == id)
            return resume(id);
        viewers.at(id).wanted = request;
        return follow(id, true);
    }
    const bool returning = origin == SelectionOrigin::Client && streaming && *streaming != id;
    if (returning && (desktop.busy() || desktop.selection || desktop.waiting || desktop.missing != Time::max())) {
        viewers.at(id).wanted = request;
        return {};
    }
    const bool restoring = desktop.phase == Phase::Restoring || desktop.phase == Phase::Refreshing;
    auto defer = [&] {
        desktop.owner = id;
        viewers.at(id).pending_fit.reset();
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
        viewers.at(id).pending_fit.reset();
        if (desktop.phase == Phase::Idle) {
            if (returning) {
                auto &lead = viewers.at(*streaming);
                auto &monitors = inventory.monitors();
                size_t count = std::max(1, request.host_monitor_indexes_size());
                bool same = !lead.failed && count == lead.screens.size();
                for (auto &[slot, screen] : lead.screens) {
                    auto monitor = std::ranges::find(monitors, screen.device, &pb::HostMonitor::device_name);
                    if (monitor == monitors.end() || slot >= count ||
                        (request.host_monitor_indexes_size() ? request.host_monitor_indexes(slot) != monitor->index()
                                                             : !monitor->primary()))
                        same = false;
                }
                if (same)
                    return reclaim(id, request);
            }
            desktop.selection.reset();
            desktop.owner.reset();
            return start(id, request, origin);
        }
        desktop.owner = id;
        desktop.selection = request;
        restore_layout();
        return {};
    }
    discover();
    if (!desktop.available())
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
    if (request.fit_running_modes()) {
        // A fit refines the client's selection. It cannot replace a pending
        // switch or be answered with an inventory without streamed displays.
        if (!desktop.holds_layout() && !desktop.waiting) {
            if (streaming == id && !viewer.failed && !desktop.busy())
                return resume(id);
            return {};
        }
        viewer.pending_fit = std::move(layout);
        return fit_pending();
    }
    if (restoring)
        return defer();
    if (desktop.busy())
        return error("A display change is in progress.");
    if (returning && desktop.phase == Phase::Running && !viewers.at(*streaming).failed &&
        std::ranges::equal(layout.displays, desktop.layout.displays, [](auto &a, auto &b) {
            return a.SerializeAsString() == b.SerializeAsString();
        }))
        return reclaim(id, request);
    std::error_code ec;
    const bool save_needed = desktop.phase == Phase::Idle && !std::filesystem::exists(desktop.journal, ec);
    if (ec)
        return error("Windows could not check the saved display layout.");
    const bool reuse = desktop.catalog && desktop.catalog->serves(layout);
    if (!reuse)
        desktop.catalog = display::VirtualCatalog::build(layout, screens);
    desktop.owner = id;
    desktop.missing = desktop.expires = Time::max();
    desktop.confirm_physical = false;
    viewer.pending_fit.reset();
    desktop.selection.reset();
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
    desktop.missing = desktop.expires = Time::max();
    desktop.keep = false;
    desktop.resizing.reset();
    if (desktop.owner)
        viewers.at(*desktop.owner).pending_fit.reset();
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
    const bool restart = std::exchange(desktop.saving_failure, false);
    if (previous == Phase::Saving && !event.topology_saved()) {
        desktop.phase = Phase::Idle;
        desktop.catalog.reset();
        desktop.selection.reset();
        desktop.keep = false;
        desktop.expires = Time::max();
        if (desktop.owner) {
            desktop.error = "Windows could not save the physical desktop.";
            if (restart && streaming == desktop.owner)
                desktop.selection = viewers.at(*streaming).request;
        }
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
        check_outputs();
        fit_pending();
        return;
    }
    if (desktop.owner) {
        if (inventory.encoders().empty()) {
            desktop.error = "No encoder is available on the virtual desktop.";
            restore_layout("The virtual desktop has no available encoder.");
            return;
        }
        desktop.selection = desktop.request;
        desktop.targets.clear();
        for (auto &target : result.targets()) {
            auto found = std::ranges::find(inventory.monitors(), target.device_name(), &pb::HostMonitor::device_name);
            if (found == inventory.monitors().end() || !found->is_virtual()) {
                restore_layout("The virtual display disappeared.");
                return;
            }
            desktop.targets.push_back(found->device_name());
        }
    }
}

ServiceResponse Sessions::fit_pending() {
    if (!commands || desktop.phase != Phase::Running || !desktop.owner || desktop.owner != streaming ||
        desktop.selection || desktop.waiting || desktop.missing != Time::max() || !desktop.catalog)
        return {};
    auto &viewer = viewers.at(*streaming);
    if (!viewer.pending_fit || viewer.failed || viewer.interrupted)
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
void Sessions::update_modes() {
    if (!desktop.owner || desktop.owner != streaming || desktop.selection)
        return;
    auto &viewer = viewers.at(*desktop.owner);
    for (auto &[number, screen] : viewer.screens) {
        auto actual = std::ranges::find(inventory.monitors(), screen.device, &pb::HostMonitor::device_name);
        if (actual == inventory.monitors().end() || !actual->is_virtual())
            return;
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

void Sessions::check_outputs() {
    const auto &monitors = inventory.monitors();
    bool present = std::ranges::count_if(monitors, &pb::HostMonitor::is_virtual) >=
                   int(desktop.layout.displays.size());
    if (present && desktop.owner && desktop.owner == streaming && !desktop.selection) {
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
