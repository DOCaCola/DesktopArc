// SPDX-License-Identifier: MPL-2.0
#include "virtual_fixture.hpp"
#include <random>
#include <sstream>

namespace {
using namespace virtual_test;
struct Violation : std::runtime_error {
    using runtime_error::runtime_error;
};
struct Conn {
    Time start{};
    bool av1 = false, settings = false, requested = false, notified = false, error = false, reselect = false,
         again = false, quit = false, streamed = false, directed = false;
    pb::DisplayRequest request;
    uint64_t stream = 0;
    std::bitset<256> live, feed;
    bool has_feed = false;
    std::map<std::string, int> tracks;
    std::string last_error;
};
// Drive the same two entry points as Worker. Recovery can reuse a feed
// but only a worker request may negotiate a new one. Agent replies are
// ordered, while each viewer handles its own wakeups independently.
struct World : Fixture {
    std::mt19937 rng;
    unsigned limit;
    std::map<ConnectionId, Conn> conns;
    std::vector<std::pair<Time, bool>> departed;
    ConnectionId next_id = 1;
    size_t at = 0;
    bool headless, virt = false, crashed = false, gone = false, agent_failures;
    std::vector<pb::VirtualDisplaySpec> specs;
    uint64_t running = 0;
    std::map<uint32_t, bool> paused;
    unsigned clock = 10;
    bool settling = false;
    std::ostringstream log;
    unsigned pick(unsigned n) { return unsigned(rng() % n); }
    explicit World(unsigned seed, unsigned viewers, bool failures)
        : rng(seed), limit(viewers), headless(seed % 5 == 0), agent_failures(failures) {
        sessions.ending(1, false, std::chrono::steady_clock::now());
        publish_inventory();
        connect(false);
    }
    void publish_inventory() {
        if (virt && !device->enabled)
            virt = false;
        ready.Clear();
        auto h = viewer.client_hello.codecs(0);
        *ready.add_encoders() = h;
        h.set_codec(pb::CODEC_AV1);
        *ready.add_encoders() = h;
        auto add = [&](const std::string &name, bool v, unsigned w, unsigned hh, int i) {
            auto m = ready.add_monitors();
            m->set_index(i);
            m->set_device_name(name);
            m->set_is_virtual(v);
            m->set_primary(i == 0);
            m->set_width_px(w);
            m->set_height_px(hh);
            m->set_refresh_mhz(60000);
        };
        if (!gone && virt)
            for (size_t i = 0; i < specs.size(); ++i)
                add("virtual" + std::to_string(i), true, specs[i].width_px(), specs[i].height_px(), int(i));
        else if (!gone && !headless)
            add("physical", false, 2560, 1440, 0);
        changed(agent);
    }
    ConnectionId lead() const {
        ConnectionId best = 0;
        Time t = Time::max();
        for (auto &[id, c] : conns)
            if (c.start < t) {
                t = c.start;
                best = id;
            }
        return best;
    }
    void messages(ConnectionId id, const ServiceResponse &r) {
        auto &c = conns.at(id);
        for (auto &m : r.messages) {
            if (m.has_display_offer() && c.requested) {
                c.again = true;
                c.error = false;
                c.last_error.clear();
                c.streamed = false;
            }
            if (m.has_error()) {
                if (c.requested && !c.streamed && m.error().code() != pb::ERROR_CODE_AGENT_UNAVAILABLE)
                    c.quit = true;
                c.error = true;
                c.last_error = m.error().message();
                log << "   " << id << " error " << m.error().message() << "\n";
            }
            if (m.has_display_status()) {
                c.streamed = true;
                if (!m.display_status().notice().empty())
                    c.notified = true;
                for (auto &d : m.display_status().displays()) {
                    auto [it, fresh] = c.tracks.emplace(d.mid(), d.codec());
                    if (!fresh && it->second != d.codec())
                        throw Violation("track reused for another codec");
                }
            }
        }
    }
    void publish() {
        for (auto id : std::exchange(sessions.layout_updates, {}))
            if (conns.contains(id)) {
                conns.at(id).live.reset();
                conns.at(id).reselect = true;
            }
    }
    void recover(ConnectionId id, ServiceResponse r) {
        publish();
        messages(id, r);
        auto &c = conns.at(id);
        if (r.reselect) {
            c.reselect = true;
            return;
        }
        if (r.stream_id) {
            if (!c.has_feed || (r.input_displays & ~c.feed).any())
                throw Violation("worker require failed in recover");
            c.stream = r.stream_id;
            c.live = r.input_displays;
        }
    }
    void apply(ConnectionId id, ServiceResponse r) {
        publish();
        messages(id, r);
        auto &c = conns.at(id);
        if (!r.media && r.input_displays.any() && (!c.has_feed || (r.input_displays & ~c.feed).any()))
            throw Violation("worker require failed in apply");
        if (r.stream_id || r.media) {
            if (!r.media && !c.has_feed)
                throw Violation("stream without a feed");
            c.stream = r.stream_id;
            c.live = r.media ? std::bitset<256>(r.media->video) : std::bitset<256>(r.input_displays);
        }
        if (r.media) {
            c.has_feed = true;
            c.feed = r.media->video;
        }
    }
    std::vector<ConnectionId> ids() {
        std::vector<ConnectionId> v;
        for (auto &[id, c] : conns)
            v.push_back(id);
        return v;
    }
    void changed(std::shared_ptr<Commands> next) {
        sessions.console_changed(next, ready);
        for (auto id : ids()) {
            if (!next) {
                conns.at(id).stream = 0;
                conns.at(id).live.reset();
            }
            recover(id, sessions.resume(id));
        }
    }
    void topology(const pb::AgentEvent &event) {
        sessions.topology_event(event);
        for (auto id : ids())
            recover(id, sessions.resume(id));
    }
    void stream_error(uint64_t stream) {
        pb::AgentError error;
        error.set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
        error.set_message("lost");
        error.set_display(0);
        error.set_stream_id(stream);
        for (auto id : ids()) {
            auto &c = conns.at(id);
            if (c.stream != stream || !c.live.test(0))
                continue;
            c.live.reset(0);
            recover(id, sessions.stream_failed(id, error));
        }
    }
    void connect(bool back) {
        Conn c;
        c.av1 = pick(2);
        c.start = Time{} + std::chrono::seconds(++clock);
        auto id = next_id++;
        auto in = viewer;
        if (back && !departed.empty()) {
            auto i = pick(unsigned(departed.size()));
            std::tie(c.start, c.av1) = departed[i];
            departed.erase(departed.begin() + i);
            in.method = pb::SignIn::kResumeToken;
        }
        in.start = c.start;
        if (c.av1) {
            auto a = in.client_hello.codecs(0);
            a.set_codec(pb::CODEC_AV1);
            auto h = in.client_hello.codecs(0);
            in.client_hello.clear_codecs();
            *in.client_hello.add_codecs() = a;
            *in.client_hello.add_codecs() = h;
        }
        conns.emplace(id, c);
        log << " connect " << id << (in.method == pb::SignIn::kResumeToken ? " back" : "")
            << (c.av1 ? " av1" : "") << " start "
            << std::chrono::duration_cast<std::chrono::seconds>(c.start.time_since_epoch()).count() << "\n";
        sessions.action(id, in);
        // A returning lead directs the displays again.
        for (auto &[other, viewer] : conns)
            viewer.directed &= other == lead();
    }
    void ask(ConnectionId id) {
        auto &c = conns.at(id);
        if (!c.settings) {
            c.settings = true;
            pb::ControlMessage s;
            s.mutable_stream_settings();
            apply(id, sessions.dispatch(id, s));
        }
        pb::ControlMessage m;
        auto kind = pick(5);
        if (headless && kind < 2)
            kind = 2 + pick(2);
        bool fit = kind == 4 && c.requested && c.request.mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY;
        unsigned widths[] = {1280, 1600, 1920};
        if (kind < 2)
            m.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        else
            m = request(widths[pick(3)], fit);
        if (!fit && kind >= 2 && pick(4) == 0)
            *m.mutable_display_request()->add_virtual_displays() = m.display_request().virtual_displays(0);
        log << " ask " << id
            << (kind < 2 ? " physical"
                : fit    ? " fit "
                         : " virtual ")
            << (kind < 2 ? 0 : m.display_request().virtual_displays(0).width_px()) << " x"
            << m.display_request().virtual_displays_size() << "\n";
        if (!fit) {
            c.requested = true;
            c.notified = false;
            c.error = false;
            c.request = m.display_request();
            c.directed = lead() == id;
        }
        apply(id, sessions.dispatch(id, m));
    }
    void leave(ConnectionId id) {
        bool lost = pick(2);
        log << " leave " << id << (lost ? " lost" : "") << "\n";
        auto c = conns.at(id);
        sessions.action(id, InputReleased{});
        conns.erase(id);
        sessions.ending(id, lost, std::chrono::steady_clock::now());
        publish();
        if (lost)
            departed.emplace_back(c.start, c.av1);
    }
    bool step_agent(bool faults) {
        if (crashed) {
            crashed = false;
            agent = std::make_shared<Commands>();
            at = 0;
            log << " agent back\n";
            publish_inventory();
            return true;
        }
        if (gone && (settling || pick(3) == 0)) {
            gone = false;
            log << " monitors back\n";
            publish_inventory();
            return true;
        }
        if (at >= agent->sent.size())
            return false;
        auto command = agent->sent[at++];
        pb::AgentEvent reply;
        faults = faults && agent_failures && pick(12) == 0;
        if (command.has_save_topology()) {
            log << " agent save " << (faults ? "fails" : "") << "\n";
            if (faults) {
                excuse();
                reply.mutable_error()->set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
                reply.mutable_error()->set_message("save");
            } else {
                std::ofstream(journal) << "original";
                reply.set_topology_saved(true);
            }
            topology(reply);
        } else if (command.has_apply_topology() || command.has_resize_virtual_displays()) {
            auto &wanted = command.has_apply_topology()
                               ? command.apply_topology().virtual_displays()
                               : command.resize_virtual_displays().virtual_displays();
            log << " agent " << (command.has_apply_topology() ? "apply" : "resize")
                << (faults ? " fails" : "") << "\n";
            if (faults) {
                excuse();
                reply.mutable_error()->set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
                reply.mutable_error()->set_message("apply");
                topology(reply);
                return true;
            }
            virt = true;
            specs.assign(wanted.begin(), wanted.end());
            publish_inventory();
            auto applied = reply.mutable_topology_applied();
            *applied->mutable_monitors() = ready.monitors();
            for (auto &m : ready.monitors()) {
                auto t = applied->add_targets();
                t->set_device_name(m.device_name());
                t->set_width_px(m.width_px());
                t->set_height_px(m.height_px());
            }
            topology(reply);
        } else if (command.has_restore_topology()) {
            log << " agent restore\n";
            virt = false;
            reply.set_topology_restored(true);
            topology(reply);
        } else if (command.has_list_monitors()) {
            log << " agent list\n";
            publish_inventory();
        } else if (command.has_start_stream()) {
            running = command.start_stream().stream_id();
            auto codec = command.start_stream().encoder().codec();
            paused.clear();
            log << " agent start " << running << " codec " << codec << "\n";
            for (auto &t : command.start_stream().targets())
                if (std::ranges::find(ready.monitors(), t.device_name(), &pb::HostMonitor::device_name) ==
                    ready.monitors().end()) {
                    auto s = running;
                    log << "  target missing\n";
                    stream_error(s);
                    break;
                }
        } else if (command.has_stop_stream()) {
            running = 0;
            log << " agent stop\n";
        } else if (command.has_pause_capture())
            paused[command.pause_capture().display()] = command.pause_capture().paused();
        return true;
    }
    bool step_network(ConnectionId id) {
        auto &c = conns.at(id);
        if (c.quit) {
            if (c.last_error == "A display change is in progress.")
                throw Violation("first request refused while displays change");
            leave(id);
            return true;
        }
        if (std::exchange(c.again, false)) {
            pb::ControlMessage m;
            *m.mutable_display_request() = c.request;
            log << " ask again " << id << "\n";
            apply(id, sessions.dispatch(id, m));
            return true;
        }
        if (!std::exchange(c.reselect, false))
            return false;
        log << " reselect " << id << "\n";
        apply(id, sessions.reselect(id));
        return true;
    }
    void excuse() {
        for (auto &[id, c] : conns)
            c.notified = true;
    }
    void random_step() {
        auto r = pick(100);
        auto some = [&] {
            auto v = ids();
            return v[pick(unsigned(v.size()))];
        };
        if (r < 8 && conns.size() < limit)
            connect(pick(2));
        else if (r < 22 && !conns.empty())
            ask(some());
        else if (r < 29 && !conns.empty())
            leave(some());
        else if (r < 32 && agent_failures && running && !crashed) {
            log << " stream " << running << " fails\n";
            excuse();
            auto s = running;
            gone = true;
            publish_inventory();
            stream_error(s);
        } else if (r < 34 && !crashed) {
            log << " shortcut\n";
            excuse();
            pb::AgentEvent e;
            e.set_local_restore_requested(true);
            topology(e);
        } else if (r < 36 && agent_failures && !crashed) {
            log << " agent crash\n";
            excuse();
            crashed = true;
            running = 0;
            changed(nullptr);
        } else if (r < 70)
            step_agent(true);
        else if (!conns.empty())
            step_network(some());
    }
    void settle() {
        log << "-- settle\n";
        settling = true;
        for (int i = 0; i < 2000; ++i) {
            bool work = false;
            while (step_agent(false)) {
                work = true;
                if (++i > 2000)
                    throw Violation("endless agent commands");
            }
            for (auto id : ids())
                if (conns.contains(id))
                    work |= step_network(id);
            if (work)
                continue;
            if (sessions.display_deadline() != Time::max()) {
                log << " deadline\n";
                sessions.expire_displays(sessions.display_deadline());
                continue;
            }
            settling = false;
            return;
        }
        throw Violation("never settles");
    }
    void verify() {
        auto l = lead();
        for (auto &[id, c] : conns) {
            if (!c.requested)
                continue;
            bool sees = running && c.stream == running && c.live.any();
            if (id != l && !running)
                continue; // The lead chooses first.
            if (!sees && id != l && c.last_error.starts_with("This client cannot decode"))
                continue;
            if (!sees && !(c.error && headless))
                throw Violation(std::string(id == l ? "lead" : "viewer") + " without picture" +
                                (c.error ? " after an error (" + c.last_error + ")" : ""));
            if (sees && c.live.count() && paused[0])
                throw Violation("capture stays paused");
            if (sees && id == l && c.directed && !c.notified && !c.error) {
                bool v = c.request.mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY;
                if (v != virt)
                    throw Violation("lead's displays differ from the request");
                if (v && specs.size() != size_t(c.request.virtual_displays_size()))
                    throw Violation("lead's display count differs from the request");
            }
        }
        if (conns.empty() && ((virt && device->enabled) || running))
            throw Violation("displays or stream left without viewers");
    }
};
bool run(unsigned seed, unsigned viewers, bool faults) {
    World world(seed, viewers, faults);
    try {
        for (unsigned round = 0; round < 1 + seed % 3; ++round) {
            for (unsigned i = 0; i < 5 + seed % 60; ++i)
                world.random_step();
            world.settle();
            world.verify();
        }
        return true;
    } catch (const std::exception &error) {
        std::cerr << "seed " << seed << " viewers " << viewers << " faults " << faults << ": " << error.what()
                  << std::endl
                  << world.log.str();
        return false;
    }
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 5) {
        auto first = std::stoul(argv[1]), count = std::stoul(argv[2]);
        auto faults = std::stoul(argv[3]), viewers = std::stoul(argv[4]);
        for (unsigned i = 0; i < count; ++i)
            if (!run(first + i, viewers, faults))
                return 1;
        std::cout << count << " sequences passed" << std::endl;
        return 0;
    }
    if (argc != 1)
        return 2;
    for (unsigned viewers : {1u, 2u, 4u}) {
        for (bool faults : {false, true}) {
            for (unsigned seed : {218u, 407u, 1281u, 3004u, 3186u, 5315u, 5477u, 5576u})
                if (!run(seed, viewers, faults))
                    return 1;
            for (unsigned seed = 0; seed < 200; ++seed)
                if (!run(seed, viewers, faults))
                    return 1;
        }
    }
}
