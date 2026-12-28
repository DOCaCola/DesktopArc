// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.hpp"
#include "runtime.hpp"
#include "virtual_driver.hpp"
#include <set>

namespace arc::host {
// Inventory, agent transitions and requests run on the direct service owner thread.
class Sessions final : public ServiceEvents {
    struct Screen {
        std::string device;
        pb::StreamedDisplay track;
        bool paused = false;
        std::optional<Time> statistics_at;
    };
    struct Choice {
        pb::DisplayRequest request;
        display::VirtualLayout layout;
        uint64_t revision;
    };
    struct Viewer {
        pb::Hello hello;
        pb::StreamSettings settings;
        std::optional<display::VirtualLayout> pending_fit;
        // Only explicit requests and an announced fallback change choice.
        // active describes the tracks received, including another viewer's layout.
        std::optional<Choice> choice;
        pb::DisplayRequest active;
        bool pending = false;
        uint64_t stream = 0;
        Time signed_in_at{};
        std::map<uint32_t, Screen> screens;
        std::map<uint32_t, pb::StreamedDisplay> negotiated;
        std::string notice;
        bool network_paused = false;
        bool interrupted = false;
        bool offered = false;
        bool failed = false;
        uint32_t rate = 5000;
        double reserve = .1;
        uint32_t round_trip_us = 0;
        float loss_fraction = 0;
    };
    enum class Phase { Idle, Saving, Applying, Running, Resizing, Restoring, Refreshing };
    struct Desktop {
        std::function<std::shared_ptr<VirtualDevice>()> discover;
        std::shared_ptr<VirtualDevice> device;
        bool enabled = false, lookup_failed = false;
        bool available() const { return enabled && device; }
        mutable std::mutex adapter_mutex;
        std::wstring adapter;
        std::filesystem::path journal;
        std::vector<uint32_t> shortcut;
        Phase phase = Phase::Idle;
        bool keep_allowed = false, keep = false, stopping = false, cancel = false;
        bool attached = false, recovering = false, confirm_physical = false;
        uint64_t revision = 0;
        Time expires = Time::max(), missing = Time::max();
        bool holds_layout() const {
            return phase == Phase::Saving || phase == Phase::Applying ||
                   phase == Phase::Running || phase == Phase::Resizing;
        }
        std::optional<ConnectionId> owner;
        std::optional<display::VirtualCatalog> catalog;
        display::VirtualLayout layout;
        std::optional<pb::VirtualDisplaySpec> resizing;
        std::vector<std::string> targets;
        std::string error;
        bool busy() const { return phase != Phase::Idle && phase != Phase::Running; }
    } desktop;
    void discover();
    void topology_attached();
    void topology_lost();
    void topology_updated();
    void apply_layout(bool reuse);
    void restore_layout(std::string notice = {});
    void restored(bool success);
    bool stop_adapter() noexcept;
    void forget_journal();
    void stop_capture();
    ServiceResponse fit_pending();
    void update_mode(ConnectionId id, pb::StreamedDisplay &track, const std::string &app);
    void update_modes();
    void check_outputs();
    enum class SelectionOrigin { Client, Recovery, Reselect };
    enum class Step { Wait, Offer, Select, Follow, Recover, Show };
    Step reconcile(ConnectionId) const;
    void schedule();
    void fallback(std::string notice, std::string error = {});
    ServiceResponse display_request(ConnectionId, const pb::DisplayRequest &);
    ServiceResponse select(ConnectionId);
    uint64_t next_revision = 1;
    std::map<ConnectionId, Viewer> viewers;
    // The earliest sign-in chooses new layouts. A later viewer may
    // still carry the stream or need to finish an accepted layout.
    std::vector<ConnectionId> signed_in;
    std::optional<ConnectionId> streaming;
    struct Sample { Time at; uint64_t bytes; };
    std::map<uint32_t, Sample> samples;
    ServiceResponse follow(ConnectionId, bool negotiate);
    void take_layout(ConnectionId);
    ServiceResponse reclaim(ConnectionId, const pb::DisplayRequest &);
    bool watching(const Viewer &) const;
    void quality(const Viewer &);
    uint64_t next_stream = 1;
    std::shared_ptr<AgentCommands> commands;
    std::set<uint16_t> held_keys, held_buttons;
    uint32_t previous_session = 0;
    pb::AgentReady inventory;
    bool send(pb::AgentCommand command);
    ServiceResponse offer();
    pb::DisplayStatus status(Viewer &) const;
    void release_held();
    ServiceResponse start(ConnectionId id, pb::DisplayRequest request, SelectionOrigin = SelectionOrigin::Client);
    void feedback(Viewer &, const ipc::VideoFeedback &);
    void pause(const Screen &);
    unsigned sound_kbps = 0;
    uint32_t share(unsigned count, std::optional<ConnectionId> starting = {}) const;
    void rates(const Viewer &);

  public:
    std::function<void()> attention;
    Time local_activity = Time::min();
    void file_report(ConnectionId id, const pb::FileTransferReport &report) override {
        if (audit)
            audit->file(id, report);
    }
    void local_input(Time last) override { local_activity = last; }
    Sessions() = default;
    using Lookup = std::function<std::shared_ptr<VirtualDevice>()>;
    Sessions(const HostConfig &, std::filesystem::path data, Lookup);
    ~Sessions() override;
    std::wstring adapter() const;
    void topology_event(const pb::AgentEvent &) override;
    void ending(ConnectionId, bool lost, Time now) override;
    Time display_deadline() const override { return std::min(desktop.expires, desktop.missing); }
    void expire_displays(Time) override;
    bool shutdown_displays() override;
    AgentMedia media;
    void console_changed(std::shared_ptr<AgentCommands>, const pb::AgentReady &) override;
    void sound_rate(unsigned) override;
    ServiceResponse resume(ConnectionId) override;
    ServiceResponse reselect(ConnectionId) override;
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage) override;
    void action(ConnectionId, Action) override;
    void input(ConnectionId, std::span<const Input>) override;
    std::optional<pb::DisplayStatus> stream_started(ConnectionId, const pb::StreamStarted &) override;
    ServiceResponse stream_failed(ConnectionId, const pb::AgentError &) override;
    std::optional<pb::HostStatistics> statistics(ConnectionId, const pb::EncoderStatistics &, Time) override;
    void release(ConnectionId) noexcept override;
};
} // namespace arc::host
