// SPDX-License-Identifier: MPL-2.0
#include "arc_stream.h"
#include "temp.hpp"
#include "sharing_client.hpp"
#include <rtc/rtc.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace std::chrono_literals;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("direct client lifecycle assertion");
}
struct State {
    std::string frame;
    ArcStream *resume;
    std::string replacement;
    std::string_view mode;
    std::atomic_uint delivered{0};
    std::atomic_bool invalid{false};
};

void receive(void *context, uint32_t display, uint32_t codec, bool key, uint64_t time, const uint8_t *bytes,
             size_t count) {
    auto &state = *static_cast<State *>(context);
    // The codec tests send a full train on the first track before retirement.
    if (state.mode.starts_with("live-codec") && codec == 1 && time > 100000) {
        if (display != 0 || !key || std::string_view(reinterpret_cast<const char *>(bytes), count) != state.frame)
            state.invalid = true;
        return;
    }
    bool switched = state.delivered == 1 && !state.replacement.empty();
    auto expected = state.resume || switched || state.mode == "live-status" || state.mode == "live-select" ||
                            state.mode == "live-reoffer"
                        ? 0u : state.delivered % 2;
    auto format = switched && state.mode.starts_with("live-codec") ? 3u : 1u;
    if (display != expected || codec != format || !key || time != 100000 * (state.delivered + 1) ||
        std::string_view(reinterpret_cast<const char *>(bytes), count) != (switched ? state.replacement : state.frame))
        state.invalid = true;
    ++state.delivered;
    if (state.resume) {
        if (state.delivered == 3)
            arc_stream_stop(state.resume);
        else
            arc_stream_request_keyframe(state.resume, display);
    }
}

void run(uint16_t port, const char *pin, const char *path, const char *frame, std::string_view mode) {
    struct Events {
        arc::test::SharingClient sharing;
        std::string sequence, error;
        std::string_view mode, pin;
        bool select(bool fit) {
            ArcVirtualDisplay displays[]{{{fit ? 333u : 320u, 192, 60000, 125}, 0, 0},
                                         {{1920, 1080, 120000, 150}, -1920, 0}};
            ArcVirtualSize anticipated{1920, 1080, 120000, 150};
            return !arc_stream_virtual_displays(session, displays, 2, nullptr, 0, false, false) &&
                   arc_stream_virtual_displays(session, displays, 1, &anticipated, 1, true, fit);
        }
        ArcStream *session = nullptr;
        bool valid = true;
        size_t monitors;
        std::atomic_uint layouts{0};
        std::atomic_uint mic_changes{0}, console_results{0};
        std::atomic_uint ownership_changes{0};
        std::atomic_uint arrivals{0}, rumbles{0}, stops{0};
        std::atomic_bool granted{false};
        std::atomic_uint locks{0}, hints{0};
        std::atomic_uint members{0}, logs{0}, updates{0}, reports{0};
        unsigned cursor_count = 0, warning_count = 0, offers = 0;
        std::atomic_bool refused{false};
    } events;
    const bool failure = mode.starts_with("display-");
    const bool restart = mode.starts_with("agent-");
    const bool live = mode.starts_with("live-");
    const bool wake = mode.starts_with("agent-wake");
    const bool running = mode == "agent-running" || wake;
    events.monitors = mode == "live-sparse" ? 3 : mode == "interactive" || failure || mode == "live-select" ? 2 : 1;
    events.pin = pin;
    events.mode = mode;
    const bool prompt = mode.starts_with("auth-");
    const bool compare = mode == "auth-account" || mode == "auth-swap" || mode == "auth-cancel";
    ArcSignInCallbacks sign_in{
        &events,
        [](void *p, const ArcHostKey *key) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += "K";
            state.valid &= state.pin == key->fingerprint && *key->display && *key->short_id &&
                           !arc_stream_confirm_key(state.session, std::string(64, '0').c_str()) &&
                           !arc_stream_sign_in_paired(state.session);
            if (state.mode == "auth-cancel") {
                arc_stream_stop(state.session);
                return;
            }
            state.valid &= arc_stream_confirm_key(state.session, key->fingerprint) &&
                           !arc_stream_confirm_key(state.session, key->fingerprint);
        },
        [](void *p, const ArcHostKey *key, const char *name, bool mac, const ArcSignInOption *options,
           size_t count) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += "Q";
            state.valid &= !mac && std::string_view(name) == "Test Host" && state.pin == key->fingerprint;
            if (state.mode == "auth-account") {
                state.valid &= count == 2 && options[0] == ARC_HOST_ACCOUNT &&
                               options[1] == ARC_PAIRED_DEVICE &&
                               !arc_stream_sign_in_attended(state.session, "Guest", true);
                state.valid &= arc_stream_sign_in(state.session, "demo", "incorrect", true);
            } else if (state.mode == "auth-approval") {
                state.valid &= count == 1 && options[0] == ARC_ATTENDED_APPROVAL &&
                               !arc_stream_sign_in_paired(state.session);
                state.valid &= arc_stream_sign_in_attended(state.session, "Guest", true);
            } else {
                state.valid &= count == 1 && options[0] == ARC_PAIRED_DEVICE;
                state.valid &= arc_stream_sign_in_paired(state.session);
            }
            state.valid &= !arc_stream_sign_in_paired(state.session);
        },
        [](void *p) { static_cast<Events *>(p)->sequence += "W"; },
        [](void *p, ArcSignInFailure code, const char *reason, uint32_t retry) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += "F";
            state.valid &= retry == 0 && *reason;
            if (state.mode == "auth-account") {
                state.valid &= code == ARC_WRONG_CREDENTIALS && std::string_view(reason) == "Wrong password";
                state.valid &= arc_stream_sign_in(state.session, "demo", "fixture", true);
            } else {
                state.valid &= code == ARC_DECLINED;
                state.valid &= arc_stream_sign_in_attended(state.session, "Guest", true);
            }
        }};

    ArcStreamCallbacks callbacks{
        &events,
        [](void *p) { static_cast<Events *>(p)->sequence += "C"; },
        [](void *p, const ArcLogin *login) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= login->renewed_offer == (state.offers++ != 0);
            state.sequence += login->renewed_offer ? "O" : "S";
            state.valid &= std::string_view(login->account) == "Test" && login->adapter_count == 1 &&
                           std::string_view(login->adapters[0]) == "00:1a:2b:3c:4d:ef" &&
                           login->monitor_count == (state.mode == "agent-empty" && !login->renewed_offer ? 0 : state.monitors) &&
                           (!login->monitor_count || login->monitors[0].x == -320) &&
                           login->pen_input && login->touch_input;
            if (state.mode.starts_with("agent-offer-"))
                state.valid &= state.reports == 1;
            if (state.mode == "agent-empty") {
                if (login->monitor_count)
                    state.valid &= arc_stream_host_displays(state.session, &login->monitors[0].index, 1);
            } else if (state.mode == "live-reoffer" && login->renewed_offer) {
                state.valid &= login->monitors[0].index == 12 && state.reports == 1;
                state.valid &= !arc_stream_pointer(state.session, 0, 10, 20);
                state.valid &= arc_stream_host_displays(state.session, &login->monitors[0].index, 1);
            } else if (state.mode == "live-sparse") {
                uint32_t ids[]{7, 12, 16};
                state.valid &= arc_stream_host_displays(state.session, ids, 3);
            } else if (state.mode.starts_with("agent-") || state.mode.starts_with("live-"))
                state.valid &= arc_stream_host_displays(state.session, nullptr, 0);
            if (state.mode.starts_with("display-")) {
                uint32_t ids[]{7, 12};
                bool one = state.mode == "display-only" || state.mode == "display-late";
                state.valid &= arc_stream_host_displays(state.session, ids, one ? 0 : 2);
            }
            if (state.mode == "auth-account") {
                state.valid &= login->max_virtual_displays == 1 && login->keeps_after_disconnect &&
                               login->max_width == 4096 && login->max_height == 2160 &&
                               login->default_scale_percent == 125;
                state.valid &= state.select(false);
            } else
                state.valid &= login->absence == ARC_VIRTUAL_TURNED_OFF;
        },
        [](void *p, const ArcLayout *layout) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += "L";
            const bool sparse = state.mode == "live-sparse";
            const bool changed = state.mode == "live-status" && state.layouts == 3;
            const bool added = state.mode == "live-status" && state.layouts == 2;
            const bool shifted = sparse && state.layouts == 1;
            const bool replaced = state.mode == "live-reoffer" && state.layouts == 1;
            const bool selecting = state.mode == "live-select";
            const bool second = state.mode == "display-first" || state.mode == "display-duplicate" ||
                                (selecting && state.layouts > 0);
            const bool av1 = state.mode.starts_with("live-codec") && state.layouts == 1;
            const auto &screen = layout->displays[0];
            size_t count = sparse && !shifted ? 2 : state.mode == "interactive" ? 1 + state.layouts % 2 : 1;
            state.valid &= layout->display_count == count && screen.codec == (av1 ? 3u : 1u) &&
                           screen.display == 0 && screen.monitor_index == (shifted ? 16u : second || changed || replaced ? 12u : 7u) &&
                           layout->monitor_count == (added ? 2 : state.monitors) &&
                           layout->monitors[0].index == (changed || replaced ? 12u : 7u) &&
                           std::string_view(layout->notice) ==
                               (changed ? "Monitor removed, showing second panel" : "Fixture layout");
            if (state.mode == "live-status") {
                state.valid &= screen.refresh_mhz == (changed || added ? 120000u : 60000u);
                state.valid &= screen.width == (changed ? 640u : 320u) && screen.height == (changed ? 384u : 192u);
            }
            if (state.mode == "agent-running" || state.mode.starts_with("agent-wake"))
                state.valid &= screen.width == (state.layouts ? 640u : 320u) &&
                               screen.height == (state.layouts ? 384u : 192u);
            if (layout->display_count == 2)
                state.valid &= layout->displays[1].monitor_index == (sparse ? 16u : 12u) &&
                               layout->displays[1].display == 1;
            state.valid &= layout->virtual_displays == (state.mode == "auth-account") &&
                           layout->displays[0].is_virtual == layout->virtual_displays;
            if (state.mode == "auth-account" && state.layouts == 0)
                state.valid &= state.select(true);
            ++state.layouts;
        },
        [](void *p, const ArcAudioEndpoint *endpoints, size_t count, const ArcMicrophoneCable *cable) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += "A";
            state.valid &= count == 1 && std::string_view(endpoints[0].id) == "speaker-1" &&
                           endpoints[0].is_default && cable &&
                           std::string_view(cable->capture_name) == "Cable out";
        },
        [](void *p, bool granted) {
            auto &state = *static_cast<Events *>(p);
            state.granted = granted;
            ++state.ownership_changes;
        },
        [](void *p, bool caps, bool num, bool scroll) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= caps && !num && scroll;
            ++state.locks;
        },
        [](void *p, bool capture, bool confined, bool hidden, bool fullscreen) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= capture && confined && !hidden && fullscreen;
            ++state.hints;
        },
        [](void *p, uint32_t index, bool attached, ArcGamepadKind kind, const char *why) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= index == 3 && attached && kind == ARC_GAMEPAD_XBOX && !*why;
            ++state.arrivals;
        },
        [](void *p, const ArcGamepadFeedback *feedback) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= feedback->index == 3;
            if (feedback->low_frequency) {
                state.valid &= feedback->low_frequency == 65535 && feedback->high_frequency == 211 &&
                               feedback->left_trigger == 19 && feedback->right_trigger == 23 &&
                               feedback->has_light && feedback->light == 0x5020a0;
                ++state.rumbles;
            } else {
                state.valid &= !feedback->has_light && !feedback->high_frequency && !feedback->left_trigger &&
                               !feedback->right_trigger;
                ++state.stops;
            }
        },
        [](void *p, bool sending) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += sending ? "M" : "m";
            ++state.mic_changes;
        },
        [](void *p, const char *reason) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= std::string_view(reason) == "No cable";
            state.sequence += "U";
            state.refused = true;
        },
        [](void *p, uint32_t attempt, const char *reason) {
            auto &state = *static_cast<Events *>(p);
            state.sequence += "R";
            state.valid &= attempt > 0 && *reason;
        },
        [](void *p, ArcSessionEnd end, const char *error, const ArcHostKey *old, const ArcHostKey *key) {
            auto &state = *static_cast<Events *>(p);
            if (end == ARC_HOST_KEY_CHANGED) {
                state.valid &= old && key && state.pin == old->fingerprint && state.pin != key->fingerprint &&
                               *old->display && *key->display &&
                               !arc_stream_confirm_key(state.session, key->fingerprint);
            } else {
                state.valid &= !old && !key;
            }
            if (error) {
                auto expected = state.mode.starts_with("display-") ? ARC_SESSION_FAILED
                                : state.mode == "auth-swap" || state.mode == "changed-resume"
                                    ? ARC_HOST_KEY_CHANGED
                                : state.mode == "restarted" ? ARC_HOST_RESTARTED
                                                            : ARC_CONNECTION_LOST;
                state.valid &= end == expected;
            } else
                state.valid &= end == ARC_DISCONNECTED;
            state.sequence += "E";
            if (error)
                state.error = error;
        },
        [](void *p, const ArcSharingEvent *event) { static_cast<Events *>(p)->sharing.event(*event); },
        [](void *p, const ArcParticipant *people, size_t count) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= count == 4 && people[0].owns_input && people[0].role == ARC_OWNER &&
                           people[1].id == 2 && people[1].is_you && people[1].role == ARC_VIEWER &&
                           std::string_view(people[2].name) == "Guest 3" &&
                           std::string_view(people[3].device_name) == "Screen";
            ++state.members;
        },
        [](void *p, uint32_t id, uint32_t display, uint32_t x, uint32_t y, bool visible) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= id == 3 && !display && x == 37 && y == 100 && visible;
            ++state.updates;
        },
        [](void *p, uint64_t hash, const ArcCursorShape *image) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= hash == 42 && (state.cursor_count == 0) == bool(image);
            if (image)
                state.valid &= image->width == 1 && image->height == 1 && image->scale_percent == 125 &&
                               image->argb[3] == 'd' && image->mask_size == 1 && image->mask[0] == 'x';
            ++state.cursor_count;
            ++state.updates;
        },
        [](void *p, uint32_t display, uint32_t x, uint32_t y, bool visible) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= !display && x == 555 && !y && !visible;
            ++state.updates;
        },
        [](void *p, const char *name, uint64_t size, const uint8_t *data, size_t count) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= std::string_view(name) == "arc-host.log" && size == 100 &&
                           std::string_view(reinterpret_cast<const char *>(data), count) == "tail";
            ++state.logs;
        },
        [](void *p, ArcEndReason reason, uint32_t seconds, bool withdrawn) {
            auto &state = *static_cast<Events *>(p);
            state.valid &=
                seconds == 30 && (state.warning_count == 0 ? reason == ARC_IDLE_TIMEOUT && !withdrawn
                                                           : reason == ARC_TIME_LIMIT && withdrawn);
            ++state.warning_count;
            ++state.updates;
        },
        [](void *p, const ArcStreamReport *report) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= !report->display && report->encoded_frames == 60 && report->sent_kbps == 18000 &&
                           report->round_trip_us == 35000 && report->loss_fraction == .125f &&
                           report->received_fps > 0 && report->received_kbps > 0 && report->route &&
                           !report->route->relayed && std::string_view(report->route->protocol) == "udp" &&
                           *report->route->remote_address;
            ++state.updates;
        },
        [](void *p, bool) { static_cast<Events *>(p)->valid = false; },
        [](void *p, const char *message) {
            auto &state = *static_cast<Events *>(p);
            std::string_view expected = "Log unavailable";
            bool awake = state.mode.starts_with("agent-wake") && state.reports == 1;
            if (state.mode == "live-select")
                expected = "Selection refused";
            else if (state.mode.starts_with("display-") || state.mode == "live-sparse" || state.mode == "live-reoffer")
                expected = "Encoder failed";
            else if (state.mode == "agent-offer-monitors" || (awake && state.mode == "agent-wake"))
                expected = "No monitors";
            else if (state.mode == "agent-offer-encoder" || awake)
                expected = "No encoder";
            else if (state.mode == "agent-start" || state.mode == "agent-running" ||
                     state.mode.starts_with("agent-wake") || state.mode == "live-codec")
                expected = "Restarting agent";
            else if (state.mode.starts_with("agent-"))
                expected = "No agent";
            state.valid &= std::string_view(message) == expected;
            if (!awake && (state.mode.starts_with("agent-") || state.mode == "live-codec")) {
                uint32_t stale[]{'x'};
                state.valid &= !arc_stream_key(state.session, 5, true) && !arc_stream_text(state.session, stale, 1);
            }
            ++state.reports;
        },
        [](void *p, bool signed_in, const char *message) {
            auto &state = *static_cast<Events *>(p);
            state.valid &= signed_in && std::string_view(message) == "Unlocked";
            ++state.console_results;
        }};
    ArcDecoderFormat codecs[]{{1, ARC_420_8}, {2, ARC_420_8}, {3, ARC_420_8}};
    ArcStreamProfile profile{"Native client",
                             0,
                             ARC_420_8,
                             2,
                             codecs,
                             3,
                             nullptr,
                             0,
                             ARC_KEY_MAC,
                             prompt ? &sign_in : nullptr,
                             mode == "auth-account" || failure || restart || live};
    auto create = [&] {
        return std::unique_ptr<ArcStream, decltype(&arc_stream_destroy)>(
            arc_stream_create(&profile, &callbacks), arc_stream_destroy);
    };
    auto canceled = create();
    check(bool(canceled));
    arc_stream_stop(canceled.get());
    check(!arc_stream_run_direct(canceled.get(), "127.0.0.1", port, pin, path));
    check(events.sequence == "CE" && events.error.empty());
    events.sequence.clear();
    auto owner = create();
    auto session = owner.get();
    events.session = session;
    check(!arc_stream_sign_in_paired(session));
    check(!arc_stream_console_sign_in(session, "Fixture", "sample"));
    check(session && arc_stream_id(session) != arc_stream_id(canceled.get()));
    bool sharing = mode == "sharing", viewer = mode == "status";
    if (sharing)
        events.sharing.prepare(session);
    bool single = mode == "auth-approval" || mode == "auth-pair" || failure || restart || live;
    State state{arc::test::read(frame),
                mode == "interactive" || sharing || viewer || single ? nullptr : session,
                {}, mode};
    if (running || mode == "live-status" || mode.starts_with("live-codec"))
        state.replacement = arc::test::read(std::filesystem::path(frame).parent_path() /
                                           (mode.starts_with("live-codec") ? "frame.av1" : "frame-640x384.h264"));
    check(!arc_stream_key(session, 4, true));
    if (mode == "interactive") {
        ArcKeyRemap remap{7, 1};
        uint16_t target[]{6};
        ArcKeyboardSettings options{ARC_KEY_MAC, true, true};
        check(arc_stream_keyboard(session, options, &remap, 1, {target, 1}));
        check(!arc_stream_keyboard(session, options, &remap, 1, {nullptr, 0}));
        check(!arc_stream_keyboard(session, options, nullptr, 0, {target, 1}));
        check(arc_stream_video_settings(session, ARC_RATE_FIXED, 12000, ARC_SHARPNESS, 60));
        check(arc_stream_audio_settings(session, true, true, "speaker-1", 0, true));
    }
    auto id = arc_stream_id(session);
    arc_client_set_video_sink(id, receive, &state);
    auto worker = std::async(std::launch::async, [&] {
        return arc_stream_run_direct(session, "127.0.0.1", port, compare ? nullptr : pin, path);
    });
    struct Stop {
        ArcStream *session;
        ~Stop() { arc_stream_stop(session); }
    } stop{session};
    if (mode != "interactive" && !sharing && !viewer && !single) {
        check(worker.wait_for(8s) == std::future_status::ready);
        auto error = worker.get();
        if (mode == "auth-cancel" || mode == "auth-swap") {
            check(events.valid && !state.delivered && !arc_stream_sign_in_paired(session));
            if (mode == "auth-cancel")
                check(!error && events.sequence == "CKE");
            else
                check(error && events.error == "device key changed" && events.sequence == "CKE");
            return;
        }
        if (mode == "resume" || mode == "auth-account") {
            check(!error && !state.invalid && state.delivered == 3);
            auto stats = arc_stream_feedback_stats(session);
            check(stats.keyframe_requests.accepted >= 2 && !stats.keyframe_requests.rejected);
            check(events.ownership_changes == 3 && !events.granted && events.locks == 3 && events.hints == 3);
            check(events.valid && events.sequence == (prompt ? "CKQFSALLRALRALE" : "CSALRALRALE") &&
                  events.error.empty());
            return;
        }
        auto expected = mode == "changed-resume" ? "device key changed"
                        : mode == "restarted"    ? "host restarted during resume"
                                                 : "session resume refused";
        check(error && std::string_view(error) == expected && !state.invalid && state.delivered == 1);
        check(events.valid && events.sequence == "CSALRE" && events.error == expected);
        return;
    }
    auto deadline = std::chrono::steady_clock::now() + 8s;
    // The client accepts positions shortly after it has handed the picture
    // over, so the first position on a new picture belongs in the condition.
    auto wait = [&](auto ready) {
        while (!ready()) {
            if (worker.wait_for(1ms) == std::future_status::ready) {
                auto error = worker.get();
                throw std::runtime_error(error ? error : "early disconnect");
            }
            check(std::chrono::steady_clock::now() < deadline);
        }
    };
    if (live) {
        wait([&] { return state.delivered == 1 && arc_stream_key(session, 4, true); });
        if (mode == "live-reoffer") {
            wait([&] {
                return state.delivered == 2 && events.layouts == 2 && arc_stream_pointer(session, 0, 70, 80);
            });
        } else if (mode == "live-select") {
            uint32_t next = 12, refused = 7;
            check(arc_stream_host_displays(session, &next, 1));
            wait([&] {
                return events.layouts == 2 && state.delivered == 2 && arc_stream_button(session, 0, 50, 60, 1, true);
            });
            check(arc_stream_host_displays(session, &refused, 1));
            wait([&] { return events.layouts == 3 && events.reports == 1 && state.delivered == 3; });
            check(arc_stream_button(session, 0, 50, 60, 1, false));
            check(arc_stream_pointer(session, 0, 70, 80));
        } else if (mode == "live-sparse") {
            arc_stream_request_keyframe(session, 0);
            wait([&] { return state.delivered == 2; });
            arc_stream_request_keyframe(session, 1);
            wait([&] { return events.locks == 2; });
            check(arc_stream_pointer(session, 1, 50, 60));
            check(arc_stream_video_paused(session, 1, true));
            wait([&] { return events.locks == 3; });
            check(arc_stream_video_paused(session, 1, false));
            wait([&] {
                return events.layouts == 2 && state.delivered == 3 && arc_stream_pointer(session, 0, 70, 80);
            });
        } else if (mode.starts_with("live-codec")) {
            auto audio = [&](float sign) {
                std::array<float, 960> stereo;
                wait([&] {
                    return arc_client_read_audio(id, stereo.data(), stereo.size() / 2, 2) == 480 &&
                           std::ranges::any_of(stereo, [&](float value) { return value * sign > 0.05f; });
                });
            };
            audio(1);
            bool restart_agent = mode == "live-codec";
            wait([&] { return arc_stream_button(session, 0, 50, 60, 1, true); });
            wait([&] { return state.delivered == 2 && events.layouts == 2 && events.reports == unsigned(restart_agent); });
            audio(-1);
            if (restart_agent)
                wait([&] { return arc_stream_key(session, 4, true); });
            else
                check(arc_stream_button(session, 0, 50, 60, 1, false));
        } else
            wait([&] { return state.delivered == 2 && events.layouts == 4; });
        check(arc_stream_key(session, 4, false));
        check(arc_stream_video_settings(session, ARC_RATE_AUTOMATIC, 0, ARC_SMOOTHNESS, 30));
        wait([&] { return events.locks == (mode == "live-sparse" ? 4u : 2u); });
        arc_stream_stop(session);
        check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
        check(events.valid && !state.invalid && events.offers == (mode == "live-reoffer" ? 2u : 1u) && events.error.empty());
        return;
    }
    if (restart) {
        if (running) {
            wait([&] { return state.delivered == 1 && arc_stream_key(session, 4, true); });
            wait([&] { return arc_stream_button(session, 0, 50, 60, 1, true); });
        }
        auto reports = wake ? 2u : mode == "agent-empty" ? 0u : 1u;
        wait([&] { return events.reports == reports; });
        if (wake) {
            ArcTouchContact finger{0, 20, 30, 2};
            check(!arc_stream_pointer(session, 0, 10, 20));
            check(!arc_stream_pen(session, {0, 120, 255, 1024, 270, -3, 9, true, false, true}));
            check(!arc_stream_touch(session, &finger, 1));
            check(arc_stream_key(session, 4, true) && arc_stream_key(session, 4, false));
            uint32_t fresh[]{0x754c};
            check(arc_stream_text(session, fresh, 1));
        }
        if (mode == "agent-start") {
            check(arc_stream_video_paused(session, 0, true));
            wait([&] { return events.layouts == 2; });
            check(arc_stream_video_paused(session, 0, false));
        }
        wait([&] { return state.delivered == (running ? 2u : 1u) && arc_stream_key(session, 4, true); });
        check(arc_stream_key(session, 4, false));
        wait([&] { return events.locks == 2; });
        arc_stream_stop(session);
        check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
        check(events.valid && !state.invalid && events.reports == reports && events.error.empty() &&
              events.offers == (mode == "agent-empty" || mode == "agent-reoffer" ? 2u : 1u) &&
              events.layouts == (running || mode == "agent-start" ? 2u : 1u));
        return;
    }
    if (failure) {
        if (mode == "display-only" || mode == "display-both" || mode == "display-refused" ||
            mode == "display-unnamed") {
            check(worker.wait_for(2s) == std::future_status::ready);
            auto error = worker.get();
            check(error && events.valid && !state.delivered && events.error == error &&
                  events.reports == (mode == "display-both" ? 1u : 0u) &&
                  events.error == (mode == "display-both" ? "Monitor removed"
                                   : mode == "display-refused" ? "Request refused" : "Encoder failed"));
            return;
        }
        wait([&] { return state.delivered == 1 && arc_stream_pointer(session, 0, 50, 60); });
        check(!arc_stream_pointer(session, 1, 50, 60));
        arc_stream_request_keyframe(session, 0);
        wait([&] { return events.locks == 2; });
        if (mode == "display-late") {
            check(arc_stream_key(session, 4, true));
            check(arc_stream_button(session, 0, 50, 60, 1, true));
        }
        check(arc_stream_video_paused(session, 0, true));
        wait([&] { return events.reports == (mode == "display-duplicate" ? 2u : 1u); });
        if (mode == "display-late") {
            // Held input must be releasable while the display is unavailable.
            check(arc_stream_key(session, 4, false));
            check(arc_stream_button(session, 0, 50, 60, 1, false));
            check(arc_stream_pen_leave(session, 0));
            check(arc_stream_touch(session, nullptr, 0));
            check(arc_stream_key(session, 5, true));
            check(arc_stream_key(session, 5, false));
            uint32_t text[]{0x754c};
            check(arc_stream_text(session, text, 1));
            check(arc_stream_release_input(session));
        }
        uint32_t monitor = mode == "display-first" || mode == "display-duplicate" ? 7 : 12;
        check(arc_stream_host_displays(session, &monitor, 1));
        wait([&] { return events.locks == 3; });
        arc_stream_stop(session);
        check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
        check(events.valid && !state.invalid && events.layouts == 1 && events.updates == 1 && events.error.empty());
        return;
    }
    if (single) {
        wait([&] { return state.delivered == 1; });
        check(!arc_stream_sign_in_paired(session) && !events.granted);
        arc_stream_stop(session);
        check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
        check(events.valid && events.error.empty() && !state.invalid &&
              events.sequence == (mode == "auth-pair" ? "CQSALE" : "CQWFWSALE"));
        return;
    }
    if (viewer) {
        wait([&] {
            return state.delivered == 1 && events.members == 1 && arc_stream_pointer(session, 0, 37, 65535);
        });
        check(!arc_stream_key(session, 4, true) && !arc_stream_request_host_log(session));
        wait([&] { return events.updates == 7; });
        check(arc_stream_pointer_left(session, 0));
        wait([&] { return events.locks == 2; });
        arc_stream_stop(session);
        check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
        check(events.valid && events.logs == 0 && !events.granted && !state.invalid &&
              events.cursor_count == 2 && events.warning_count == 2 && events.updates == 7);
        return;
    }
    if (sharing) {
        wait([&] { return state.delivered == 1 && events.sharing.progress && events.locks == 2; });
        check(arc_stream_request_host_log(session));
        wait([&] { return events.logs == 1 && events.reports == 1; });
        arc_stream_observe(session, true);
        check(!arc_stream_get_clipboard(session));
        wait([&] { return events.sharing.aborted && events.ownership_changes == 2; });
        arc_stream_stop(session);
        check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
        check(!events.granted && events.valid && !state.invalid && events.sharing.verify());
        return;
    }
    wait([&] { return state.delivered == 1 && arc_stream_key(session, 4, true); });
    check(arc_stream_video_settings(session, ARC_RATE_AUTOMATIC, 0, ARC_SMOOTHNESS, 30));
    check(arc_stream_key(session, 4, false));
    wait([&] { return arc_stream_pointer(session, 0, 123, 456); });
    check(arc_stream_button(session, 0, 123, 456, 1, true));
    check(arc_stream_button(session, 0, 123, 456, 1, false));
    check(arc_stream_release_input(session));
    std::array<float, 960> stereo;
    wait([&] { return arc_client_read_audio(id, stereo.data(), stereo.size() / 2, 2) == 480; });
    check(std::ranges::any_of(stereo, [](float sample) { return sample > 0.01f; }));
    std::array<float, 1920> mono;
    for (size_t i = 0; i < mono.size(); ++i)
        mono[i] = 0.25f * std::sin(float(i) * 0.07f);
    auto muted = [&] { check(arc_client_write_microphone(id, mono.data(), mono.size()) == 0); };
    muted();
    arc_stream_microphone(session, true);
    wait([&] { return events.mic_changes == 1; });
    check(arc_client_write_microphone(id, mono.data(), 479) == 479);
    arc_stream_microphone(session, false);
    wait([&] { return events.mic_changes == 2; });
    muted();
    arc_stream_microphone(session, true);
    wait([&] { return events.refused.load(); });
    check(events.mic_changes == 4);
    muted();
    arc_stream_microphone(session, true);
    wait([&] { return events.mic_changes == 5; });
    check(arc_client_write_microphone(id, mono.data(), 479) == 479);
    check(arc_client_write_microphone(id, mono.data() + 479, mono.size() - 479) == mono.size() - 479);
    uint32_t duplicate[]{7, 7};
    uint32_t missing[]{99};
    uint32_t pair[]{7, 12};
    check(!arc_stream_host_displays(session, duplicate, 2));
    check(!arc_stream_host_displays(session, missing, 1));
    check(!arc_stream_pointer(session, 1, 50, 60));
    check(arc_stream_host_displays(session, pair, 2));
    wait([&] { return events.layouts == 2 && state.delivered == 2 && arc_stream_pointer(session, 1, 50, 60); });
    check(arc_stream_button(session, 1, 50, 60, 1, true));
    check(arc_stream_button(session, 1, 50, 60, 1, false));
    check(!arc_stream_video_paused(session, 2, true));
    check(arc_stream_video_paused(session, 1, true));
    wait([&] { return events.locks == 2; });
    check(arc_stream_video_paused(session, 1, false));
    wait([&] { return events.locks == 3; });
    check(arc_stream_host_displays(session, nullptr, 0));
    wait([&] { return events.layouts == 3; });
    check(!arc_stream_pointer(session, 1, 70, 80));
    check(!arc_stream_button(session, 1, 70, 80, 1, true));
    check(arc_stream_host_displays(session, pair, 2));
    wait([&] { return state.delivered == 3; });
    check(arc_stream_key(session, 5, true));
    check(arc_stream_key(session, 5, false));
    wait([&] { return events.layouts == 4 && state.delivered == 4 && arc_stream_pointer(session, 1, 70, 80); });
    wait([&] { return state.delivered == 5; });
    // The release must use the binding in effect at key-down.
    check(arc_stream_key(session, 0xe3, true) && arc_stream_key(session, 7, true));
    check(arc_stream_keyboard(session, {ARC_KEY_MAC, true, true}, nullptr, 0, {nullptr, 0}));
    check(arc_stream_key(session, 7, false) && arc_stream_key(session, 0xe3, false));
    uint16_t chord[]{0xe1, 4};
    check(arc_stream_combination(session, {chord, 2}));
    uint32_t text[]{0x754c, 0x1f642, 0xd800};
    check(!arc_stream_text(session, text, 3));
    check(arc_stream_text(session, text, 2));
    check(!arc_stream_pointer(session, 256, 1, 2));
    check(!arc_stream_wheel(session, 1, 2, 120));
    check(arc_stream_wheel(session, 1, 1, -120));
    check(arc_stream_move(session, 1, -4, 8));
    check(arc_stream_pen(session, {1, 120, 255, 1024, 270, -3, 9, true, false, true}));
    check(arc_stream_pen_leave(session, 1));
    ArcTouchContact fingers[]{{0, 20, 30, 2}, {1, 22, 32, 2}};
    check(!arc_stream_touch(session, fingers, 2));
    fingers[1].id = 3;
    check(arc_stream_touch(session, fingers, 2));
    check(arc_stream_touch(session, nullptr, 0));
    check(arc_stream_console_sign_in(session, "Fixture", "sample"));
    check(arc_stream_secure_attention(session));
    check(arc_stream_focus_caps_lock(session, true));
    wait([&] { return events.mic_changes == 6 && state.delivered == 6 && events.ownership_changes == 2; });
    muted();
    check(!state.invalid);
    wait([&] { return !arc_stream_release_input(session); });
    check(!arc_stream_pointer(session, 0, 4, 5) && !arc_stream_key(session, 4, true));
    check(!arc_stream_secure_attention(session) && !arc_stream_focus_caps_lock(session, false));
    check(!arc_stream_touch(session, fingers, 2) && !arc_stream_pen_leave(session, 1));
    check(events.ownership_changes == 2 && !events.granted && events.console_results == 1);
    check(!arc_stream_console_sign_in(session, "Fixture", "sample"));
    arc_stream_microphone(session, false);
    ArcGamepadInfo pad{3, ARC_GAMEPAD_PLAYSTATION, "Motion pad", true, true, true, true, true};
    ArcGamepadTouch touches[]{{0, 0, 500}, {1, 600, 65535}};
    ArcGamepadInput sample{3,       129, -32768, 32767, 45, -32, 32768, 65535, true, {1, 2, 3, 4, 5, 6},
                           touches, 2};
    check(!arc_stream_gamepad_input(session, &sample));
    check(arc_stream_gamepad_connected(session, pad));
    touches[1].finger = 0;
    check(!arc_stream_gamepad_input(session, &sample));
    touches[1].finger = 1;
    check(arc_stream_gamepad_input(session, &sample));
    pad.index = 4;
    check(!arc_stream_gamepad_connected(session, pad));
    pad.index = 1;
    pad.name = "Second pad";
    check(arc_stream_gamepad_connected(session, pad));
    ArcGamepadInput centered{};
    centered.index = 1;
    check(arc_stream_gamepad_input(session, &centered));
    arc_stream_observe(session, false);
    wait([&] { return events.ownership_changes == 3; });
    check(events.granted && arc_stream_key(session, 4, true) && arc_stream_key(session, 4, false));
    check(arc_stream_key(session, 0xe1, true));
    // The host acknowledges the held modifier before we toggle control.
    wait([&] {
        return events.locks == 4 && events.arrivals == 1 && events.rumbles == 1 && events.stops == 1;
    });
    arc_stream_observe(session, true);
    check(!arc_stream_key(session, 4, true));
    arc_stream_observe(session, false);
    wait([&] { return events.ownership_changes == 5; });
    check(events.granted && arc_stream_key(session, 5, true) && arc_stream_key(session, 5, false));
    wait([&] { return events.rumbles == 2; });
    check(arc_stream_gamepad_disconnected(session, 3));
    check(!arc_stream_gamepad_input(session, &sample));
    wait([&] { return events.locks == 5 && events.stops == 2; });
    arc_stream_observe(session, true);
    wait([&] { return events.ownership_changes == 6; });
    check(!events.granted && !arc_stream_secure_attention(session));
    arc_stream_stop(session);
    check(worker.wait_for(2s) == std::future_status::ready && !worker.get());
    check(arc_stream_run_direct(session, "127.0.0.1", port, pin, path));
    check(events.arrivals == 1 && events.rumbles == 2 && events.stops == 2);
    check(events.hints == 1 && events.valid && events.sequence == "CSALMmMmUMLLLmE" && events.error.empty());
}
} // namespace

int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    check(argc == 6);
    run(uint16_t(std::stoi(argv[1])), argv[2], argv[3], argv[4], argv[5]);
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
