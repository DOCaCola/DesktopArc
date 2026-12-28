// SPDX-License-Identifier: MPL-2.0
#include "console_input.hpp"
#include "input_target.hpp"
#include "input.hpp"
#include <future>
#include <iostream>
#include <source_location>

namespace {
using namespace arc;
using namespace arc::console;
using namespace std::chrono_literals;
using keys::WindowsKey;
using Kind = WindowsKey::Kind;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("input assertion at line " + std::to_string(where.line()));
}
// Records what a desktop would get. Refuses it while it is locked.
struct Log {
    std::mutex mutex;
    std::vector<InputEvent> events;
    std::vector<Clock::time_point> times;
    std::vector<PenSample> pen;
    std::vector<std::vector<TouchPoint>> frames;
    unsigned removals = 0;
    bool locked = false, caps_lock = false;
    template <typename T> T take(T Log::*list) {
        std::lock_guard guard(mutex);
        return std::exchange(this->*list, {});
    }
};
class Desktop final : public InputDesktop {
    std::shared_ptr<Log> log;
    std::unique_lock<std::mutex> open() {
        std::unique_lock guard(log->mutex);
        if (log->locked)
            throw std::runtime_error("another desktop has the input");
        return guard;
    }

  public:
    explicit Desktop(std::shared_ptr<Log> log) : log(std::move(log)) {}
    void send(std::span<const InputEvent> events) override {
        auto guard = open();
        log->events.insert(log->events.end(), events.begin(), events.end());
        log->times.insert(log->times.end(), events.size(), Clock::now());
    }
    void move_pen(const PenSample &sample) override {
        auto guard = open();
        log->pen.push_back(sample);
    }
    void touch(std::span<const TouchPoint> points) override {
        auto guard = open();
        log->frames.emplace_back(points.begin(), points.end());
    }
    void remove_devices() override { ++log->removals; }
    bool caps_lock() const override { return log->caps_lock; }
    // A layout with the letters and the line break
    std::optional<LayoutKey> key_for(char16_t unit) const override {
        if (unit == '\r')
            return LayoutKey{0x0d, 0x1c, false};
        if (unit >= 'a' && unit <= 'z')
            return LayoutKey{uint16_t(unit - 0x20), 7, false};
        if (unit >= 'A' && unit <= 'Z')
            return LayoutKey{unit, 7, true};
        return {};
    }
};
constexpr WindowsKey a{Kind::Scan, 0x1e}, control{Kind::Scan, 0x1d}, right{Kind::Extended, 0x4d};
constexpr uint16_t usage_a = 4, usage_control = 0xe0, usage_right = 0x4f;
using Events = std::vector<InputEvent>;

struct Fixture {
    std::shared_ptr<Log> log = std::make_shared<Log>();
    Injector injector{std::make_unique<Desktop>(log)};
    client::InputEncoder client;
    Fixture() { injector.set_displays({{0, {0, 0, 1920, 1080}}, {1, {-1000, 100, 0, 600}}}); }
    void send(const client::Message &message) {
        std::span bytes(reinterpret_cast<const uint8_t *>(message.data.data()), message.data.size());
        for (const auto batch = InputBatch::decode(bytes); const auto &record : batch.records())
            injector.apply(record);
    }
    Events events() { return log->take(&Log::events); }
};
void destinations() {
    check(input_target(KeyEvent{a, true}) == Target::Foreground);
    check(input_target(ButtonEvent{1, true}) == Target::Pointer);
    check(input_target(KeyEvent{a, false}) == Target::None);
    check(input_target(ButtonEvent{1, false}) == Target::None);
    check(input_target(MotionEvent{4, 5}) == Target::None);
    check(input_target(Position{4, 5}) == Target::None);
    Responsiveness state;
    check(!state.changed(0));
    check(state.changed(100) && !state.changed(100));
    check(state.changed(200) && !state.changed(200));
    check(state.changed(0) && !state.changed(0));
}
void keyboard() {
    Fixture test;
    test.send(test.client.key(usage_control, true));
    test.send(test.client.key(usage_right, true));
    test.send(test.client.key(usage_right, true));
    test.send(test.client.key(usage_a, true));
    test.send(test.client.key(usage_a, false));
    check(test.events() == Events{KeyEvent{control, true}, KeyEvent{right, true}, KeyEvent{right, true},
                                  KeyEvent{a, true}, KeyEvent{a, false}});
    // Held keys go up in the reverse order. Text cannot turn into a shortcut.
    test.send(test.client.text(U'a'));
    check(test.events() == Events{UnicodeEvent{u'a', true}, UnicodeEvent{u'a', false}});
    test.send(test.client.release_all());
    check(test.events() == Events{KeyEvent{right, false}, KeyEvent{control, false}});
    test.send(test.client.release_all());
    check(test.events().empty());

    test.injector.sync_caps_lock(false);
    check(test.events().empty());
    test.injector.sync_caps_lock(true);
    const WindowsKey caps{Kind::Scan, 0x3a};
    check(test.events() == Events{KeyEvent{caps, true}, KeyEvent{caps, false}});
}
void text() {
    Fixture test;
    const WindowsKey shift{Kind::Virtual, 0xa0}, letter{Kind::Virtual, 'B'}, enter{Kind::Virtual, 0x0d};
    test.log->times.clear();
    for (char32_t character : {U'B', U'b', U'\n', U'\u20ac', U'\U0001f600'})
        test.send(test.client.text(character));
    check(test.events() ==
          Events{KeyEvent{shift, true, 0x2a}, KeyEvent{letter, true, 7}, KeyEvent{letter, false, 7},
                 KeyEvent{shift, false, 0x2a}, KeyEvent{letter, true, 7}, KeyEvent{letter, false, 7},
                 KeyEvent{enter, true, 0x1c}, KeyEvent{enter, false, 0x1c}, UnicodeEvent{0x20ac, true},
                 UnicodeEvent{0x20ac, false}, UnicodeEvent{0xd83d, true}, UnicodeEvent{0xd83d, false},
                 UnicodeEvent{0xde00, true}, UnicodeEvent{0xde00, false}});
    auto times = test.log->take(&Log::times);
    for (size_t n = 1; n < times.size(); ++n)
        check(times[n] - times[n - 1] >= (n > 8 ? 16ms : 8ms));
}
void mouse() {
    Fixture test;
    test.send(test.client.pointer({0, 65535, 65535}));
    test.send(test.client.pointer({1, 0, 65535}));
    // Nobody streams this display.
    test.send(test.client.pointer({2, 0, 0}));
    check(test.events() == Events{Position{1919, 1079}, Position{-1000, 599}});
    check(test.injector.last_pointer_sequence() == 3);

    // Records of the unreliable channel can overtake each other.
    auto first = test.client.pointer({0, 1, 1}), second = test.client.pointer({0, 32768, 0});
    test.send(second);
    test.send(first);
    check(test.events() == Events{Position{959, 0}});

    test.send(test.client.button({0, 65535, 0}, 1, true));
    test.send(test.client.button({0, 0, 0}, 5, true));
    test.send(test.client.button({0, 0, 0}, 1, false));
    test.send(test.client.button({0, 0, 0}, 6, true));
    test.send(test.client.wheel(0, 0, -120));
    test.send(test.client.wheel(0, 1, 30));
    test.send(test.client.wheel(0, 2, 30));
    check(test.events() == Events{Position{1919, 0}, ButtonEvent{1, true}, Position{0, 0}, ButtonEvent{5, true},
                                  Position{0, 0}, ButtonEvent{1, false}, WheelEvent{false, -120},
                                  WheelEvent{true, 30}});
    test.injector.release_all();
    check(test.events() == Events{ButtonEvent{5, false}});
}
void captured_mouse() {
    Fixture test;
    test.send(test.client.move(0, 5, -7));
    auto lost = test.client.move(0, 10, 10);
    test.send(test.client.move(0, 1, 1));
    test.send(test.client.move(0, 0, 0));
    // The pointer stays where a game put it.
    test.send(test.client.button({0, 9, 9}, 2, true));
    check(test.events() == Events{MotionEvent{5, -7}, MotionEvent{11, 11}, ButtonEvent{2, true}});

    // Motion that the desktop refused goes in with the next record.
    test.log->locked = true;
    bool refused = false;
    try {
        test.send(test.client.move(0, 100, 0));
    } catch (const std::runtime_error &) {
        refused = true;
    }
    test.log->locked = false;
    test.send(test.client.move(0, 1, 0));
    check(refused && test.events() == Events{MotionEvent{101, 0}});

    // Another capture counts from zero.
    test.send(test.client.pointer({0, 0, 0}));
    test.send(test.client.move(0, 3, 4));
    check(test.events() == Events{Position{0, 0}, MotionEvent{3, 4}});

    // The next session starts its sequence and its totals again.
    test.injector.reset();
    check(test.events() == Events{ButtonEvent{2, false}} && test.log->removals == 1);
    test.client = {};
    test.send(test.client.move(0, 2, 2));
    check(test.events() == Events{MotionEvent{2, 2}});
}
void pen() {
    using enum PenSample::Contact;
    Fixture test;
    client::Pen state{{0, 65535, 0}, 2000, 370, -100, 100, false, true, false};
    test.send(test.client.pen(state));
    state.touching = state.inverted = true;
    test.send(test.client.pen(state));
    test.send(test.client.pen(state));
    state.touching = false;
    test.send(test.client.pen(state));
    const Position corner{1919, 0};
    PenSample::Tool hovering{true, false, false, 1024, 10, -90, 90}, erasing{true, true, true, 1024, 10, -90, 90},
        lifted{true, true, false, 1024, 10, -90, 90};
    check(test.log->take(&Log::pen) ==
          std::vector<PenSample>{
              {Hover, corner, hovering}, {Down, corner, erasing}, {Move, corner, erasing}, {Up, corner, lifted}});
    test.send(test.client.pen_leave(0));
    test.send(test.client.pen_leave(0));
    check(test.log->take(&Log::pen) == std::vector<PenSample>{{Leave, corner, {}}});
    state.touching = true;
    test.send(test.client.pen(state));
    test.log->take(&Log::pen);
    test.injector.release_all();
    check(test.log->take(&Log::pen) == std::vector<PenSample>{{Up, corner, {}}, {Leave, corner, {}}});
}
void touch() {
    using enum TouchPoint::Contact;
    using Frames = std::vector<std::vector<TouchPoint>>;
    Fixture test;
    check(test.injector.touch_due() == Clock::time_point::max());
    const client::Contact one{1, {0, 0, 0}}, moved{1, {0, 65535, 0}}, four{4, {0, 0, 65535}};
    const Position start{0, 0}, end{1919, 0}, bottom{0, 1079};
    auto send = [&](std::vector<client::Contact> fingers) { test.send(test.client.touch(fingers)); };
    send({four});
    send({four, one});
    auto due = test.injector.touch_due();
    check(due > Clock::now() && due <= Clock::now() + 100ms);
    test.injector.repeat_touch();
    send({moved});
    send({});
    send({});
    check(test.log->take(&Log::frames) == Frames{{{4, bottom, Down, true}},
                                                 {{4, bottom, Move}, {1, start, Down, true}},
                                                 {{4, bottom, Move}, {1, start, Move, true}},
                                                 {{1, end, Move, true}, {4, bottom, Up}},
                                                 {{1, end, Up, true}}});
    check(test.injector.touch_due() == Clock::time_point::max());
    send({one});
    test.injector.release_all();
    check(test.log->take(&Log::frames) == Frames{{{1, start, Down, true}}, {{1, start, Up, true}}});
}
void thread() {
    auto log = std::make_shared<Log>();
    std::atomic<unsigned> errors = 0;
    std::optional<ConsoleInput> input;
    input.emplace([log] { return std::make_unique<Desktop>(log); }, [] { return uint64_t(7); },
                  [&](std::exception_ptr) { ++errors; });
    input->set_displays({{0, {0, 0, 1920, 1080}}});
    auto wait = [&](auto condition) {
        for (auto end = Clock::now() + 5s; !condition(); std::this_thread::sleep_for(1ms))
            check(Clock::now() < end);
    };
    client::InputEncoder client;
    auto records = [&](const client::Message &message, bool pointer) {
        desktoparc::v1::AgentCommand command;
        (pointer ? command.mutable_pointer() : command.mutable_input())->set_records(message.data);
        check(input->dispatch(command));
    };
    check(!input->last_key_input() && !input->last_pointer_input());
    records(client.key(usage_a, true), false);
    wait([&] { return input->last_key_input() == 7; });
    check(!input->last_pointer_input());
    records(client.pointer({0, 0, 0}), true);
    wait([&] { return input->last_pointer_sequence() == 1; });
    check(input->last_pointer_input() == 7);

    // A finger that rests on the screen repeats without a record.
    const client::Contact finger{0, {0, 0, 0}};
    records(client.touch({&finger, 1}), false);
    wait([&] {
        std::lock_guard guard(log->mutex);
        return log->frames.size() >= 3;
    });
    log->take(&Log::events);

    // The thread goes on after an error.
    {
        std::lock_guard guard(log->mutex);
        log->locked = true;
    }
    records(client.key(usage_right, true), false);
    wait([&] { return errors > 0; });
    {
        std::lock_guard guard(log->mutex);
        log->locked = false;
    }
    desktoparc::v1::AgentCommand command;
    command.mutable_focus_lock_keys()->set_caps_lock(true);
    check(input->dispatch(command));
    wait([&] {
        std::lock_guard guard(log->mutex);
        return log->events.size() == 2;
    });
    command.set_list_monitors(true);
    check(!input->dispatch(command));
    log->take(&Log::events);
    log->take(&Log::frames);
    input.reset();
    check(log->events == Events{KeyEvent{right, false}, KeyEvent{a, false}});
    check(log->frames.back().at(0).contact == TouchPoint::Contact::Up);
}
} // namespace
int main() try {
    destinations();
    keyboard();
    text();
    mouse();
    captured_mouse();
    pen();
    touch();
    thread();
    std::cout << "Keyboard, mouse, pen and touch input passed\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
