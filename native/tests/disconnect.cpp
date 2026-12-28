// SPDX-License-Identifier: MPL-2.0
#include "broker_session.hpp"
#include "client_login.hpp"
#include "direct_input.hpp"
#include "media.hpp"
#include "preferences.hpp"
#include <csignal>
#include <future>
#include <iostream>

namespace {
using namespace arc;
using namespace arc::client;
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;

void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

struct Run final : SessionEvents {
    std::stop_source stop;
    DirectInput input{keys::Platform::Mac};
    Preferences preferences;
    std::string mode;
    Clock::time_point stopped{};
    unsigned pictures = 0, resumes = 0;
    std::promise<void> offered;
    void cancel() {
        stopped = Clock::now();
        stop.request_stop();
    }
    void select() {
        pb::DisplayRequest request;
        request.set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
        request.set_sizing(pb::VIRTUAL_DISPLAY_SIZING_FIXED);
        auto display = request.add_virtual_displays();
        display->set_width_px(320);
        display->set_height_px(192);
        display->set_refresh_mhz(60000);
        display->set_scale_percent(125);
        require(preferences.virtual_displays(request), "virtual selection refused");
    }
    void display_offer(const SessionAccess &, const pb::Hello &, const pb::DisplayOffer &offer, bool) override {
        if (!mode.starts_with("virtual-"))
            return;
        require(offer.monitors().empty() && offer.modes_size() == 1 &&
                    offer.modes(0) == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY && offer.max_virtual_displays(),
                "missing virtual offer");
        if (mode == "virtual-saved")
            select();
        offered.set_value();
    }
    void streaming(const pb::DisplayStatus &status) override {
        if (mode.starts_with("virtual-"))
            require(status.displays(0).is_virtual(), "expected virtual display");
    }
    void reconnecting(uint32_t, const std::string &) override { ++resumes; }
    void host_update(const HostUpdate &) override {}
    void audio_endpoints(const pb::AudioEndpoints &) override {}
    void gamepad_status(const pb::GamepadStatus &) override {}
    void gamepad_feedback(const pb::GamepadFeedback &) override {}
    void input_ownership(bool) override {}
    void lock_keys(const pb::LockKeys &) override {}
    void capture_hint(const pb::CaptureHint &) override {}
    void microphone_sending(bool) override {}
    void microphone_unavailable(const std::string &) override {}
};

void exercise(int argc, char **argv) {
    Run run;
    run.mode = argv[4];
    SessionConfig config;
    config.pin = identity::Fingerprint::parse(argv[2]);
    config.key = argv[3];
    config.timeout = 3s;
    config.bind = "127.0.0.1";
    config.paired = true;
    config.events = &run;
    config.preferences = &run.preferences;
    config.choose_displays = run.mode.starts_with("virtual-");
    std::optional<BrokerAccount> account;
    if (argc == 6) {
        BrokerRoute route;
        route.address = broker::Address::parse(argv[1]);
        route.mode = broker::Mode::Direct;
        account.emplace(client_profile(identity::Device::load_or_create(config.key), "Test"), route, nullptr);
        config.host = argv[5];
        config.account = &*account;
    } else {
        config.host = *config.bind;
        config.port = uint16_t(std::stoul(argv[1]));
    }
    ArcSignInCallbacks callbacks{};
    callbacks.context = &run;
    callbacks.ready = [](void *p, const ArcHostKey *, const char *, bool, const ArcSignInOption *, size_t) {
        static_cast<Run *>(p)->cancel();
    };
    ClientLogin login(callbacks);
    if (run.mode == "stop-login")
        config.login = &login;
    Media media(2);
    arc_client_set_video_sink(media.id(), [](void *p, uint32_t, uint32_t, bool, uint64_t, const uint8_t *, size_t) {
        auto &state = *static_cast<Run *>(p);
        if (++state.pictures == 1 && state.mode == "stop-resume")
            state.input.request_keyframe(0);
        else
            state.cancel();
    }, &run);
    auto worker = std::async(std::launch::async, [&] {
        stream(config, media, run.input, run.stop.get_token());
    });
    struct Cancel {
        std::stop_source &stop;
        ~Cancel() { stop.request_stop(); }
    } cancel{run.stop};
    if (run.mode == "virtual-menu") {
        require(run.offered.get_future().wait_for(5s) == std::future_status::ready, "no offer");
        require(worker.wait_for(config.timeout + 250ms) == std::future_status::timeout, "menu timed out");
        run.select();
    }
    try {
        worker.get();
        require(run.mode != "bad-offer", "bad offer succeeded");
    } catch (const std::exception &error) {
        if (run.mode != "bad-offer" || std::string_view(error.what()).find("untrusted DTLS") == std::string_view::npos)
            throw;
        std::cout << "bad offer rejected" << std::endl;
        return;
    }
    auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - run.stopped).count();
    std::cout << run.mode << " stop to return " << elapsed << " ms" << std::endl;
    require(run.resumes == unsigned(run.mode == "stop-resume") &&
            run.pictures == (run.mode == "stop-login" ? 0u : 1 + run.resumes), "unexpected pictures or retries");
    require(elapsed < (run.mode == "stop-login" ? 250 : account ? 500 : 1200), "disconnect exceeded bound");
}
} // namespace
int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    configure_sctp();
    exercise(argc, argv);
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
