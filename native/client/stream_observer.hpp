// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session_end.hpp"
#include "stream_session.hpp"
#include "sharing.hpp"

namespace arc::client {
class StreamObserver final : public SessionEvents, public SharingSink {
    ArcStreamCallbacks callbacks;

  public:
    explicit StreamObserver(ArcStreamCallbacks callbacks) : callbacks(callbacks) {}
    void host_update(const HostUpdate &) override;
    void sharing_event(const SharingEvent &) override;
    void sending_cancelled(uint64_t sequence) override;
    void connecting() { callbacks.connecting(callbacks.context); }
    void closed(ArcSessionEnd, const char *error, const std::optional<ChangedHost> &);
    void display_offer(const SessionAccess &, const desktoparc::v1::Hello &,
                   const desktoparc::v1::DisplayOffer &, bool renewed) override;
    void streaming(const desktoparc::v1::DisplayStatus &) override;
    void audio_endpoints(const desktoparc::v1::AudioEndpoints &) override;
    void gamepad_status(const desktoparc::v1::GamepadStatus &) override;
    void gamepad_feedback(const desktoparc::v1::GamepadFeedback &) override;
    void input_ownership(bool granted) override { callbacks.input_ownership(callbacks.context, granted); }
    void lock_keys(const desktoparc::v1::LockKeys &keys) override {
        callbacks.lock_keys(callbacks.context, keys.caps_lock(), keys.num_lock(), keys.scroll_lock());
    }
    void capture_hint(const desktoparc::v1::CaptureHint &hint) override {
        callbacks.capture_hint(callbacks.context, hint.capture(), hint.cursor_confined(),
                               hint.cursor_hidden(), hint.fullscreen_window());
    }
    void microphone_sending(bool sending) override {
        callbacks.microphone_sending(callbacks.context, sending);
    }
    void microphone_unavailable(const std::string &reason) override {
        callbacks.microphone_unavailable(callbacks.context, reason.c_str());
    }
    void reconnecting(uint32_t attempt, const std::string &reason) override;
};
} // namespace arc::client
