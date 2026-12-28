// SPDX-License-Identifier: MPL-2.0
#include "virtual_fixture.hpp"
#include "log.hpp"
#include <cstdlib>
#include <sstream>

using namespace virtual_test;

void startup_log() {
    _putenv_s("DESKTOPARC_LOG", "info");
    arc::test::Temp temp;
    std::ostringstream terminal;
    {
        arc::log::Writer output(temp.root, "session", &terminal);
        Fixture f;
        f.running();
        f.sessions.action(2, f.viewer);
        auto joined = f.sessions.dispatch(2, request());
        check(joined.stream_id != 0, "shared stream in log test");
        pb::StreamStarted started;
        started.set_stream_id(joined.stream_id);
        started.set_encoder_name("test encoder");
        started.set_codec(pb::CODEC_HEVC);
        started.set_chroma(pb::CHROMA_FORMAT_444);
        started.set_bit_depth(10);
        started.set_width_px(1920);
        started.set_height_px(1080);
        started.set_refresh_mhz(59940);
        for (auto id : {2, 1})
            check(f.sessions.stream_started(id, started).has_value(), "stream status for each viewer");
        f.monitor(1024, true, "Game");
        f.monitor(1024, true, "Game");
        started.set_width_px(1024);
        started.set_height_px(576);
        started.set_encoder_name("restarted encoder");
        for (auto id : {2, 1})
            f.sessions.stream_started(id, started);
        f.monitor(1920, true);
        f.monitor(1920, true);
        f.sessions.dispatch(1, request(1280, true));
        f.applied(1920); // Windows declined the resize.
        f.sessions.dispatch(1, request(1280, true));
        f.applied(1280);
    }
    const auto text = terminal.str();
    auto once = [&](std::string_view what) {
        return text.find(what) != text.npos && text.find(what) == text.rfind(what);
    };
    check(once("screen started with test encoder") &&
          once("CODEC_HEVC 4:4:4 10-bit SDR, 1920x1080 at 59.940 Hz"), "one actual encoder per shared stream");
    check(once("virtual display 0 set by app") && once("1024x576 60.000 Hz, app Game") &&
          once("virtual display 0 back in host mode at 1920x1080 60.000 Hz"), "one entry per mode transition");
    check(once("virtual desktop running, display 0 1920x1080 at 60.000 Hz") &&
          once("virtual desktop running, display 0 1280x720 at 60.000 Hz"), "only confirmed display changes");
}

void capture_first_log() {
    arc::test::Temp temp;
    std::ostringstream terminal;
    {
        arc::log::Writer output(temp.root, "session", &terminal);
        Fixture f;
        f.running();
        pb::StreamStarted started;
        started.set_width_px(1024);
        started.set_height_px(576);
        started.set_refresh_mhz(60000);
        f.sessions.stream_started(1, started);
        f.monitor(1024, true, "Game");
        f.monitor(1024, true, {});
        f.monitor(1024, true, "Game");
        f.monitor(1024, true, "Other");
        f.monitor(1024, true, "Other");
        f.monitor(1920, true, "Other");
    }
    std::istringstream lines(terminal.str());
    std::vector<std::string> changes;
    for (std::string line; std::getline(lines, line);)
        if (auto pos = line.find("virtual display 0 "); pos != line.npos)
            changes.push_back(line.substr(pos));
    const std::string mode = "virtual display 0 set by app at 1024x576 60.000 Hz";
    check(changes == std::vector<std::string>{mode, mode + ", app Game", mode + ", app Other",
                                               "virtual display 0 back in host mode at 1920x1080 60.000 Hz"},
          "capture followed by app identification, change and return");
}

void ownership() {
    for (bool allowed : {false, true}) {
        Fixture f(allowed);
        f.running(true);
        f.sessions.ending(1, false, {});
        check(std::ranges::any_of(f.agent->sent, &pb::AgentCommand::has_restore_topology) != allowed,
              "keep policy");
        if (allowed)
            check(!f.sessions.shutdown_displays() && f.agent->last().has_restore_topology(), "shutdown restore");
        f.restored();
        check(f.sessions.shutdown_displays(), "shutdown completion");
    }
    Fixture lost;
    lost.running();
    lost.sessions.ending(1, true, {});
    check(lost.sessions.display_deadline() == Time{} + 60s, "resume window");
    lost.sessions.expire_displays(Time{} + 59s);
    check(!lost.agent->last().has_restore_topology(), "premature restore");
    lost.sessions.expire_displays(Time{} + 60s);
    check(lost.agent->last().has_restore_topology(), "resume timeout");
    lost.restored(false);
    Fixture recovered(true, true);
    check(recovered.agent->last().has_restore_topology() && recovered.device->starts == 0, "startup restore");
    recovered.restored();
    Fixture replacement;
    replacement.running();
    replacement.sessions.ending(1, true, {});
    replacement.sessions.action(2, replacement.viewer);
    replacement.sessions.dispatch(2, request());
    check(replacement.device->starts == 1 && replacement.sessions.display_deadline() == Time::max() &&
          replacement.agent->last().has_apply_topology(), "reuse after replacement");
}

void fallback(bool shortcut) {
    Fixture f;
    f.running();
    if (shortcut) {
        pb::AgentEvent event;
        event.set_local_restore_requested(true);
        f.sessions.topology_event(event);
    } else {
        f.monitor(1600, false);
        f.sessions.expire_displays(f.sessions.display_deadline());
    }
    check(f.agent->last().has_restore_topology(), "physical fallback");
    f.restored();
    f.monitor(1600, false);
    check(f.sessions.resume(1).reselect.has_value(), "select primary after restore");
    auto reply = f.sessions.reselect(1);
    auto &layout = reply.messages.at(0).display_status();
    check(!reply.media && reply.stream_id && !layout.notice().empty() &&
          layout.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS && !layout.displays(0).is_virtual(), "primary notice");
}

void changes() {
    Fixture f;
    f.running();
    auto before = f.agent->sent.size();
    auto matched = request();
    matched.mutable_display_request()->set_sizing(pb::VIRTUAL_DISPLAY_SIZING_MATCHED);
    auto excessive = request();
    for (int i = 0; i < arc::max_displays; ++i)
        excessive.mutable_display_request()->add_virtual_displays();
    for (auto bad : {matched, excessive, request(0)}) {
        auto refused = f.sessions.dispatch(1, bad);
        check(refused.messages.at(0).error().displays_size() == bad.display_request().virtual_displays_size() &&
              refused.messages.at(1).display_status().displays(0).width_px() == 1920 &&
              !refused.media && !refused.stream_id && f.agent->sent.size() == before,
              "invalid request changed layout or lost display numbers");
    }
    f.sessions.dispatch(1, request(1280, true));
    check(f.agent->last().has_resize_virtual_displays(), "live resize");
    f.sessions.dispatch(1, request(1600, true));
    check(f.agent->sent.size() == before + 1, "overlapping resize");
    f.applied(1280);
    check(f.agent->last().resize_virtual_displays().virtual_displays(0).width_px() == 1600, "queued resize");
    f.applied(1600);
    auto report = f.sessions.resume(1);
    check(!report.media && !report.reselect && !report.stream_id && f.agent->starts() == 1 &&
          report.messages.at(0).display_status().displays(0).width_px() == 1600, "replace only the mode");
    auto unchanged = f.sessions.dispatch(1, request(1600, true));
    check(unchanged.messages.at(0).display_status().displays(0).width_px() == 1600,
          "no-op fit must still return status");
    f.sessions.dispatch(1, request(1280, true));
    f.applied(1600);
    check(!f.sessions.resume(1).messages.at(0).display_status().displays(0).resolution_set_by_app(),
          "refused resize keeps the applied mode");
    before = f.agent->sent.size();
    auto mode = [&](unsigned width, std::string app) {
        f.monitor(width, true, std::move(app));
        auto reply = f.sessions.dispatch(1, request(width == 1600 ? 1600 : 1280, true));
        return reply.messages.at(0).display_status().displays(0);
    };
    auto changed = mode(1024, "Game");
    check(changed.resolution_set_by_app() && changed.resolution_app_name() == "Game" &&
          f.agent->sent.size() == before, "respect app resolution");
    check(mode(1024, {}).resolution_app_name() == "Game", "keep last known app");
    check(mode(1024, "New").resolution_app_name() == "New", "replace app");
    pb::StreamStarted started;
    started.set_width_px(1024);
    started.set_height_px(576);
    started.set_refresh_mhz(60000);
    auto active = f.sessions.stream_started(1, started);
    check(active && active->displays(0).resolution_app_name() == "New", "stream keeps known app");
    started.set_width_px(1600);
    started.set_height_px(900);
    auto back = f.sessions.stream_started(1, started);
    check(back && back->displays(0).resolution_app_name().empty(), "stream clears app on return");
    check(mode(1024, "New").resolution_app_name() == "New", "new display change");
    auto restored = mode(1600, "New");
    check(!restored.resolution_set_by_app() && restored.resolution_app_name().empty(), "clear app");
    f.sessions.dispatch(1, request(1280, true));
    check(f.agent->sent.size() == before + 1, "resume sizing after app exits");
}

void interruptions() {
    for (bool applying : {false, true}) {
        Fixture f;
        f.begin();
        if (applying)
            f.saved();
        f.sessions.console_changed({}, {});
        check(f.sessions.resume(1).messages.at(0).has_error(), "agent loss");
        f.agent = std::make_shared<Commands>();
        f.sessions.console_changed(f.agent, {});
        auto error = f.sessions.resume(1);
        check(error.messages.at(0).has_error(), "interrupted transaction must report an error");
        if (applying) {
            check(f.agent->last().has_restore_topology(), "new agent must restore");
            f.sessions.console_changed({}, {});
            f.agent = std::make_shared<Commands>();
            f.sessions.console_changed(f.agent, {});
            check(f.agent->last().has_restore_topology(), "restore must be reissued");
            f.restored();
        }
        f.monitor(1920, false);
        check(f.sessions.resume(1).reselect.has_value() && f.sessions.reselect(1).stream_id, "restart on primary");
        check(f.device->starts == int(applying), "no replay across launches");
    }
    for (bool present : {true, false}) {
        for (bool resizing : {true, false}) {
            Fixture f;
            f.running();
            if (resizing)
                f.sessions.dispatch(1, request(1280, true));
            f.sessions.console_changed({}, {});
            check(!f.device->stops && exists(f.journal), "driver belongs to service");
            f.agent = std::make_shared<Commands>();
            f.monitor(1600, present);
            check(f.agent->sent.front().has_local_restore_shortcut(), "shortcut on every launch");
            if (present) {
                auto reply = f.sessions.resume(1);
                check(reply.stream_id && !reply.media && f.agent->starts() == 1 && f.device->starts == 1 &&
                      reply.messages.at(0).display_status().displays(0).width_px() == 1600,
                      "reuse active virtual outputs");
            } else {
                check(f.sessions.resume(1).messages.empty() && f.sessions.display_deadline() != Time::max(),
                      "replacement waits for virtual outputs");
                f.sessions.expire_displays(f.sessions.display_deadline());
                check(f.agent->last().has_restore_topology(), "lost outputs must restore");
                f.restored();
                f.monitor(1600, false);
                auto reply = f.sessions.reselect(1);
                check(reply.stream_id && !reply.messages.at(0).display_status().notice().empty(),
                      "lost outputs resume primary");
            }
        }
    }
    Fixture missing;
    missing.running();
    missing.sessions.console_changed({}, {});
    check(missing.sessions.shutdown_displays() && missing.device->stops && exists(missing.journal),
          "shutdown after console loss");
    Fixture failed;
    failed.device->fail = true;
    failed.begin();
    failed.saved();
    check(failed.agent->last().has_restore_topology(), "driver failed after save");
    failed.restored(false);
    Fixture stop;
    stop.begin();
    check(!stop.sessions.shutdown_displays(), "wait for save in flight");
    stop.saved();
    check(stop.device->starts == 0 && stop.agent->last().has_restore_topology(), "cancel on shutdown");
    stop.restored();
    check(stop.sessions.shutdown_displays(), "stop after restore");
}
void lifecycle() {
    Fixture orphan(true, false, true);
    check(orphan.device->stops == 1 && orphan.device->disabled(), "orphan driver on startup");
    Fixture kept;
    kept.running(true);
    kept.sessions.ending(1, false, {});
    pb::AgentEvent shortcut;
    shortcut.set_local_restore_requested(true);
    kept.sessions.topology_event(shortcut);
    check(kept.agent->last().has_restore_topology(), "shortcut without a viewer");
    kept.restored();

    Fixture left;
    left.begin();
    left.saved();
    left.sessions.ending(1, false, {});
    check(!left.device->stops && exists(left.journal), "apply still in flight");
    left.applied(1920);
    check(left.agent->last().has_restore_topology() && !left.agent->starts(), "restore after pending change");
    left.restored();

    Fixture group;
    group.running();
    group.sessions.action(2, group.viewer);
    group.sessions.ending(1, false, {});
    check(!group.device->stops && !std::ranges::any_of(group.agent->sent, &pb::AgentCommand::has_restore_topology),
          "keep the shared desktop until the last viewer leaves");
    group.sessions.ending(2, false, {});
    check(group.agent->last().has_restore_topology(), "last viewer restores");

    Fixture refused;
    refused.running();
    pb::ControlMessage host;
    host.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    refused.sessions.dispatch(1, host);
    check(refused.agent->last().has_restore_topology(), "restore before host selection");
    refused.restored(false);
    check(refused.sessions.dispatch(1, host).messages.empty(), "request waits during restore");
    refused.monitor(1920, false);
    check(!exists(refused.journal) && refused.sessions.resume(1).reselect.has_value() &&
          refused.sessions.reselect(1).stream_id, "physical monitor confirms fallback");

    Fixture pending(true, true);
    pending.restored(false);
    pending.sessions.console_changed(pending.agent, {});
    check(exists(pending.journal), "cannot confirm physical fallback");
    pending.sessions.dispatch(1, request());
    check(pending.agent->last().has_apply_topology() && pending.device->starts == 1 &&
          !std::ranges::any_of(pending.agent->sent, &pb::AgentCommand::has_save_topology),
          "reuse unconfirmed journal");

    Fixture physical;
    physical.monitor(1920, false);
    check(physical.sessions.dispatch(1, host).stream_id, "initial physical layout");
    auto current = physical.sessions.dispatch(1, request(1280, true));
    check(current.messages.at(0).display_status().displays_size() == 1 &&
          !current.messages.at(0).display_status().displays(0).is_virtual(), "fit next to physical monitors");
    physical.sessions.dispatch(1, request(1920));
    physical.saved();
    physical.applied(1920);
    check(physical.sessions.reselect(1).stream_id &&
          !physical.agent->last().has_resize_virtual_displays(), "physical fit overrode explicit virtual mode");

    Fixture changed;
    changed.running();
    changed.monitor(1920, false);
    check(changed.sessions.dispatch(1, request(1280, true)).messages.empty(), "fit while missing");
    changed.sessions.dispatch(1, request(1600));
    changed.applied(1600);
    check(changed.sessions.reselect(1).stream_id &&
          !changed.agent->last().has_resize_virtual_displays(), "stale fit overrode explicit resize");

    Fixture switching;
    switching.monitor(1920, false);
    check(switching.sessions.dispatch(1, host).stream_id, "initial physical stream");
    switching.sessions.dispatch(1, request());
    check(switching.sessions.dispatch(1, request(1280, true)).messages.empty(), "old physical status during save");
    switching.saved();
    switching.applied(1920);
    check(switching.sessions.dispatch(1, request(1600, true)).messages.empty(), "old physical status after apply");
    switching.sessions.reselect(1);
    check(switching.agent->last().resize_virtual_displays().virtual_displays(0).width_px() == 1600,
          "last fit after physical stream");

    Fixture queued;
    queued.begin();
    auto expect_pending = [&](unsigned width) {
        auto fit = queued.sessions.dispatch(1, request(width, true));
        check(fit.messages.empty() && !fit.reselect && !fit.stream_id, "premature fit reply");
    };
    expect_pending(1280);
    queued.saved();
    expect_pending(1600);
    queued.applied(1920);
    expect_pending(1280);
    auto started = queued.sessions.reselect(1);
    check(started.messages.at(0).display_status().displays_size() == 1, "first layout incomplete");
    check(queued.agent->last().has_resize_virtual_displays(), "fit during initial apply");
    queued.applied(1280);
    check(queued.agent->starts() == 1, "fit keeps original stream");
    queued.monitor(1280, false);
    auto before = queued.agent->sent.size();
    expect_pending(1920);
    expect_pending(1600);
    check(queued.agent->sent.size() == before, "resize while missing");
    queued.monitor(1280, true);
    check(queued.agent->last().resize_virtual_displays().virtual_displays(0).width_px() == 1600,
          "last fit survives missing output");
    expect_pending(1920);
    queued.applied(1600);
    check(queued.agent->last().resize_virtual_displays().virtual_displays(0).width_px() == 1920,
          "fit during an existing resize");
    queued.applied(1920);
    check(queued.sessions.resume(1).messages.at(0).display_status().displays(0).width_px() == 1920,
          "confirmed mode after queued fits");

    Fixture absent;
    absent.begin();
    absent.saved();
    pb::AgentEvent done;
    done.mutable_topology_applied()->add_targets()->set_device_name("virtual");
    absent.sessions.topology_event(done);
    check(absent.sessions.resume(1).messages.at(0).has_error() && absent.agent->last().has_restore_topology(),
          "headless activation without encoder");
}
void faults() {
    pb::ControlMessage host;
    host.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    for (int phase = 0; phase < 3; ++phase) {
        Fixture f;
        f.running();
        f.sessions.dispatch(1, host);
        if (phase == 0)
            f.sessions.ending(1, true, {});
        f.restored();
        if (phase == 1)
            f.sessions.ending(1, true, {});
        f.monitor(1600, false);
        if (phase == 2)
            f.sessions.ending(1, true, {});
        f.sessions.action(2, f.viewer);
        check(f.sessions.dispatch(2, host).stream_id && f.sessions.display_deadline() == Time::max(),
              "restore cannot outlive virtual desktop");
        auto before = f.agent->sent.size();
        f.sessions.expire_displays(Time{} + 60s);
        check(f.agent->sent.size() == before && !exists(f.journal), "stale timeout disturbed physical stream");
    }
    pb::AgentError failure;
    failure.set_code(pb::ERROR_CODE_ENCODER_FAILED);
    for (bool resizing : {true, false}) {
        Fixture f;
        f.running();
        if (resizing)
            f.sessions.dispatch(1, request(1280, true));
        f.sessions.stream_failed(1, failure);
        if (resizing)
            f.applied(1280);
        check(f.agent->last().has_restore_topology() && f.sessions.resume(1).messages.empty(),
              "encoder failure survives resize");
    }
    Fixture saving;
    saving.monitor(1600, false);
    check(saving.sessions.dispatch(1, host).stream_id, "initial physical stream");
    saving.sessions.dispatch(1, request());
    saving.sessions.stream_failed(1, failure);
    pb::AgentEvent refused;
    refused.set_topology_saved(false);
    saving.sessions.topology_event(refused);
    check(saving.sessions.resume(1).reselect && saving.sessions.reselect(1).stream_id,
          "failed save restarts failed physical stream");

    for (bool restart : {false, true}) {
        Fixture f;
        f.begin();
        check(f.sessions.dispatch(1, host).messages.empty(), "accept new choice during save");
        if (restart) {
            f.sessions.console_changed({}, {});
            f.agent = std::make_shared<Commands>();
        } else {
            f.sessions.topology_event(refused);
        }
        f.monitor(1600, false);
        auto reply = f.sessions.resume(1);
        check(reply.messages.empty() && reply.reselect && f.sessions.reselect(1).stream_id,
              "failure of superseded save must not end the session before the first picture");
    }

    for (bool replace : {true, false}) {
        Fixture f;
        f.running();
        if (replace) {
            f.sessions.console_changed({}, {});
            f.agent = std::make_shared<Commands>();
        }
        auto now = arc::Clock::now();
        f.monitor(1600, false);
        auto due = f.sessions.display_deadline();
        f.monitor(1600, false);
        check(due >= now + 5s && due <= arc::Clock::now() + 5s && f.sessions.display_deadline() == due,
              "first missing output starts grace period");
        f.sessions.expire_displays(due - 1ms);
        f.monitor(1920, true);
        f.sessions.expire_displays(due);
        check(f.sessions.display_deadline() == Time::max() &&
              !std::ranges::any_of(f.agent->sent, &pb::AgentCommand::has_restore_topology),
              "transient output loss restored a healthy layout");
        if (replace)
            check(f.sessions.resume(1).stream_id, "replacement resumes after output returns");
    }
    Fixture late(true, true);
    late.restored(false);
    late.sessions.console_changed(late.agent, {});
    check(exists(late.journal), "empty snapshot cannot confirm restore");
    late.monitor(1920, false);
    check(!exists(late.journal), "late physical monitor must clear journal");
    late.sessions.dispatch(1, request());
    check(late.agent->last().has_save_topology(), "new session saves fresh layout");
}
void lookup() {
    arc::test::Temp temp;
    auto journal = temp.root / "display-restore.json";
    auto device = std::make_shared<Device>(journal);
    auto agent = std::make_shared<Commands>();
    pb::AgentReady ready;
    ready.add_monitors()->set_primary(true);
    ready.add_encoders()->set_codec(pb::CODEC_H264);
    pb::ControlMessage settings;
    settings.mutable_stream_settings();
    HostConfig config;
    config.virtual_displays = false;
    device->enabled = true;
    {
        Sessions off(config, temp.root, [&] { return device; });
        off.console_changed(agent, ready);
        check(!device->enabled, "disabled setting must still recover the adapter");
        off.action(1, SignedIn{});
        auto offer = off.dispatch(1, settings).messages.at(0).display_offer();
        check(offer.virtual_display_absence() == pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF &&
              off.dispatch(1, request()).messages.at(0).has_error(), "respect virtual display policy");
        std::ofstream(journal) << "original";
        Sessions leftover(config, temp.root, [&] { return device; });
        leftover.console_changed(agent, ready);
        check(agent->last().has_restore_topology(), "recover journal even with setting disabled");
        pb::AgentEvent done;
        done.set_topology_restored(true);
        leftover.topology_event(done);
    }
    config.virtual_displays = true;
    bool broken = true;
    Sessions sessions(config, temp.root, [&] {
        if (broken)
            throw std::runtime_error("device lookup failed");
        return device;
    });
    sessions.console_changed(agent, ready);
    sessions.action(1, SignedIn{});
    auto offer = sessions.dispatch(1, settings).messages.at(0).display_offer();
    check(offer.modes_size() == 1 && offer.modes(0) == pb::DISPLAY_MODE_HOST_DISPLAYS &&
          offer.virtual_display_absence() == pb::VIRTUAL_DISPLAY_ABSENCE_DRIVER_FAILED, "isolate lookup failure");
    broken = false;
    sessions.dispatch(1, request());
    check(agent->last().has_save_topology() && sessions.adapter() == device->name, "driver installed after startup");
}
void shared_layout() {
    Fixture f;
    auto &host = f.sessions;
    host.action(2, f.viewer);
    auto initial = f.agent->sent.size();
    check(host.dispatch(2, request(1280)).messages.empty() && f.agent->sent.size() == initial,
          "a participant cannot select the desktop before the lead");
    f.running();
    check(host.layout_updates.contains(2), "wake waiting participant");
    auto joined = host.reselect(2);
    check(joined.media && joined.stream_id && joined.messages.at(0).display_status().displays(0).width_px() == 1920 &&
          f.agent->starts() == 1, "participant joins the existing virtual monitor");
    auto before = f.agent->sent.size();
    auto fit = host.dispatch(2, request(1600, true));
    check(fit.messages.at(0).display_status().displays(0).width_px() == 1920 &&
          f.agent->sent.size() == before, "only the lead can resize the shared desktop");

    ipc::VideoFeedback feedback;
    feedback.set_bitrate_kbps(1800);
    joined.feedback(feedback);
    check(f.agent->last().set_bitrate().bitrate_kbps() == 1800, "shared bitrate follows the slower client");
    pb::ControlMessage pause;
    pause.mutable_video_pause()->set_paused(true);
    host.dispatch(1, pause);
    check(!f.agent->last().pause_capture().paused(), "one viewer still needs capture");
    host.dispatch(2, pause);
    check(f.agent->last().pause_capture().paused(), "pause when everyone paused");
    pause.mutable_video_pause()->set_paused(false);
    host.dispatch(2, pause);
    check(f.agent->last().has_request_keyframe() &&
          !f.agent->sent.at(f.agent->sent.size() - 2).pause_capture().paused(), "resume with keyframe");
    host.dispatch(1, pause);
    check(f.agent->last().has_request_keyframe(), "resume needs keyframe even with another viewer");
    feedback.set_paused(true);
    joined.feedback(feedback);
    check(f.agent->last().pause_capture().paused(), "one congested viewer pauses the capture");
    feedback.set_paused(false);
    joined.feedback(feedback);
    check(f.agent->last().has_pause_capture() && !f.agent->last().pause_capture().paused(),
          "congestion cleared");

    auto now = arc::Clock::now();
    pb::EncoderStatistics stats;
    host.statistics(1, stats, now);
    host.statistics(2, stats, now);
    host.media.publish({arc::ipc::Kind::Video, 0, true, 1, 0, 0, 0, std::vector<uint8_t>(5000)});
    for (auto id : {2, 1})
        check(host.statistics(id, stats, now + 500ms)->actual_kbps() == 80, "both clients see one byte count");
    auto incompatible = f.viewer;
    incompatible.client_hello.mutable_codecs(0)->set_max_width(800);
    host.action(3, incompatible);
    auto denied = host.dispatch(3, request());
    check(!denied.media && denied.messages.at(0).error().code() == pb::ERROR_CODE_ENCODER_FAILED,
          "do not replace the lead's codec for another client");
    host.release(3);
    host.action(4, f.viewer);
    auto blocked = host.dispatch(4, request());
    feedback.set_paused(true);
    blocked.feedback(feedback);
    check(f.agent->last().pause_capture().paused(), "new viewer congested");
    host.release(4);
    check(f.agent->last().has_pause_capture() && !f.agent->last().pause_capture().paused(),
          "blocked viewer departure resumes capture");
    host.release(1);
    check(f.agent->starts() == 1 && !f.device->stops &&
          !std::ranges::any_of(f.agent->sent, &pb::AgentCommand::has_stop_stream),
          "keep capture and adapter on lead departure");
    check(!host.layout_updates.contains(2) && !host.resume(2).reselect, "successor keeps the running layout");
    host.dispatch(2, request(1280, true));
    check(f.agent->last().has_resize_virtual_displays(), "successor owns virtual layout");
    f.applied(1280);
    host.release(2);
    check(f.agent->last().has_restore_topology(), "last viewer restores the desktop");
    f.restored();
}

// The followers chose something else. Neither the lead's departure nor its
// return may change the displays that the others are using.
void lead_returns(bool lost) {
    Fixture f;
    auto &host = f.sessions;
    f.running();
    auto second = f.viewer;
    second.start = Time{} + 1s;
    host.action(2, second);
    auto joined = host.dispatch(2, request(1280));
    check(joined.media.has_value(), "participant joined another layout");
    auto topology = [&] {
        return std::ranges::count_if(f.agent->sent, [](auto &command) {
            return command.has_apply_topology() || command.has_resize_virtual_displays() ||
                   command.has_restore_topology() || command.has_start_stream() || command.has_stop_stream();
        });
    };
    auto before = topology();
    host.ending(1, lost, Time{} + 2s);
    check(!host.layout_updates.contains(2) && !host.resume(2).reselect, "successor needs no new selection");
    auto returning = f.viewer;
    returning.method = pb::SignIn::kResumeToken;
    host.action(3, returning);
    check(host.dispatch(3, request()).stream_id == joined.stream_id, "lead returns to its running layout");
    check(topology() == before, "displays and capture stayed unchanged");
    host.ending(3, false, Time{} + 3s);
    host.dispatch(2, request(1280));
    check(f.agent->last().apply_topology().virtual_displays(0).width_px() == 1280, "a new choice still applies");
}
void departure_during_save() {
    Fixture f;
    auto &host = f.sessions;
    f.monitor(1920, false);
    pb::ControlMessage physical;
    physical.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    auto sign_in = [&](ConnectionId id, Time start) {
        auto viewer = f.viewer;
        viewer.start = start;
        host.action(id, viewer);
    };
    host.ending(1, true, Time{} + 1s);
    sign_in(3, Time{} + 3s);
    auto running = host.dispatch(3, physical);
    sign_in(2, Time{} + 2s);
    sign_in(4, Time{});
    check(running.stream_id && host.dispatch(2, physical).stream_id == running.stream_id, "both share the monitor");
    host.dispatch(4, request());
    check(f.agent->last().has_save_topology(), "returning lead changes the displays");
    host.ending(4, false, Time{} + 4s);
    f.saved();
    f.applied(1920);
    check(host.resume(2).reselect.has_value(), "successor replaces the departed lead's layout");
    host.reselect(2);
    f.restored();
    f.monitor(1920, false);
    auto next = host.reselect(2);
    check(next.stream_id && host.reselect(3).stream_id == next.stream_id, "both viewers have a picture again");
}
void repeated_while_missing() {
    Fixture f;
    f.running();
    f.ready.clear_monitors();
    f.sessions.console_changed(f.agent, f.ready);
    auto repeated = f.sessions.dispatch(1, request());
    check(repeated.stream_id && repeated.input_displays.test(0) && repeated.messages.empty(),
          "the stream stays live without an empty status");
    f.monitor(1920, true);
    check(f.sessions.resume(1).messages.at(0).has_display_status(), "the returned output publishes the status");
}

void resume_codec(bool virt, bool dual) {
    Fixture f;
    auto &host = f.sessions;
    auto lead = f.viewer;
    lead.start = Time{} + 1s;
    lead.client_hello.mutable_codecs(0)->set_codec(pb::CODEC_AV1);
    if (dual)
        *lead.client_hello.add_codecs() = f.viewer.client_hello.codecs(0);
    host.ending(1, true, Time{} + 2s);
    host.action(1, lead);
    auto wanted = request();
    if (virt) {
        f.begin();
        f.saved();
        f.applied(1920);
    } else {
        f.monitor(1920, false);
        wanted.Clear();
        wanted.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    }
    f.ready.clear_encoders();
    *f.ready.add_encoders() = lead.client_hello.codecs(0);
    *f.ready.add_encoders() = f.viewer.client_hello.codecs(0);
    host.console_changed(f.agent, f.ready);
    auto first = virt ? host.reselect(1) : host.dispatch(1, wanted);
    check(first.media && first.messages.at(0).display_status().displays(0).codec() == pb::CODEC_AV1,
          "temporary lead starts AV1");
    auto prior = f.viewer;
    prior.method = pb::SignIn::kResumeToken;
    host.action(2, prior);
    auto back = host.dispatch(2, wanted);
    check(back.media && back.stream_id != first.stream_id && f.agent->starts() == 2 &&
          back.messages.at(0).display_status().displays(0).codec() == pb::CODEC_H264,
          "resuming lead needs a compatible encoder");
    check(f.device->starts == unsigned(virt) && !f.device->stops, "codec change preserves topology");
    auto other = host.reselect(1);
    if (dual) {
        const auto &original = first.messages.at(0).display_status().displays(0);
        check(other.media && other.stream_id == back.stream_id, "renegotiate temporary lead as follower");
        const auto &changed = other.messages.at(0).display_status().displays(0);
        check(changed.codec() == pb::CODEC_H264 && !changed.mid().empty() && changed.mid() != original.mid(),
              "follower cannot send H264 on its earlier AV1 track");
    } else {
        check(other.messages.at(0).error().code() == pb::ERROR_CODE_ENCODER_FAILED,
              "incompatible follower cannot change the lead codec");
    }
}

void waiting_lead() {
    Fixture f;
    f.running();
    auto &host = f.sessions;
    for (unsigned id = 2; id <= 4; ++id) {
        auto participant = f.viewer;
        participant.start = Time{} + id * 1s;
        host.action(id, participant);
    }
    // The earliest remaining sign-in is still choosing displays. Two
    // later viewers are watching and must keep the original capture.
    auto joined = host.dispatch(3, request());
    check(joined.media && host.dispatch(4, request()).media, "later viewers joined");
    host.release(1);
    auto before = f.agent->sent.size();
    host.dispatch(3, request(1280, true));
    check(f.agent->sent.size() == before, "watching earlier cannot override sign-in order");
    host.release(3);
    auto back = host.dispatch(2, request());
    check(back.media && back.stream_id == joined.stream_id && f.agent->starts() == 1,
          "reuse the capture across both departures");
    host.dispatch(2, request(1280, true));
    check(f.agent->last().has_resize_virtual_displays(), "earliest remaining sign-in leads");
    f.applied(1280);
    host.release(2);
    host.release(4);
    check(f.agent->last().has_restore_topology(), "last viewer restores the desktop");
    f.restored();
}

struct Choosing : Fixture {
    ServiceResponse joined;
    Choosing() {
        running();
        for (unsigned id = 2; id <= 3; ++id) {
            auto participant = viewer;
            participant.start = Time{} + id * 1s;
            sessions.action(id, participant);
        }
        joined = sessions.dispatch(3, request());
        check(joined.media.has_value(), "later viewer joined");
        sessions.release(1);
    }
    void lose_display() {
        pb::AgentError error;
        error.set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
        error.set_display(0);
        error.set_stream_id(joined.stream_id);
        sessions.stream_failed(3, error);
        check(agent->last().has_restore_topology(), "restore after virtual display loss");
    }
};

void waiting_rate() {
    Choosing f;
    ipc::VideoFeedback feedback;
    feedback.set_bitrate_kbps(40000);
    f.joined.feedback(feedback);
    auto rate = std::ranges::find_if(f.agent->sent.rbegin(), f.agent->sent.rend(),
                                     &pb::AgentCommand::has_set_bitrate);
    check(rate != f.agent->sent.rend() && rate->set_bitrate().bitrate_kbps() == 40000,
          "a lead without video must not cap the watching viewer");
}

enum class Primary { Available, Missing, ViewerLeft, LeftAfterRestore, NoRequest };
void pending_primary(Primary outcome) {
    Choosing f;
    auto &host = f.sessions;
    f.lose_display();
    const bool own = outcome != Primary::NoRequest;
    const bool left = outcome == Primary::ViewerLeft || !own;
    if (own)
        check(!host.dispatch(2, request(1280)).stream_id, "queue virtual selection during restore");
    if (left)
        host.release(3);
    f.restored();
    if (outcome == Primary::Missing) {
        f.ready.clear_monitors();
        host.console_changed(f.agent, f.ready);
    } else {
        f.monitor(1920, false);
    }
    host.layout_updates.clear();
    if (outcome == Primary::LeftAfterRestore) {
        host.release(3);
        check(host.layout_updates.contains(2), "wake the lead on departure without another topology event");
    } else if (left) {
        auto next = host.resume(2);
        check(next.reselect.has_value(), "wake successor when restore finishes");
        if (!own) {
            check(host.reselect(2).stream_id && f.agent->starts() == 2, "inherit primary when still choosing");
            return;
        }
        check(next.reselect->mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY,
              "an inherited primary must not replace the lead's queued virtual selection");
    } else {
        check(host.resume(2).reselect && !host.resume(3).reselect, "lead supersedes pending primary");
        check(!host.reselect(3).stream_id, "stale wake cannot start an obsolete fallback");
    }
    auto before = f.agent->starts();
    host.reselect(2);
    check(f.agent->last().has_save_topology() && f.agent->starts() == before,
          "begin the requested virtual selection directly");
    f.saved();
    check(f.agent->last().apply_topology().virtual_displays(0).width_px() == 1280,
          "keep the requested virtual width");
    f.applied(1280);
    auto active = host.reselect(2);
    check(active.stream_id && active.messages.at(0).display_status().displays(0).width_px() == 1280 &&
          !host.resume(2).reselect, "complete the lead's request exactly once");
}

void departure_during_apply() {
    Fixture f;
    auto &host = f.sessions;
    auto temporary = f.viewer;
    temporary.start = Time{} + 1s;
    host.action(1, temporary);
    f.running();
    host.dispatch(1, request(1600));
    check(f.agent->last().has_apply_topology(), "temporary lead is applying a virtual change");
    auto returning = f.viewer;
    returning.method = pb::SignIn::kResumeToken;
    host.action(2, returning);
    check(host.dispatch(2, request(1280)).messages.empty(), "queue lead request during apply");
    host.release(1);
    f.applied(1600);
    auto next = host.resume(2);
    check(next.reselect && next.reselect->virtual_displays(0).width_px() == 1280,
          "late topology result must not replace the successor's request");
    host.reselect(2);
    check(f.agent->last().has_apply_topology() && f.agent->starts() == 1, "apply the queued size before capture");
    f.applied(1280);
    check(host.reselect(2).stream_id && f.agent->starts() == 2, "resume on requested virtual layout");
}

void restore_while_choosing(bool shortcut, bool early_request) {
    Fixture f;
    f.running();
    auto &host = f.sessions;
    for (unsigned id = 2; id <= 3; ++id) {
        auto participant = f.viewer;
        participant.start = Time{} + id * 1s;
        host.action(id, participant);
    }
    pb::ControlMessage settings;
    auto video = settings.mutable_stream_settings();
    video->set_frame_rate_limit(30);
    video->set_bandwidth_mode(pb::BANDWIDTH_MODE_FIXED);
    video->set_bandwidth_kbps(8000);
    host.dispatch(2, settings);
    video->set_frame_rate_limit(55);
    video->set_bandwidth_kbps(1300);
    host.dispatch(3, settings);
    auto joined = host.dispatch(3, request());
    check(joined.media.has_value(), "later viewer joined");
    host.release(1);
    if (shortcut) {
        pb::AgentEvent event;
        event.set_local_restore_requested(true);
        host.topology_event(event);
    } else {
        pb::AgentError error;
        error.set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
        error.set_display(0);
        error.set_stream_id(joined.stream_id);
        host.stream_failed(3, error);
    }
    check(f.agent->last().has_restore_topology(), "restore after virtual display loss");
    f.restored();
    f.monitor(1920, false);
    pb::ControlMessage physical;
    physical.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    ServiceResponse lead, restored;
    if (early_request) {
        lead = host.dispatch(2, physical);
        check(lead.media && host.layout_updates.contains(3), "lead starts directly after restore");
        restored = host.reselect(3);
    } else {
        check(host.resume(3).reselect.has_value(), "current viewer must complete the restoration");
        restored = host.reselect(3);
    }
    check(restored.stream_id && !restored.media && f.agent->starts() == 2 &&
          restored.messages.at(0).display_status().mode() == pb::DISPLAY_MODE_HOST_DISPLAYS,
          "current viewer resumes on the physical monitor");
    auto start = std::ranges::find_if(f.agent->sent.rbegin(), f.agent->sent.rend(),
                                      &pb::AgentCommand::has_start_stream);
    auto &encoder = start->start_stream().encoder();
    check(encoder.frame_rate_limit() == 30, "recovery uses the lead's frame rate");
    check(encoder.bitrate_kbps() == (early_request ? 8000 : 1300), "budget only starting viewers");
    check(!host.resume(3).reselect, "consume the pending selection once");
    if (!early_request)
        lead = host.dispatch(2, physical);
    check(lead.media && lead.stream_id == restored.stream_id && f.agent->starts() == 2,
          "earlier sign-in reclaims the physical stream");
    host.dispatch(2, request());
    check(f.agent->last().has_save_topology(), "earlier sign-in can select a new layout");
}

void resume_during_restore() {
    Fixture f;
    auto &host = f.sessions;
    auto temporary = f.viewer;
    temporary.start = Time{} + 1s;
    host.action(1, temporary);
    f.running();
    pb::ControlMessage physical;
    physical.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    host.dispatch(1, physical);
    check(f.agent->last().has_restore_topology(), "restore in progress");
    host.dispatch(1, physical);
    auto returning = f.viewer;
    returning.method = pb::SignIn::kResumeToken;
    host.action(2, returning);
    check(!host.dispatch(2, physical).stream_id, "lead returns during restoration");
    f.restored();
    f.monitor(1920, false);
    check(host.resume(2).reselect && !host.resume(1).reselect, "returning lead directs recovery");
    auto restored = host.reselect(2);
    check(restored.stream_id && host.layout_updates.contains(1), "wake the previous owner after lead change");
    check(host.reselect(1).stream_id == restored.stream_id, "previous owner follows restored stream");
}

void resume_lead(bool virt, bool within_window) {
    Fixture f;
    auto &host = f.sessions;
    auto wanted = request();
    if (virt) {
        f.running();
    } else {
        f.monitor(1920, false);
        wanted.Clear();
        wanted.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        check(host.dispatch(1, wanted).stream_id, "initial physical capture");
    }
    auto second = f.viewer;
    second.start = Time{} + 1s;
    host.action(2, second);
    auto joined = host.dispatch(2, wanted);
    check(joined.media.has_value(), "participant joined");
    auto lost = Time{} + 2s;
    host.ending(1, true, lost);
    host.expire_displays(lost + (within_window ? 60s : 61s));
    // The sign-in layer returns the original start only for a valid
    // grant. After expiry the client needs a fresh authenticated login.
    auto returning = f.viewer;
    returning.method = within_window ? pb::SignIn::kResumeToken : pb::SignIn::kPairedDevice;
    returning.start = within_window ? Time{} : lost + 61s;
    host.action(3, returning);
    pb::ControlMessage settings;
    settings.mutable_stream_settings()->set_frame_rate_limit(30);
    host.dispatch(3, settings);
    auto back = host.dispatch(3, wanted);
    check(back.media && back.stream_id == joined.stream_id && f.agent->starts() == 1,
          "return reused the running stream");
    settings.mutable_stream_settings()->set_frame_rate_limit(42);
    host.dispatch(3, settings);
    check((f.agent->last().has_frame_rate_limit() && f.agent->last().frame_rate_limit() == 42) == within_window,
          "only a valid resume regains the frame rate");
    if (virt) {
        host.dispatch(3, request(1280, true));
        check(f.agent->last().has_resize_virtual_displays() == within_window, "virtual layout ownership on resume");
        if (within_window)
            f.applied(1280);
    } else {
        auto other = f.ready.add_monitors();
        other->set_device_name("second");
        other->set_index(1);
        other->set_width_px(1280);
        other->set_height_px(720);
        host.console_changed(f.agent, f.ready);
        wanted.mutable_display_request()->add_host_monitor_indexes(1);
        auto chosen = host.dispatch(3, wanted);
        check(chosen.messages.at(0).display_status().displays(0).monitor_index() == (within_window ? 1 : 0),
              "physical layout ownership on resume");
    }
}

int main() try {
    startup_log();
    capture_first_log();
    ownership();
    for (bool virt : {false, true})
        for (bool dual : {false, true})
            resume_codec(virt, dual);
    for (bool shortcut : {false, true})
        for (bool early : {false, true})
            restore_while_choosing(shortcut, early);
    resume_during_restore();
    for (auto outcome : {Primary::Available, Primary::ViewerLeft, Primary::LeftAfterRestore,
                         Primary::Missing, Primary::NoRequest})
        pending_primary(outcome);
    departure_during_apply();
    departure_during_save();
    repeated_while_missing();
    for (bool lost : {false, true})
        lead_returns(lost);
    waiting_rate();
    waiting_lead();
    shared_layout();
    for (bool virt : {false, true})
        for (bool resumed : {false, true})
            resume_lead(virt, resumed);
    fallback(true);
    fallback(false);
    changes();
    interruptions();
    lifecycle();
    faults();
    lookup();
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
