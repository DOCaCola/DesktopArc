// SPDX-License-Identifier: MPL-2.0
#include "stream_observer.hpp"

namespace arc::client {
namespace {
namespace pb = desktoparc::v1;
ArcAccessRole role(pb::Role value) {
    switch (value) {
    case pb::ROLE_OWNER:
        return ARC_OWNER;
    case pb::ROLE_CONTROLLER:
        return ARC_CONTROLLER;
    case pb::ROLE_VIEWER:
        return ARC_VIEWER;
    default:
        throw std::invalid_argument("invalid sign-in role");
    }
}
ArcVirtualAbsence absence(pb::VirtualDisplayAbsence value) {
    switch (value) {
    case pb::VIRTUAL_DISPLAY_ABSENCE_NOT_INSTALLED:
        return ARC_VIRTUAL_NOT_INSTALLED;
    case pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF:
        return ARC_VIRTUAL_TURNED_OFF;
    case pb::VIRTUAL_DISPLAY_ABSENCE_DRIVER_FAILED:
        return ARC_VIRTUAL_DRIVER_FAILED;
    default:
        return ARC_VIRTUAL_UNSPECIFIED;
    }
}
std::vector<ArcHostMonitor> monitors(const google::protobuf::RepeatedPtrField<pb::HostMonitor> &items) {
    std::vector<ArcHostMonitor> result;
    result.reserve(items.size());
    for (auto &item : items)
        result.push_back({item.index(), item.friendly_name().c_str(), item.width_px(), item.height_px(),
                          item.refresh_mhz(), item.scale_percent(), item.x(), item.y(), item.primary(),
                          item.is_virtual()});
    return result;
}
} // namespace

void StreamObserver::closed(ArcSessionEnd reason, const char *error, const std::optional<ChangedHost> &keys) {
    if (keys) {
        HostKey old(keys->pinned), current(keys->presented);
        callbacks.closed(callbacks.context, reason, error, &old.key, &current.key);
    } else {
        callbacks.closed(callbacks.context, reason, error, nullptr, nullptr);
    }
}

void StreamObserver::host_update(const HostUpdate &update) {
    auto context = callbacks.context;
    auto bytes = [](const std::string &value) { return reinterpret_cast<const uint8_t *>(value.data()); };
    if (auto list = std::get_if<pb::Participants>(&update)) {
        std::vector<ArcParticipant> entries;
        for (auto &item : list->participants())
            entries.push_back({item.id(), item.name().c_str(), item.device_name().c_str(), role(item.role()),
                               item.owns_input(), item.id() == list->your_id()});
        callbacks.participants(context, entries.data(), entries.size());
    } else if (auto point = std::get_if<pb::ParticipantPointer>(&update)) {
        callbacks.partner_pointer(context, point->participant(), point->display(), point->x(), point->y(),
                                  point->visible());
    } else if (auto cursor = std::get_if<pb::CursorMessage>(&update)) {
        if (cursor->has_shape_hash()) {
            callbacks.cursor(context, cursor->shape_hash(), nullptr);
        } else {
            auto &s = cursor->shape();
            ArcCursorShape image{s.width(),
                                 s.height(),
                                 s.hotspot_x(),
                                 s.hotspot_y(),
                                 s.scale_percent(),
                                 bytes(s.argb()),
                                 bytes(s.inversion_mask()),
                                 s.inversion_mask().size()};
            callbacks.cursor(context, s.hash(), &image);
        }
    } else if (auto position = std::get_if<pb::CursorPosition>(&update)) {
        callbacks.cursor_position(context, position->display(), position->x(), position->y(),
                                  position->visible());
    } else if (auto log = std::get_if<pb::HostLogTail>(&update)) {
        callbacks.host_log(context, log->name().c_str(), log->size(), bytes(log->text()), log->text().size());
    } else if (auto error = std::get_if<pb::ErrorReport>(&update)) {
        callbacks.host_error(context, error->message().c_str());
    } else if (auto result = std::get_if<pb::ConsoleSignInResult>(&update)) {
        callbacks.console_result(context, result->signed_in(), result->message().c_str());
    } else if (auto warning = std::get_if<pb::SessionEndWarning>(&update)) {
        callbacks.end_warning(context,
                              warning->reason() == pb::SESSION_END_REASON_IDLE_TIMEOUT ? ARC_IDLE_TIMEOUT
                                                                                       : ARC_TIME_LIMIT,
                              warning->seconds_left(), warning->withdrawn());
    } else if (auto report = std::get_if<StreamReport>(&update)) {
        auto &h = report->host;
        ArcMediaRoute route{};
        if (report->route) {
            auto &r = *report->route;
            route = {r.local.c_str(), r.remote.c_str(), r.protocol.c_str(),
                     r.relayed,       r.server.c_str(), r.relay_protocol.c_str()};
        }
        ArcStreamReport data{h.display(),          h.encoder_name().c_str(),
                             h.target_kbps(),      h.estimate_kbps(),
                             h.actual_kbps(),      h.frame_rate(),
                             h.encode_p50_us(),    h.encode_p95_us(),
                             report->received_fps, report->received_kbps,
                             report->requests,     report->median_us,
                             report->max_us,       h.round_trip_us(),
                             h.loss_fraction(),    report->route ? &route : nullptr};
        callbacks.statistics(context, &data);
    } else {
        callbacks.interrupted(context, std::get<Interruption>(update).silent);
    }
}

void StreamObserver::display_offer(const SessionAccess &user, const pb::Hello &hello,
                               const pb::DisplayOffer &offer, bool renewed) {
    auto screens = monitors(offer.monitors());
    std::vector<const char *> macs;
    for (auto &adapter : user.adapters)
        macs.push_back(adapter.c_str());
    bool virtual_mode =
        std::ranges::find(offer.modes(), pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY) != offer.modes().end();
    ArcLogin login{user.account.c_str(),
                   role(user.role),
                   screens.data(),
                   screens.size(),
                   macs.data(),
                   macs.size(),
                   virtual_mode ? offer.max_virtual_displays() : 0,
                   offer.max_virtual_width(),
                   offer.max_virtual_height(),
                   offer.default_scale_percent(),
                   offer.keeps_virtual_displays(),
                   absence(offer.virtual_display_absence()),
                   hello.pen_input(),
                   hello.touch_input(),
                   hello.gamepad_input(),
                   hello.host_chooses_codec(),
                   hello.console_sign_in(),
                   renewed};
    callbacks.signed_in(callbacks.context, &login);
}

void StreamObserver::streaming(const pb::DisplayStatus &status) {
    auto screens = monitors(status.monitors());
    std::vector<ArcStreamedDisplay> tracks;
    for (auto &item : status.displays())
        tracks.push_back({item.display(), item.monitor_index(), uint32_t(item.codec()), item.width_px(),
                          item.height_px(), item.refresh_mhz(), item.is_virtual(),
                          item.encoder_name().c_str(), item.chroma() == pb::CHROMA_FORMAT_444,
                          item.bit_depth() == 10, item.hdr(), item.resolution_set_by_app(),
                          item.resolution_app_name().c_str()});
    ArcLayout layout{tracks.data(),
                     tracks.size(),
                     screens.data(),
                     screens.size(),
                     status.mode() != pb::DISPLAY_MODE_HOST_DISPLAYS,
                     status.notice().c_str()};
    callbacks.streaming(callbacks.context, &layout);
}

void StreamObserver::audio_endpoints(const pb::AudioEndpoints &list) {
    std::vector<ArcAudioEndpoint> endpoints;
    for (auto &entry : list.endpoints())
        endpoints.push_back({entry.id().c_str(), entry.name().c_str(), entry.is_default()});
    auto &source = list.microphone_cable();
    ArcMicrophoneCable cable{source.render_name().c_str(), source.capture_name().c_str()};
    callbacks.audio_endpoints(callbacks.context, endpoints.data(), endpoints.size(),
                              list.has_microphone_cable() ? &cable : nullptr);
}

void StreamObserver::gamepad_status(const pb::GamepadStatus &status) {
    ArcGamepadKind kind;
    switch (status.emulated()) {
    case pb::GAMEPAD_KIND_XBOX:
        kind = ARC_GAMEPAD_XBOX;
        break;
    case pb::GAMEPAD_KIND_PLAYSTATION:
        kind = ARC_GAMEPAD_PLAYSTATION;
        break;
    case pb::GAMEPAD_KIND_NINTENDO:
        kind = ARC_GAMEPAD_NINTENDO;
        break;
    default:
        kind = ARC_GAMEPAD_GENERIC;
        break;
    }
    callbacks.gamepad_status(callbacks.context, status.index(), status.attached(), kind,
                             status.message().c_str());
}
void StreamObserver::gamepad_feedback(const pb::GamepadFeedback &message) {
    ArcGamepadFeedback feedback{message.index(),
                                uint16_t(message.low_frequency()),
                                uint16_t(message.high_frequency()),
                                uint16_t(message.left_trigger()),
                                uint16_t(message.right_trigger()),
                                message.has_light(),
                                message.light()};
    callbacks.gamepad_feedback(callbacks.context, &feedback);
}

void StreamObserver::reconnecting(uint32_t attempt, const std::string &reason) {
    callbacks.reconnecting(callbacks.context, attempt, reason.c_str());
}
} // namespace arc::client
