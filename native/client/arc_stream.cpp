// SPDX-License-Identifier: MPL-2.0
#include "arc_stream.h"
#include "stream_observer.hpp"
#include "client_login.hpp"
#include "channels.hpp"
#include "media.hpp"
#include "broker_session.hpp"
#include "account_bridge.hpp"
#include "direct_input.hpp"
#include "preferences.hpp"
#include <atomic>
#include <cstdio>
#include <mutex>

namespace {
namespace pb = desktoparc::v1;

arc::keys::Platform platform(ArcKeyPlatform value) {
    switch (value) {
    case ARC_KEY_MAC:
        return arc::keys::Platform::Mac;
    case ARC_KEY_WINDOWS:
        return arc::keys::Platform::Windows;
    }
    throw std::invalid_argument("invalid keyboard platform");
}
pb::Hello capabilities(const ArcStreamProfile &profile) {
    if (profile.preferred_codec > pb::CODEC_AV1)
        throw std::invalid_argument("invalid preferred codec");
    pb::Hello result;
    result.set_platform(profile.client_platform == ARC_KEY_MAC ? pb::PLATFORM_MACOS : pb::PLATFORM_WINDOWS);
    result.set_preferred_codec(static_cast<pb::Codec>(profile.preferred_codec));
    result.set_audio_channels(profile.audio_channels);
    for (auto &item : std::span(profile.screens, profile.screen_count)) {
        auto screen = result.add_screens();
        screen->set_width_px(item.width);
        screen->set_height_px(item.height);
        screen->set_scale_percent(item.scale_percent);
        screen->set_refresh_mhz(item.refresh_mhz);
        screen->set_x(item.x);
        screen->set_y(item.y);
        screen->set_fullscreen_width_px(item.fullscreen_width);
        screen->set_fullscreen_height_px(item.fullscreen_height);
        screen->set_hdr_headroom_percent(item.hdr_headroom_percent);
    }
    auto supported = std::span(profile.decoders, profile.decoder_count);
    auto offer = [&](ArcColorFormat format) {
        for (auto codec : {pb::CODEC_AV1, pb::CODEC_HEVC, pb::CODEC_H264}) {
            if (!std::ranges::any_of(supported, [&](auto &decoder) {
                    return decoder.format == format && decoder.codec == uint32_t(codec);
                }))
                continue;
            auto cap = result.add_codecs();
            cap->set_codec(codec);
            cap->set_chroma(format == ARC_444_8 || format == ARC_444_10 ? pb::CHROMA_FORMAT_444
                                                                        : pb::CHROMA_FORMAT_420);
            cap->set_bit_depth(format == ARC_420_10 || format == ARC_444_10 ? 10 : 8);
        }
    };
    offer(profile.color_format);
    if (profile.color_format != ARC_420_8)
        offer(ARC_420_8);
    if (result.codecs().empty())
        throw std::invalid_argument("no supported decoder for requested color formats");
    return result;
}
} // namespace

struct ArcStream {
    std::string name;
    pb::Hello hello;
    arc::client::Media media;
    arc::client::DirectInput input;
    arc::client::Preferences preferences;
    arc::client::Sharing sharing;
    bool choose_displays;
    std::optional<arc::client::ClientLogin> login;
    std::stop_source stop;
    std::optional<arc::client::StreamObserver> observer;
    std::atomic_flag started{};
    char error[512]{};
    explicit ArcStream(const ArcStreamProfile &profile)
        : name(profile.device_name), hello(capabilities(profile)), media(profile.audio_channels),
          input(platform(profile.client_platform)), choose_displays(profile.choose_displays) {}
};

ArcStream *arc_stream_create(const ArcStreamProfile *profile, const ArcStreamCallbacks *events) try {
    static std::once_flag initialized;
    std::call_once(initialized, arc::configure_sctp);
    if (profile->choose_displays && !events)
        throw std::invalid_argument("display selection needs a signed-in callback");
    auto session = std::make_unique<ArcStream>(*profile);
    if (events)
        session->observer.emplace(*events);
    if (profile->sign_in)
        session->login.emplace(*profile->sign_in);
    return session.release();
} catch (...) {
    return nullptr;
}

ArcFeedbackStats arc_stream_feedback_stats(const ArcStream *session) {
    return session->media.feedback.snapshot();
}

uint64_t arc_stream_id(const ArcStream *session) {
    return session->media.id();
}

namespace {
template <class Configure> const char *run(ArcStream *session, const char *fingerprint, Configure configure) {
    if (session->started.test_and_set())
        return "stream session already started";
    if (session->observer)
        session->observer->connecting();
    ArcSessionEnd end = ARC_DISCONNECTED;
    std::optional<arc::client::ChangedHost> keys;
    try {
        arc::client::SessionConfig config;
        config.device_name = session->name;
        config.capabilities = session->hello;
        configure(config);
        config.preferences = &session->preferences;
        config.choose_displays = session->choose_displays;
        config.sharing = &session->sharing;
        if (session->observer) {
            config.events = &*session->observer;
            config.sharing_sink = &*session->observer;
        }
        if (fingerprint)
            config.pin = arc::identity::Fingerprint::parse(fingerprint);
        if (session->login)
            config.login = &*session->login;
        else
            config.paired = true;
        arc::client::stream(config, session->media, session->input, session->stop.get_token());
    } catch (const arc::client::SessionEnded &error) {
        end = error.reason;
        keys = error.keys;
        std::snprintf(session->error, sizeof session->error, "%s", error.what());
    } catch (const std::exception &error) {
        end = ARC_SESSION_FAILED;
        std::snprintf(session->error, sizeof session->error, "%s", error.what());
    } catch (...) {
        end = ARC_SESSION_FAILED;
        std::snprintf(session->error, sizeof session->error, "stream session failed");
    }
    if (session->login)
        session->login->close();
    arc_client_set_video_sink(session->media.id(), nullptr, nullptr);
    const char *error = end == ARC_DISCONNECTED ? nullptr : session->error;
    if (session->observer)
        session->observer->closed(end, error, keys);
    return error;
}

} // namespace

const char *arc_stream_run_direct(ArcStream *session, const char *host, uint16_t port,
                                  const char *fingerprint, const char *key_path) {
    return run(session, fingerprint, [&](arc::client::SessionConfig &config) {
        config.key = key_path;
        config.host = host;
        config.port = port;
    });
}

const char *arc_stream_run_brokered(ArcStream *session, ArcAccount *account, const char *device_id,
                                    const char *bind_address, const char *fingerprint) {
    return run(session, fingerprint, [&](arc::client::SessionConfig &config) {
        config.account = &arc::client::native_account(account);
        config.host = device_id;
        config.device_name = config.account->device_profile().name;
        if (bind_address)
            config.bind = bind_address;
    });
}

namespace {
template <class Command> bool enqueue(ArcStream *session, Command command) try {
    return command(session->input);
} catch (...) {
    session->stop.request_stop();
    return false;
}
} // namespace

bool arc_stream_confirm_key(ArcStream *session, const char *fingerprint) try {
    return session->login && session->login->confirm(arc::identity::Fingerprint::parse(fingerprint));
} catch (...) {
    return false;
}
bool arc_stream_sign_in(ArcStream *session, const char *user, const char *password, bool pair) try {
    pb::ControlMessage request;
    auto credentials = request.mutable_sign_in()->mutable_host_account();
    credentials->set_user_name(user);
    credentials->set_password(password);
    credentials->set_pair_device(pair);
    return session->login && session->login->submit(std::move(request));
} catch (...) {
    return false;
}
bool arc_stream_sign_in_paired(ArcStream *session) try {
    pb::ControlMessage request;
    request.mutable_sign_in()->mutable_paired_device();
    return session->login && session->login->submit(std::move(request));
} catch (...) {
    return false;
}
bool arc_stream_sign_in_attended(ArcStream *session, const char *requester, bool control) try {
    pb::ControlMessage request;
    auto attended = request.mutable_sign_in()->mutable_attended();
    attended->set_requester_name(requester);
    attended->set_control(control);
    return session->login && session->login->submit(std::move(request));
} catch (...) {
    return false;
}

bool arc_stream_video_settings(ArcStream *session, ArcBandwidthMode mode, uint32_t kbps, ArcQuality quality,
                               uint32_t frame_rate) try {
    pb::BandwidthMode rate;
    switch (mode) {
    case ARC_RATE_AUTOMATIC:
        rate = pb::BANDWIDTH_MODE_AUTOMATIC;
        break;
    case ARC_RATE_LIMITED:
        rate = pb::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT;
        break;
    case ARC_RATE_FIXED:
        rate = pb::BANDWIDTH_MODE_FIXED;
        break;
    default:
        return false;
    }
    pb::QualityPreference preference;
    switch (quality) {
    case ARC_BALANCED:
        preference = pb::QUALITY_PREFERENCE_BALANCED;
        break;
    case ARC_SMOOTHNESS:
        preference = pb::QUALITY_PREFERENCE_SMOOTHNESS;
        break;
    case ARC_SHARPNESS:
        preference = pb::QUALITY_PREFERENCE_SHARPNESS;
        break;
    default:
        return false;
    }
    session->preferences.video(rate, kbps, preference, frame_rate);
    return true;
} catch (...) {
    return false;
}

bool arc_stream_host_displays(ArcStream *session, const uint32_t *indexes, size_t count) try {
    return session->preferences.displays({indexes, count});
} catch (...) {
    return false;
}

bool arc_stream_video_paused(ArcStream *session, uint32_t display, bool paused) {
    return enqueue(session, [&](auto &input) { return input.pause(display, paused); });
}
void arc_stream_observe(ArcStream *session, bool observing) {
    session->input.observe(observing);
    if (observing)
        session->sharing.suspend();
}

bool arc_stream_virtual_displays(ArcStream *session, const ArcVirtualDisplay *displays, size_t count,
                                 const ArcVirtualSize *anticipated, size_t anticipated_count,
                                 bool keep_after_disconnect, bool fit_running_modes) try {
    if (!count || count > arc::max_displays)
        return false;
    pb::DisplayRequest request;
    request.set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    request.set_sizing(pb::VIRTUAL_DISPLAY_SIZING_FIXED);
    request.set_keep_after_disconnect(keep_after_disconnect);
    request.set_fit_running_modes(fit_running_modes);
    auto size = [](pb::VirtualDisplaySpec &spec, const ArcVirtualSize &item) {
        spec.set_width_px(item.width);
        spec.set_height_px(item.height);
        spec.set_refresh_mhz(item.refresh_mhz);
        spec.set_scale_percent(item.scale_percent);
    };
    for (auto &item : std::span(displays, count)) {
        auto spec = request.add_virtual_displays();
        size(*spec, item.size);
        spec->set_x(item.x);
        spec->set_y(item.y);
    }
    for (auto &item : std::span(anticipated, anticipated_count))
        size(*request.add_anticipated_sizes(), item);
    return session->preferences.virtual_displays(std::move(request));
} catch (...) {
    return false;
}

void arc_stream_microphone(ArcStream *session, bool enabled) {
    session->preferences.microphone(enabled);
}

bool arc_stream_audio_settings(ArcStream *session, bool enabled, bool high_quality, const char *endpoint,
                               uint32_t sync_ms, bool low_latency) try {
    session->preferences.sound(enabled, high_quality, endpoint, sync_ms, low_latency);
    return true;
} catch (...) {
    return false;
}

bool arc_stream_gamepad_connected(ArcStream *session, ArcGamepadInfo info) {
    return enqueue(session, [&](auto &input) {
        pb::GamepadArrived pad;
        switch (info.kind) {
        case ARC_GAMEPAD_GENERIC:
            pad.set_kind(pb::GAMEPAD_KIND_GENERIC);
            break;
        case ARC_GAMEPAD_XBOX:
            pad.set_kind(pb::GAMEPAD_KIND_XBOX);
            break;
        case ARC_GAMEPAD_PLAYSTATION:
            pad.set_kind(pb::GAMEPAD_KIND_PLAYSTATION);
            break;
        case ARC_GAMEPAD_NINTENDO:
            pad.set_kind(pb::GAMEPAD_KIND_NINTENDO);
            break;
        default:
            return false;
        }
        pad.set_index(info.index);
        pad.set_name(info.name);
        pad.set_motion(info.motion);
        pad.set_touchpad(info.touchpad);
        pad.set_rumble(info.rumble);
        pad.set_trigger_rumble(info.trigger_rumble);
        pad.set_light(info.light);
        return input.connect(std::move(pad));
    });
}
bool arc_stream_gamepad_disconnected(ArcStream *session, uint32_t index) {
    return enqueue(session, [&](auto &input) { return input.disconnect(index); });
}
bool arc_stream_gamepad_input(ArcStream *session, const ArcGamepadInput *sample) {
    return enqueue(session, [&](auto &input) {
        if (sample->touch_count > 2)
            return false;
        pb::GamepadState state;
        state.set_index(sample->index);
        state.set_buttons(sample->buttons);
        state.set_left_x(sample->left_x);
        state.set_left_y(sample->left_y);
        state.set_right_x(sample->right_x);
        state.set_right_y(sample->right_y);
        state.set_left_trigger(sample->left_trigger);
        state.set_right_trigger(sample->right_trigger);
        if (sample->has_motion) {
            auto &m = sample->motion;
            auto out = state.mutable_motion();
            out->set_gyro_x(m.gyro_x);
            out->set_gyro_y(m.gyro_y);
            out->set_gyro_z(m.gyro_z);
            out->set_accel_x(m.accel_x);
            out->set_accel_y(m.accel_y);
            out->set_accel_z(m.accel_z);
        }
        for (auto &point : std::span(sample->touches, sample->touch_count)) {
            if (point.finger > 1 || (state.touches_size() && state.touches(0).finger() == point.finger))
                return false;
            auto touch = state.add_touches();
            touch->set_finger(point.finger);
            touch->set_x(point.x);
            touch->set_y(point.y);
        }
        return input.update(std::move(state));
    });
}
bool arc_stream_keyboard(ArcStream *session, ArcKeyboardSettings settings, const ArcKeyRemap *remaps,
                         size_t count, ArcKeyList targets) try {
    arc::keys::Profile profile{
        platform(settings.layout), settings.convert_shortcuts, settings.delay_modifiers, {}};
    auto rest = std::span(targets.keys, targets.count);
    profile.remaps.reserve(count);
    for (auto entry : std::span(remaps, count)) {
        if (entry.target_count > rest.size())
            return false;
        auto chunk = rest.first(entry.target_count);
        profile.remaps.push_back({entry.source, {chunk.begin(), chunk.end()}});
        rest = rest.subspan(entry.target_count);
    }
    if (!rest.empty())
        return false;
    session->input.configure(std::move(profile));
    return true;
} catch (...) {
    return false;
}
bool arc_stream_key(ArcStream *session, uint16_t usage, bool down) {
    return enqueue(session, [&](auto &input) { return input.key(usage, down); });
}
bool arc_stream_combination(ArcStream *session, ArcKeyList usages) {
    return enqueue(session, [&](auto &input) { return input.combination({usages.keys, usages.count}); });
}
bool arc_stream_console_sign_in(ArcStream *session, const char *user, const char *password) {
    return enqueue(session, [&](auto &input) { return input.console_sign_in(user, password); });
}
bool arc_stream_secure_attention(ArcStream *session) {
    return enqueue(session, [](auto &input) { return input.secure_attention(); });
}
bool arc_stream_focus_caps_lock(ArcStream *session, bool enabled) {
    return enqueue(session, [&](auto &input) { return input.focus_caps_lock(enabled); });
}
bool arc_stream_text(ArcStream *session, const uint32_t *scalars, size_t count) {
    return enqueue(session, [&](auto &input) { return input.text({scalars, count}); });
}
bool arc_stream_move(ArcStream *session, uint32_t display, int32_t dx, int32_t dy) {
    return display < arc::max_displays &&
           enqueue(session, [&](auto &input) { return input.move(uint8_t(display), dx, dy); });
}
bool arc_stream_wheel(ArcStream *session, uint32_t display, uint16_t axis, int32_t delta) {
    return display < arc::max_displays && axis <= 1 &&
           enqueue(session, [&](auto &input) { return input.wheel(uint8_t(display), axis, delta); });
}
bool arc_stream_remove_my_access(ArcStream *session) {
    return session->input.remove_access();
}
bool arc_stream_request_host_log(ArcStream *session) {
    return enqueue(session, [](auto &input) { return input.request_logs(); });
}
bool arc_stream_pointer_left(ArcStream *session, uint32_t display) {
    return enqueue(session, [&](auto &input) { return input.pointer_left(display); });
}
bool arc_stream_pointer(ArcStream *session, uint32_t display, uint16_t x, uint16_t y) {
    return display < arc::max_displays &&
           enqueue(session, [&](auto &input) { return input.pointer({uint8_t(display), x, y}); });
}
bool arc_stream_button(ArcStream *session, uint32_t display, uint16_t x, uint16_t y, uint16_t number,
                       bool down) {
    return display < arc::max_displays && number >= 1 && number <= 16 &&
           enqueue(
               session, [&](auto &input) { return input.button({uint8_t(display), x, y}, number, down); });
}
bool arc_stream_pen(ArcStream *session, ArcPenSample sample) {
    return sample.display < arc::max_displays &&
           enqueue(
               session,
               [&](auto &input) {
                   return input.pen({{uint8_t(sample.display), sample.x, sample.y},
                                     sample.pressure,
                                     sample.rotation,
                                     sample.tilt_x,
                                     sample.tilt_y,
                                     sample.touching,
                                     sample.barrel,
                                     sample.inverted});
               });
}
bool arc_stream_pen_leave(ArcStream *session, uint32_t display) {
    return display < arc::max_displays &&
           enqueue(session, [&](auto &input) { return input.pen_leave(uint8_t(display)); });
}
bool arc_stream_touch(ArcStream *session, const ArcTouchContact *contacts, size_t count) {
    std::array<arc::client::Contact, arc::Input::max_contacts> fingers;
    if (count > fingers.size())
        return false;
    for (size_t i = 0; i < count; ++i) {
        auto &p = contacts[i];
        if (p.display >= arc::max_displays)
            return false;
        fingers[i] = {p.id, {uint8_t(p.display), p.x, p.y}};
    }
    return enqueue(session, [&](auto &input) { return input.touch(std::span(fingers).first(count)); });
}
bool arc_stream_release_input(ArcStream *session) {
    return enqueue(session, [](auto &input) { return input.release(); });
}
void arc_stream_request_keyframe(ArcStream *session, uint32_t display) {
    session->input.request_keyframe(display);
}

void arc_stream_stop(ArcStream *session) {
    session->stop.request_stop();
}

void arc_stream_destroy(ArcStream *session) {
    delete session;
}

namespace {
arc::files::Paths copy_paths(ArcStrings paths) {
    arc::files::Paths result;
    for (auto path : std::span(paths.values, paths.count))
        result.emplace_back(path);
    return result;
}
} // namespace
void arc_stream_clipboard_settings(ArcStream *session, bool send, bool receive, uint64_t limit,
                                   bool sensitive) {
    session->sharing.configure(arc::clipboard::Settings{send, receive, limit, sensitive});
}
void arc_stream_file_settings(ArcStream *session, bool send, bool receive, const char *folder) {
    session->sharing.configure(arc::client::FileOptions{send, receive, folder});
}
bool arc_stream_copy(ArcStream *session, ArcCopyKind kind, uint64_t sequence,
                     const ArcClipboardEntry *entries, size_t count, ArcStrings paths, bool sensitive) try {
    using namespace arc::clipboard;
    using Copy = arc::client::LocalCopy;
    Copy request{};
    switch (kind) {
    case ARC_COPY_CHANGED:
        request.kind = Copy::Kind::Changed;
        break;
    case ARC_COPY_ONCE:
        request.kind = Copy::Kind::Once;
        break;
    case ARC_COPY_TYPES:
        request.kind = Copy::Kind::Types;
        break;
    case ARC_COPY_READ:
        request.kind = Copy::Kind::Read;
        break;
    default:
        return false;
    }
    if (kind == ARC_COPY_TYPES && paths.count)
        return false;
    request.sequence = sequence;
    request.content.sensitive = sensitive;
    request.paths = copy_paths(paths);
    for (auto &entry : std::span(entries, count)) {
        std::string name(entry.mime);
        if ((kind == ARC_COPY_TYPES && entry.count) ||
            (name != text && name != html && name != rtf && name != png &&
             !(kind == ARC_COPY_TYPES && name == files)))
            return false;
        auto [it, inserted] = request.content.formats.try_emplace(std::move(name));
        if (!inserted)
            return false;
        if (entry.count)
            it->second.assign(reinterpret_cast<const char *>(entry.bytes), entry.count);
    }
    return session->sharing.copy(std::move(request));
} catch (...) {
    return false;
}
bool arc_stream_get_clipboard(ArcStream *session) try { return session->sharing.get(); } catch (...) {
    return false;
}
bool arc_stream_need_format(ArcStream *session, uint64_t sequence, const char *mime) try {
    return session->sharing.need(sequence, mime);
} catch (...) {
    return false;
}
bool arc_stream_send_files(ArcStream *session, ArcStrings paths) try {
    return paths.count && session->sharing.send(copy_paths(paths));
} catch (...) {
    return false;
}
bool arc_stream_cancel_file(ArcStream *session, uint64_t number, bool receiving) try {
    return session->sharing.cancel({number, receiving});
} catch (...) {
    return false;
}
uint64_t arc_stream_fetch_files(ArcStream *session, uint64_t list, const uint32_t *entries, size_t count,
                                const char *folder) try {
    if (!count || !*folder)
        return 0;
    return session->sharing.fetch(list, {entries, entries + count}, folder);
} catch (...) {
    return 0;
}
