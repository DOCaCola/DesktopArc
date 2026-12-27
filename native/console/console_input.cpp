// SPDX-License-Identifier: MPL-2.0
#include "console_input.hpp"

namespace arc::console {
ConsoleInput::ConsoleInput(OpenInput open, std::function<uint64_t()> now_micros,
                           std::function<void(std::exception_ptr)> report)
    : now_micros(std::move(now_micros)), report(std::move(report)),
      thread([this, open = std::move(open)] { run(open); }) {}
ConsoleInput::~ConsoleInput() {
    {
        std::lock_guard lock(mutex);
        stopped = true;
    }
    changed.notify_one();
    thread.join();
}
void ConsoleInput::post(Task task) {
    {
        std::lock_guard lock(mutex);
        tasks.push_back(std::move(task));
    }
    changed.notify_one();
}
bool ConsoleInput::dispatch(const desktoparc::v1::AgentCommand &command) {
    using Command = desktoparc::v1::AgentCommand;
    switch (command.body_case()) {
    case Command::kInput:
    case Command::kPointer: {
        const auto &records = command.has_input() ? command.input().records() : command.pointer().records();
        auto bytes = std::as_bytes(std::span(records));
        auto batch = InputBatch::decode({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
        post([this, batch = std::move(batch)](Injector &injector) { apply(injector, batch); });
        return true;
    }
    case Command::kFocusLockKeys:
        post([on = command.focus_lock_keys().caps_lock()](Injector &injector) { injector.sync_caps_lock(on); });
        return true;
    case Command::kReleaseAllInput:
        post(&Injector::release_all);
        return true;
    case Command::kResetInput:
        post(&Injector::reset);
        return true;
    default:
        return false;
    }
}
void ConsoleInput::set_displays(std::map<uint8_t, Area> areas) {
    post([areas = std::move(areas)](Injector &injector) { injector.set_displays(areas); });
}
// The next input can still succeed after an error.
void ConsoleInput::attempt(Injector &injector, const Task &task) {
    try {
        task(injector);
    } catch (const std::exception &) {
        report(std::current_exception());
    }
}
void ConsoleInput::apply(Injector &injector, const InputBatch &batch) {
    for (const auto &record : batch.records()) {
        attempt(injector, [&](Injector &injector) { injector.apply(record); });
        switch (record.kind) {
        case Input::KeyDown:
        case Input::KeyUp:
        case Input::Text:
            key_time = now_micros();
            break;
        case Input::PointerMove:
        case Input::RelativeMove:
        case Input::ButtonDown:
        case Input::ButtonUp:
        case Input::Wheel:
            pointer_time = now_micros();
        }
    }
    pointer_sequence = injector.last_pointer_sequence();
}
void ConsoleInput::run(const OpenInput &open) {
    Injector injector(open());
    std::unique_lock lock(mutex);
    while (!stopped) {
        auto due = injector.touch_due();
        if (tasks.empty() && Clock::now() < due) {
            if (due == Clock::time_point::max())
                changed.wait(lock);
            else
                changed.wait_until(lock, due);
            continue;
        }
        Task task = &Injector::repeat_touch;
        if (!tasks.empty()) {
            task = std::move(tasks.front());
            tasks.pop_front();
        }
        lock.unlock();
        attempt(injector, task);
        lock.lock();
    }
    lock.unlock();
    attempt(injector, &Injector::release_all);
}
} // namespace arc::console
