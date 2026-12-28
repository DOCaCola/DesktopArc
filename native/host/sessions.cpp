// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include "display.hpp"
#include "log.hpp"

namespace arc::host {
namespace {
ServiceResponse unavailable(std::string reason, pb::ErrorCode code = pb::ERROR_CODE_DISPLAY_UNAVAILABLE) {
    log::write(log::Level::Warning, reason);
    pb::ControlMessage message;
    message.mutable_error()->set_code(code);
    message.mutable_error()->set_message(std::move(reason));
    return {{std::move(message)}, {}};
}
} // namespace

ServiceResponse offline() {
    return unavailable("The console agent is unavailable. Waiting for the Windows desktop to return.",
                       pb::ERROR_CODE_AGENT_UNAVAILABLE);
}
bool Sessions::send(pb::AgentCommand command) {
    // A closed queue belongs to the departing agent. Its writer will wake
    // the supervisor. Never replay commands or input into the next queue.
    return commands && commands->enqueue(std::move(command));
}
void Sessions::release_held() {
    held_keys.clear();
    held_buttons.clear();
}
void Sessions::console_changed(std::shared_ptr<AgentCommands> next, const pb::AgentReady &ready) {
    if (next && commands == next) {
        inventory = ready;
        topology_updated();
        return;
    }
    if (commands)
        topology_lost();
    commands = std::move(next);
    if (!commands) {
        previous_session = inventory.session_id();
        inventory.Clear();
        if (streaming) {
            auto &viewer = viewers.at(*streaming);
            viewer.interrupted = true;
            viewer.failed = true;
            for (auto &[number, screen] : viewer.screens)
                screen.statistics_at.reset();
        }
        return;
    }
    inventory = ready;
    topology_attached();
    // The old process might have died between down and up. Only release
    // controls on the same desktop, never inject them into another session.
    if (previous_session == ready.session_id() && (!held_keys.empty() || !held_buttons.empty())) {
        pb::AgentCommand command;
        auto records = command.mutable_input()->mutable_records();
        auto up = [&](Input::Kind kind, uint16_t code) {
            auto bytes = Input{kind, max_displays, code}.encode();
            records->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        };
        for (auto key : held_keys)
            up(Input::KeyUp, key);
        for (auto button : held_buttons)
            up(Input::ButtonUp, button);
        send(std::move(command));
    }
    release_held();
}
ServiceResponse Sessions::offer() {
    if (!commands)
        return offline();
    discover();
    if (!desktop.available() && inventory.monitors().empty())
        return unavailable("No monitors are active on the Windows desktop.");
    if (!desktop.available() && inventory.encoders().empty())
        return unavailable("No video encoder is available on the Windows desktop.", pb::ERROR_CODE_ENCODER_FAILED);
    pb::ControlMessage reply;
    auto offer = reply.mutable_display_offer();
    if (!inventory.monitors().empty() && !inventory.encoders().empty())
        offer->add_modes(pb::DISPLAY_MODE_HOST_DISPLAYS);
    if (desktop.available()) {
        offer->add_modes(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
        offer->set_keeps_virtual_displays(desktop.keep_allowed);
        offer->set_max_virtual_displays(max_displays);
        offer->set_max_virtual_width(display::max_virtual_width);
        offer->set_max_virtual_height(display::max_virtual_height);
        offer->set_default_scale_percent(100);
    } else {
        offer->set_virtual_display_absence(!desktop.enabled ? pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF :
                                           desktop.lookup_failed ? pb::VIRTUAL_DISPLAY_ABSENCE_DRIVER_FAILED :
                                                                   pb::VIRTUAL_DISPLAY_ABSENCE_NOT_INSTALLED);
    }
    *offer->mutable_monitors() = inventory.monitors();
    return {{std::move(reply)}, {}};
}
ServiceResponse Sessions::resume(ConnectionId id) {
    if (!commands)
        return offline();
    auto &viewer = viewers.at(id);
    if (follower(id) && viewer.wanted)
        return follow(id, false);
    if (desktop.owner == id && !desktop.error.empty()) {
        auto response = unavailable(std::exchange(desktop.error, {}));
        if (!desktop.busy() && desktop.selection)
            response.reselect = desktop.selection;
        if (desktop.phase == Phase::Idle && !desktop.selection && !desktop.waiting)
            desktop.owner.reset();
        return response;
    }
    if (desktop.busy() || desktop.stopping || desktop.missing != Time::max())
        return {};
    if (desktop.selection || desktop.waiting) {
        // Only the owner completes the pending change. The lead may be waiting for it.
        if (desktop.owner != id)
            return {};
        ServiceResponse response;
        response.reselect = desktop.waiting ? desktop.waiting : desktop.selection;
        return response;
    }
    if (viewer.wanted && signed_in.front() == id && streaming != id) {
        ServiceResponse response;
        response.reselect = viewer.wanted;
        return response;
    }
    if (streaming == id) {
        if (viewer.interrupted) {
            auto result = start(id, viewer.request, SelectionOrigin::Recovery);
            if (desktop.owner == id && desktop.phase == Phase::Running && !result.stream_id && !result.reselect)
                restore_layout("The virtual displays could not be resumed.");
            return result;
        }
        if (!viewer.failed) {
            pb::ControlMessage update;
            auto layout = status(viewer);
            if (layout.displays().empty())
                return {}; // Await the capture thread's removal timeout.
            *update.mutable_display_status() = std::move(layout);
            return {{std::move(update)}, {}};
        }
    }
    if (viewer.offered)
        return offer();
    return {};
}

ServiceResponse Sessions::reselect(ConnectionId id) {
    auto &viewer = viewers.at(id);
    if (desktop.busy() || desktop.stopping || desktop.missing != Time::max())
        return {};
    layout_updates.erase(id);
    if (follower(id))
        return follow(id, true);
    if (desktop.owner == id && (desktop.waiting || desktop.selection)) {
        auto result = finish_selection(id);
        advance_selection();
        return result;
    }
    if (viewer.wanted && streaming != id) {
        auto request = std::exchange(viewer.wanted, {});
        return select(id, *request);
    }
    if (streaming != id || !viewer.interrupted)
        return {};
    return start(id, viewer.request, SelectionOrigin::Reselect);
}

ServiceResponse Sessions::finish_selection(ConnectionId id) {
    auto &viewer = viewers.at(id);
    if (desktop.waiting) {
        auto request = std::exchange(desktop.waiting, {});
        desktop.selection.reset();
        // This selection was accepted before any fit queued during restore.
        auto fit = std::exchange(viewer.pending_fit, {});
        auto result = display_request(id, *request, SelectionOrigin::Layout);
        if (desktop.holds_layout())
            viewer.pending_fit = std::move(fit);
        return result;
    }
    viewer.wanted.reset();
    auto request = std::move(*desktop.selection);
    desktop.selection.reset();
    viewer.notice = std::exchange(desktop.notice, {});
    auto response = start(id, std::move(request), SelectionOrigin::Layout);
    if (desktop.phase == Phase::Idle)
        desktop.owner.reset();
    else if (!response.stream_id)
        restore_layout("The virtual display could not be streamed.");
    return response;
}

// A pending selection may finish with a picture, an error, or the loss
// of its owner. Only inherit it if the successor has no request of its own.
void Sessions::advance_selection() {
    const bool transfer = desktop.owner && !viewers.contains(*desktop.owner);
    if (transfer) {
        desktop.owner = streaming;
        if (!desktop.owner && !signed_in.empty())
            desktop.owner = signed_in.front();
        if (!desktop.owner || viewers.at(*desktop.owner).wanted) {
            desktop.selection.reset();
            desktop.waiting.reset();
            desktop.error.clear();
            desktop.notice.clear();
            // The old topology command can still reply. A deferred request
            // takes precedence over the selection produced by that reply.
            if (desktop.owner)
                desktop.waiting = std::exchange(viewers.at(*desktop.owner).wanted, {});
        }
    }
    if (signed_in.empty() || desktop.busy() || desktop.stopping || desktop.missing != Time::max())
        return;
    if (desktop.selection || desktop.waiting) {
        if (transfer)
            layout_updates.insert(*desktop.owner);
    } else if (viewers.at(signed_in.front()).wanted) {
        layout_updates.insert(signed_in.front());
    }
}

pb::DisplayStatus Sessions::status(Viewer &viewer) const {
    pb::DisplayStatus layout;
    layout.set_mode(viewer.request.mode());
    *layout.mutable_monitors() = inventory.monitors();
    for (const auto &[number, screen] : viewer.screens) {
        const auto &monitors = inventory.monitors();
        auto monitor = std::ranges::find(monitors, screen.device, &pb::HostMonitor::device_name);
        if (monitor == monitors.end())
            return {}; // Keep the entire layout until capture confirms removal.
        auto track = layout.add_displays();
        *track = screen.track;
        track->set_monitor_index(monitor->index());
    }
    layout.set_notice(std::exchange(viewer.notice, {}));
    return layout;
}

namespace {
using Selection = std::map<uint32_t, const pb::HostMonitor *>;
struct Format {
    pb::CodecCapability codec;
    std::bitset<256> displays;
};
// The agent uses one format per start. Prefer the largest compatible set
// and retain an existing format on ties. There are at most four displays.
Format choose_format(const pb::AgentReady &inventory, const pb::Hello &hello, const Selection &selected,
                     const pb::StreamedDisplay *prior) {
    std::vector<pb::CodecCapability> encoders(inventory.encoders().begin(), inventory.encoders().end());
    std::vector<pb::CodecCapability> decoders(hello.codecs().begin(), hello.codecs().end());
    std::vector<pb::CodecCapability> current;
    for (const auto &encoder : encoders)
        if (prior && encoder.codec() == prior->codec() && encoder.chroma() == prior->chroma() &&
            encoder.bit_depth() == prior->bit_depth())
            current.push_back(encoder);
    Format best;
    for (const auto &available : {std::cref(current), std::cref(encoders)}) {
        if (available.get().empty())
            continue;
        for (unsigned mask = 1; mask < (1u << max_displays); ++mask) {
            uint32_t width = 0, height = 0;
            std::bitset<256> displays;
            for (const auto &[number, monitor] : selected) {
                if (!(mask & (1u << number)))
                    continue;
                displays.set(number);
                width = std::max(width, monitor->width_px());
                height = std::max(height, monitor->height_px());
            }
            if (displays.count() <= best.displays.count())
                continue;
            if (auto codec = display::choose(available.get(), decoders, hello.preferred_codec(), width, height)) {
                best = {*codec, displays};
                if (displays.count() == selected.size())
                    return best;
            }
        }
    }
    return best;
}

constexpr auto removed = "A streamed monitor was disconnected.";
} // namespace

bool Sessions::watching(const Viewer &viewer) const {
    return streaming && !viewer.failed && viewer.stream && !viewers.at(*streaming).failed &&
           viewer.stream == viewers.at(*streaming).stream;
}

void Sessions::take_layout(ConnectionId id) {
    if (streaming && *streaming != id) {
        auto &previous = viewers.at(*streaming);
        previous.wanted = previous.request;
    }
    streaming = id;
    viewers.at(id).wanted.reset();
    if (desktop.owner)
        desktop.owner = id;
}

ServiceResponse Sessions::reclaim(ConnectionId id, const pb::DisplayRequest &request) {
    auto &viewer = viewers.at(id);
    viewer.wanted = request;
    auto response = follow(id, true);
    if (response.stream_id) {
        if (streaming != id) {
            take_layout(id);
            quality(viewer);
        }
        viewer.request = request;
        if (desktop.owner == id) {
            desktop.request = request;
            desktop.keep = desktop.keep_allowed && request.keep_after_disconnect();
        }
    }
    return response;
}
void Sessions::update_followers(ConnectionId lead) {
    for (auto &[id, viewer] : viewers)
        if (id != lead && viewer.wanted)
            layout_updates.insert(id);
}

ServiceResponse Sessions::follow(ConnectionId id, bool negotiate) {
    auto &viewer = viewers.at(id);
    if (!viewer.wanted || !commands || !streaming || desktop.busy() || desktop.selection ||
        desktop.waiting || desktop.missing != Time::max())
        return {};
    auto &lead = viewers.at(*streaming);
    if (lead.failed || lead.interrupted || lead.screens.empty())
        return {};
    bool changed = viewer.stream != lead.stream;
    if (changed && !negotiate) {
        ServiceResponse response;
        response.reselect = *viewer.wanted;
        return response;
    }

    std::bitset<256> active;
    std::map<uint32_t, Screen> screens;
    bool offer = false;
    std::vector<pb::CodecCapability> decoders(viewer.hello.codecs().begin(), viewer.hello.codecs().end());
    for (const auto &[number, source] : lead.screens) {
        auto &track = source.track;
        pb::CodecCapability encoding;
        encoding.set_codec(track.codec());
        encoding.set_chroma(track.chroma());
        encoding.set_bit_depth(track.bit_depth());
        if (!display::choose(std::span(&encoding, 1), decoders, {}, track.width_px(), track.height_px())) {
            if (signed_in.front() == id)
                return start(id, *viewer.wanted, SelectionOrigin::Reclaim);
            viewer.failed = true;
            return unavailable("This client cannot decode the shared desktop at its current resolution.",
                               pb::ERROR_CODE_ENCODER_FAILED);
        }
        active.set(number);
        auto &copy = screens[number];
        if (auto old = viewer.screens.find(number); old != viewer.screens.end()) {
            copy = old->second;
            if (changed)
                copy.statistics_at.reset();
        }
        copy.device = source.device;
        copy.track = track;
        auto old = viewer.negotiated.find(number);
        if (old != viewer.negotiated.end() && old->second.codec() == track.codec() &&
            old->second.chroma() == track.chroma() && old->second.bit_depth() == track.bit_depth())
            copy.track.set_mid(old->second.mid());
        else
            offer = true;
    }
    viewer.request = lead.request;
    viewer.screens = std::move(screens);
    auto layout = status(viewer);
    if (layout.displays().empty())
        return {};
    ServiceResponse response;
    if (offer) {
        if (!negotiate) {
            response.reselect = *viewer.wanted;
            return response;
        }
        viewer.negotiated.clear();
        for (auto &[number, screen] : viewer.screens)
            viewer.negotiated.emplace(number, screen.track);
        response.media = media.attach(active, true);
        response.feedback = [this, id](const auto &report) { feedback(viewers.at(id), report); };
    }
    viewer.stream = lead.stream;
    viewer.interrupted = viewer.failed = false;
    response.input_displays = active;
    response.stream_id = lead.stream;
    *response.messages.emplace_back().mutable_display_status() = std::move(layout);
    if (changed || offer) {
        rates(lead);
        for (auto &[number, screen] : viewer.screens) {
            pause(screen);
            pb::AgentCommand refresh;
            refresh.mutable_request_keyframe()->set_display(number);
            send(std::move(refresh));
        }
    }
    return response;
}

ServiceResponse Sessions::start(ConnectionId id, pb::DisplayRequest request, SelectionOrigin origin) {
    auto &viewer = viewers.at(id);
    viewer.offered = true;
    if (!commands)
        return offline();
    const bool existing = streaming == id;
    const bool resume = origin == SelectionOrigin::Recovery || origin == SelectionOrigin::Reselect;
    auto unchanged = [&](ServiceResponse result) {
        if (existing && !viewer.failed) {
            auto layout = status(viewer);
            if (!layout.displays().empty())
                *result.messages.emplace_back().mutable_display_status() = std::move(layout);
        }
        return result;
    };
    const int count = std::max({1, request.host_monitor_indexes_size(), request.virtual_displays_size()});
    auto refused = [&](std::string reason, pb::ErrorCode code = pb::ERROR_CODE_DISPLAY_UNAVAILABLE) {
        auto result = unavailable(std::move(reason), code);
        auto error = result.messages.front().mutable_error();
        if (resume) {
            for (const auto &[number, screen] : viewer.screens)
                error->add_displays(number);
        } else {
            for (int i = 0; i < count; ++i)
                error->add_displays(i);
        }
        return unchanged(std::move(result));
    };
    if (streaming && !existing && signed_in.front() != id && origin != SelectionOrigin::Layout)
        return refused("Only the lead can change the running displays.");
    const bool managed = request.mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY &&
                         desktop.phase == Phase::Running &&
                         (desktop.owner == id || origin == SelectionOrigin::Reclaim);
    if (!managed && (request.mode() != pb::DISPLAY_MODE_HOST_DISPLAYS || request.virtual_displays_size()))
        return refused("choose host monitors");
    if (count > max_displays)
        return refused("too many displays requested", pb::ERROR_CODE_INVALID_MESSAGE);
    const auto &monitors = inventory.monitors();
    if (monitors.empty())
        return refused("No monitors are active on the Windows desktop.");
    if (inventory.encoders().empty())
        return refused("No video encoder is available on the Windows desktop.", pb::ERROR_CODE_ENCODER_FAILED);

    Selection selected;
    std::set<uint32_t> missing;
    const auto primary = std::ranges::find_if(monitors, &pb::HostMonitor::primary);
    if (resume) {
        for (const auto &[number, screen] : viewer.screens) {
            auto monitor = std::ranges::find(monitors, screen.device, &pb::HostMonitor::device_name);
            if (monitor == monitors.end())
                missing.insert(number);
            else
                selected[number] = &*monitor;
        }
        if (!missing.empty())
            viewer.notice = removed;
        if (selected.empty() && primary != monitors.end()) {
            selected[*missing.begin()] = &*primary;
            missing.erase(missing.begin());
        }
    } else if (managed) {
        // Virtual requests contain no host indexes. Resolve the devices
        // returned by the topology change against the latest inventory.
        for (size_t i = 0; i < desktop.targets.size(); ++i) {
            auto monitor = std::ranges::find(monitors, desktop.targets[i], &pb::HostMonitor::device_name);
            if (monitor == monitors.end() || !monitor->is_virtual())
                missing.insert(i);
            else
                selected[i] = &*monitor;
        }
    } else {
        std::set<uint32_t> indexes;
        for (int i = 0; i < count; ++i) {
            auto monitor = request.host_monitor_indexes_size()
                ? std::ranges::find(monitors, request.host_monitor_indexes(i), &pb::HostMonitor::index)
                : primary;
            if (monitor == monitors.end() || !indexes.insert(monitor->index()).second)
                missing.insert(i);
            else
                selected[i] = &*monitor;
        }
    }
    if (selected.empty())
        return refused("the requested monitors are unavailable");
    const auto *prior = existing ? &viewer.screens.begin()->second.track : nullptr;
    auto format = choose_format(inventory, viewer.hello, selected, prior);
    const auto &codec = format.codec;
    auto &active = format.displays;
    if (active.none() && missing.empty())
        return refused("no common codec for the requested displays", pb::ERROR_CODE_ENCODER_FAILED);
    auto reuse = [&](uint32_t number) {
        auto it = viewer.negotiated.find(number);
        return it != viewer.negotiated.end() && it->second.codec() == codec.codec() &&
               it->second.chroma() == codec.chroma() && it->second.bit_depth() == codec.bit_depth();
    };
    const bool negotiate = std::ranges::any_of(selected, [&](const auto &entry) {
        return active.test(entry.first) && !reuse(entry.first);
    });
    if (negotiate && origin == SelectionOrigin::Recovery) {
        ServiceResponse response;
        response.reselect = std::move(request);
        return response;
    }

    ServiceResponse response;
    auto failed = [&](uint32_t number, pb::ErrorCode code, const char *reason) {
        auto error = response.messages.emplace_back().mutable_error();
        error->set_code(code);
        error->set_message(reason);
        error->add_displays(number);
    };
    for (auto number : missing)
        failed(number, pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "the requested monitor is unavailable or repeated");
    for (auto [number, monitor] : selected)
        if (!active.test(number))
            failed(number, pb::ERROR_CODE_ENCODER_FAILED, "no common codec for this monitor at its native size");
    if (active.none())
        return unchanged(std::move(response));

    const auto stream_id = next_stream++;
    pb::AgentCommand command;
    auto start = command.mutable_start_stream();
    start->set_stream_id(stream_id);
    auto encoder = start->mutable_encoder();
    encoder->set_codec(codec.codec());
    encoder->set_chroma(codec.chroma());
    encoder->set_bit_depth(codec.bit_depth());
    const auto &settings = viewers.at(signed_in.front()).settings;
    encoder->set_quality(settings.quality());
    encoder->set_bitrate_kbps(share(unsigned(active.count()), id));
    encoder->set_frame_rate_limit(settings.frame_rate_limit());
    std::map<uint32_t, Screen> screens;
    for (auto [number, monitor] : selected) {
        if (!active.test(number))
            continue;
        auto target = start->add_targets();
        target->set_display(number);
        target->set_device_name(monitor->device_name());
        target->set_width_px(monitor->width_px());
        target->set_height_px(monitor->height_px());
        target->set_is_virtual(monitor->is_virtual());
        auto &screen = screens[number];
        screen.device = monitor->device_name();
        auto &track = screen.track;
        track.set_display(number);
        if (auto old = viewer.screens.find(number); old != viewer.screens.end()) {
            screen.paused = old->second.paused;
        }
        if (reuse(number))
            track.set_mid(viewer.negotiated.at(number).mid());
        else
            // A follower may have negotiated this slot under a different
            // lead. Only an explicitly reused track can retain its MID.
            track.set_mid("screen-" + std::to_string(stream_id) + "-" + std::to_string(number));
        track.set_width_px(monitor->width_px() & ~1u);
        track.set_height_px(monitor->height_px() & ~1u);
        track.set_refresh_mhz(monitor->refresh_mhz());
        track.set_is_virtual(monitor->is_virtual());
        track.set_codec(codec.codec());
        track.set_chroma(codec.chroma());
        track.set_bit_depth(codec.bit_depth());
        track.set_encoder_name(codec.name());
    }

    if (negotiate) {
        response.media = media.attach(active, true);
        response.feedback = [this, id](const auto &report) { feedback(viewers.at(id), report); };
    }
    if (!send(std::move(command)))
        return offline();
    take_layout(id);
    viewer.stream = stream_id;
    samples.clear();
    update_followers(id);
    if (origin == SelectionOrigin::Client)
        viewer.notice.clear();
    viewer.request = std::move(request);
    viewer.screens = std::move(screens);
    viewer.failed = false;
    viewer.interrupted = false;
    if (negotiate) {
        viewer.negotiated.clear();
        for (auto &[number, screen] : viewer.screens)
            viewer.negotiated.emplace(number, screen.track);
    }
    if (existing)
        for (auto &[number, screen] : viewer.screens)
            pause(screen);
    if (managed)
        update_modes();
    response.input_displays = active;
    response.stream_id = stream_id;
    *response.messages.emplace_back().mutable_display_status() = status(viewer);
    if (managed)
        fit_pending();
    log::write(log::Level::Info, std::string(response.media ? "media offer for connection " : "resuming connection ") +
               std::to_string(id) + " stream " + std::to_string(stream_id));
    return response;
}
uint32_t Sessions::share(unsigned count, std::optional<ConnectionId> starting) const {
    uint32_t limit = UINT32_MAX;
    for (auto &[id, viewer] : viewers) {
        // A recovering viewer is not watching again until start succeeds.
        if (id != starting && !watching(viewer))
            continue;
        auto target = session_target(viewer.settings, viewer.rate, viewer.reserve);
        limit = std::min(limit, display_target(target, viewer.settings.audio_enabled() ? sound_kbps : 0, count));
    }
    return limit;
}
void Sessions::sound_rate(unsigned kbps) {
    if (std::exchange(sound_kbps, kbps) == kbps || !streaming)
        return;
    auto &viewer = viewers.at(*streaming);
    if (!viewer.failed && std::ranges::any_of(viewers, [&](auto &entry) {
            return watching(entry.second) && entry.second.settings.audio_enabled();
        }))
        rates(viewer);
}
void Sessions::rates(const Viewer &viewer) {
    const auto target = share(unsigned(viewer.screens.size()));
    for (const auto &[number, screen] : viewer.screens) {
        pb::AgentCommand rate;
        rate.mutable_set_bitrate()->set_display(number);
        rate.mutable_set_bitrate()->set_bitrate_kbps(target);
        send(std::move(rate));
    }
}
void Sessions::pause(const Screen &screen) {
    pb::AgentCommand command;
    command.mutable_pause_capture()->set_display(screen.track.display());
    bool hidden = true, blocked = false;
    for (auto &[id, viewer] : viewers) {
        if (!watching(viewer))
            continue;
        blocked |= viewer.network_paused;
        auto other = viewer.screens.find(screen.track.display());
        if (other != viewer.screens.end() && !other->second.paused)
            hidden = false;
    }
    command.mutable_pause_capture()->set_paused(blocked || hidden);
    send(std::move(command));
}
void Sessions::feedback(Viewer &viewer, const ipc::VideoFeedback &report) {
    auto it = viewer.screens.find(report.display());
    if (it == viewer.screens.end())
        return;
    const bool changed = std::exchange(viewer.network_paused, report.paused()) != report.paused();
    if (!watching(viewer))
        return;
    if (changed)
        for (auto &[number, screen] : viewers.at(*streaming).screens)
            pause(screen);
    viewer.round_trip_us = report.round_trip_us();
    viewer.loss_fraction = report.loss_fraction();
    const auto previous = share(unsigned(viewer.screens.size()));
    viewer.rate = report.bitrate_kbps();
    viewer.reserve = report.reserve();
    if (previous != share(unsigned(viewer.screens.size())))
        rates(viewer);
    if (report.keyframe()) {
        pb::AgentCommand refresh;
        refresh.mutable_request_keyframe()->set_display(report.display());
        send(std::move(refresh));
    }
}
void Sessions::quality(const Viewer &viewer) {
    pb::AgentCommand quality, limit;
    quality.set_quality_preference(viewer.settings.quality());
    limit.set_frame_rate_limit(viewer.settings.frame_rate_limit());
    send(std::move(quality));
    send(std::move(limit));
}
ServiceResponse Sessions::display_request(ConnectionId id, const pb::DisplayRequest &request, SelectionOrigin origin) {
    auto &viewer = viewers.at(id);
    auto response = select(id, request, origin);
    // Preflight can fail before start() chooses any monitors. Scope
    // these refusals to the requested slots just like encoder failures.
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
ServiceResponse Sessions::dispatch(ConnectionId id, pb::ControlMessage message) {
    auto &viewer = viewers.at(id);
    if (message.has_secure_attention()) {
        if (attention) {
            if (audit)
                audit->secure_attention(id);
            attention();
        }
    } else if (message.has_stream_settings()) {
        viewer.settings = message.stream_settings();
        if (!viewer.offered) {
            viewer.offered = true;
            return offer();
        }
        if (watching(viewer)) {
            rates(viewer);
            if (streaming == id && signed_in.front() == id)
                quality(viewer);
        }
    } else if (message.has_display_request()) {
        return display_request(id, message.display_request(), SelectionOrigin::Client);
    } else if (message.has_video_pause() && viewer.stream) {
        if (auto it = viewer.screens.find(message.video_pause().display()); it != viewer.screens.end()) {
            it->second.paused = message.video_pause().paused();
            if (watching(viewer)) {
                pause(it->second);
                if (!it->second.paused) {
                    pb::AgentCommand refresh;
                    refresh.mutable_request_keyframe()->set_display(it->first);
                    send(std::move(refresh));
                }
            }
        }
    }
    return {};
}
void Sessions::action(ConnectionId id, Action action) {
    if (audit && !std::holds_alternative<Approval>(action))
        audit->action(id, action);
    if (auto login = std::get_if<SignedIn>(&action)) {
        auto &viewer = viewers[id];
        viewer.signed_in_at = login->start;
        viewer.hello = std::move(login->client_hello);
        // A valid resume carries the original sign-in time. The connection
        // number is new and does not determine who directs the desktop.
        std::erase(signed_in, id);
        auto position = std::ranges::find_if(signed_in, [&](auto other) {
            return viewers.at(other).signed_in_at > login->start;
        });
        signed_in.insert(position, id);
        log::write(log::Level::Info, "client signed in");
    } else if (auto denied = std::get_if<Denied>(&action)) {
        log::write(log::Level::Warning, "sign-in declined " + std::to_string(denied->reason.code));
    } else if (std::holds_alternative<InputReleased>(action)) {
        pb::AgentCommand release;
        release.set_release_all_input(true);
        if (send(std::move(release)))
            release_held();
    }
}
void Sessions::input(ConnectionId, std::span<const Input> records) {
    if (!commands)
        return;
    pb::AgentCommand command;
    auto buffer = command.mutable_input()->mutable_records();
    for (auto &record : records) {
        switch (record.kind) {
        case Input::KeyDown: held_keys.insert(record.code); break;
        case Input::KeyUp: held_keys.erase(record.code); break;
        case Input::ButtonDown: held_buttons.insert(record.code); break;
        case Input::ButtonUp: held_buttons.erase(record.code); break;
        case Input::ReleaseAll: release_held(); break;
        }
        auto bytes = record.encode();
        buffer->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
    send(std::move(command));
}
std::optional<pb::DisplayStatus> Sessions::stream_started(ConnectionId id, const pb::StreamStarted &started) {
    log::write(log::Level::Info, "screen started with " + started.encoder_name());
    auto &viewer = viewers.at(id);
    auto it = viewer.screens.find(started.display());
    if (it == viewer.screens.end() || viewer.failed)
        return {};
    auto &track = it->second.track;
    track.set_width_px(started.width_px());
    track.set_height_px(started.height_px());
    track.set_refresh_mhz(started.refresh_mhz());
    track.set_encoder_name(started.encoder_name());
    track.set_hdr(started.hdr());
    if (desktop.phase == Phase::Running && desktop.owner == streaming && watching(viewer)) {
        const auto &expected = desktop.layout.displays.at(started.display());
        track.set_resolution_set_by_app(track.width_px() != expected.width_px() ||
                                        track.height_px() != expected.height_px() ||
                                        display::hz(track.refresh_mhz()) != display::hz(expected.refresh_mhz()));
    }
    auto layout = status(viewer);
    if (layout.displays().empty())
        return {};
    return layout;
}
ServiceResponse Sessions::stream_failed(ConnectionId id, const pb::AgentError &error) {
    if (streaming != id) {
        auto &viewer = viewers.at(id);
        viewer.screens.erase(error.display());
        viewer.failed = viewer.screens.empty();
        return {};
    }
    if (desktop.phase == Phase::Saving) {
        // The old physical stream is still the active selection until save succeeds.
        desktop.saving_failure = true;
        viewers.at(id).failed = true;
        return {};
    }
    if ((desktop.phase == Phase::Running || desktop.phase == Phase::Resizing) && desktop.owner == id) {
        // During resize restore_layout serializes recovery after the mode reply.
        viewers.at(id).failed = true;
        restore_layout("The virtual display is no longer available.");
        return {};
    }
    if (desktop.busy())
        return {};
    auto &viewer = viewers.at(id);
    auto screen = viewer.screens.find(error.display());
    if (screen == viewer.screens.end() || viewer.failed)
        return {};
    log::write(log::Level::Error, error.message());
    const bool lost = error.code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE;
    if (lost)
        viewer.notice = removed;
    if (viewer.screens.size() > 1) {
        viewer.screens.erase(screen);
        rates(viewer);
        return resume(id);
    }
    viewer.failed = true;
    viewer.interrupted = lost;
    viewer.network_paused = false;
    // The client may have lost its picture before it could send any ups.
    pb::AgentCommand release;
    release.set_release_all_input(true);
    if (send(std::move(release)))
        release_held();
    pb::AgentCommand stop;
    stop.set_stop_stream(true);
    send(std::move(stop));
    // The notification can precede the capture timeout. Use the already
    // published inventory now, without retrying a failed device in a loop.
    const auto &monitors = inventory.monitors();
    if (lost && !monitors.empty() &&
        std::ranges::find(monitors, screen->second.device, &pb::HostMonitor::device_name) == monitors.end())
        return resume(id);
    return {};
}
std::optional<pb::HostStatistics> Sessions::statistics(ConnectionId id, const pb::EncoderStatistics &sample,
                                                        Time now) {
    auto &viewer = viewers.at(id);
    if (!watching(viewer))
        return std::nullopt;
    auto screen = viewer.screens.find(sample.display());
    if (viewer.failed || screen == viewer.screens.end())
        return std::nullopt;
    pb::HostStatistics report;
    report.set_display(sample.display());
    report.set_encoder_name(sample.encoder_name());
    report.set_frame_rate(sample.frames());
    report.set_encode_p50_us(sample.encode_p50_us());
    report.set_encode_p95_us(sample.encode_p95_us());
    report.set_target_kbps(share(unsigned(viewer.screens.size())));
    report.set_estimate_kbps(viewer.rate);
    report.set_round_trip_us(viewer.round_trip_us);
    report.set_loss_fraction(viewer.loss_fraction);
    // The first sample sets the boundary. It can include pictures from
    // startup or the previous stream, so never report a rate for it.
    auto &latest = samples[sample.display()];
    if (latest.at != now)
        latest = {now, media.take_video_bytes(uint8_t(sample.display()))};
    auto bytes = latest.bytes;
    if (auto since = std::exchange(screen->second.statistics_at, now)) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - *since).count();
        report.set_actual_kbps(uint32_t(bytes * 8 / std::max<int64_t>(1, ms)));
    }
    return report;
}
void Sessions::release(ConnectionId id) noexcept {
    log::attempt([&] { ending(id, false, Clock::now()); });
}
void Sessions::ending(ConnectionId id, bool lost, Time now) {
    if (!viewers.contains(id))
        return;
    const bool was_lead = signed_in.front() == id;
    const bool was_streaming = streaming == id;
    std::erase(signed_in, id);
    layout_updates.erase(id);
    if (!signed_in.empty()) {
        // Keep the sign-in order even if the new lead has not asked for
        // video yet. A watching participant can carry the running stream
        // until the lead requests its own tracks.
        auto next = signed_in.front();
        if (was_streaming) {
            auto active = std::ranges::find_if(signed_in, [&](auto other) { return watching(viewers.at(other)); });
            if (active != signed_in.end()) {
                streaming = *active;
                viewers.at(*active).wanted.reset();
            }
        }
        if (was_lead && streaming == next)
            quality(viewers.at(next));
    }
    if (streaming == id) {
        streaming.reset();
        pb::AgentCommand stop, reset;
        stop.set_stop_stream(true);
        reset.set_reset_input(true);
        send(std::move(stop));
        if (send(std::move(reset)))
            release_held();
        log::write(log::Level::Info, "screen session ended");
    }
    bool subscribed = viewers.at(id).stream != 0;
    viewers.erase(id);
    if (was_lead || desktop.owner == id || was_streaming)
        advance_selection();
    if (subscribed && streaming && !viewers.at(*streaming).failed) {
        auto &lead = viewers.at(*streaming);
        rates(lead);
        for (auto &[number, screen] : lead.screens)
            pause(screen);
    }
    if (viewers.empty() && !desktop.owner && desktop.holds_layout() &&
        !desktop.keep && desktop.expires == Time::max()) {
        if (lost)
            desktop.expires = now + resume_window;
        else
            restore_layout();
    }
}
} // namespace arc::host
