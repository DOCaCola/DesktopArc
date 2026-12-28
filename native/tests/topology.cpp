// SPDX-License-Identifier: MPL-2.0
#include "configuration.hpp"
#include "restore_keys.hpp"
#include "inventory_refresh.hpp"
#include "temp.hpp"
#include <iostream>

using namespace arc::display;
void expect(bool success) {
    if (!success)
        throw std::runtime_error("unexpected topology");
}
struct Fake final : DisplaySystem {
    DWORD id = 5;
    bool reject = false, fail = false, unreadable = false;
    Configuration active, all, database, applied;
    UINT32 last = 0;
    int reads = 0, writes = 0, scales = 0;
    Configuration read(UINT32 flags) override {
        if (unreadable)
            throw std::runtime_error("read failed");
        if (flags == QDC_DATABASE_CURRENT) {
            ++reads;
            return database;
        }
        return flags & QDC_ONLY_ACTIVE_PATHS ? active : all;
    }
    void apply(Configuration config, UINT32 flags) override {
        ++writes;
        if (fail || (reject && !config.paths.empty()))
            throw std::runtime_error("rejected");
        last = flags;
        applied = std::move(config);
    }
    DWORD boot() override { return id; }
    bool managed(LUID adapter) override { return adapter.LowPart == 7; }
    bool scale(const DISPLAYCONFIG_PATH_SOURCE_INFO &, uint32_t) override {
        ++scales;
        return true;
    }
};
void rejects(auto work) {
    try {
        work();
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("expected failure");
}
int main() try {
    using namespace std::chrono_literals;
    arc::agent::InventoryRefresh refresh;
    auto now = std::chrono::steady_clock::now();
    int published = 0;
    refresh.request();
    rejects([&] { refresh.poll(now, [] { throw std::runtime_error("adapter not ready"); }); });
    refresh.poll(now + 499ms, [&] { ++published; });
    expect(published == 0);
    refresh.poll(now + 500ms, [&] { ++published; refresh.request(); });
    refresh.poll(now + 501ms, [&] { ++published; });
    refresh.poll(now + 502ms, [&] { ++published; });
    expect(published == 2);
    arc::agent::RestoreKeys keys;
    desktoparc::v1::LocalRestoreShortcut shortcut;
    for (auto key : {VK_CONTROL, VK_MENU, VK_SHIFT, VK_F12})
        shortcut.add_virtual_keys(key);
    keys.configure(shortcut);
    expect(!keys.transition(VK_MENU, true) && !keys.transition(VK_CONTROL, true) &&
           !keys.transition(VK_SHIFT, true) && !keys.transition('X', true) &&
           keys.transition(VK_F12, true) && !keys.transition(VK_F12, true) &&
           !keys.transition(VK_F12, false) && keys.transition(VK_F12, true));
    keys.configure({});
    expect(!keys.transition(VK_F12, true));

    arc::test::Temp temp;
    auto file = temp.root / "restore.json";
    Fake os;
    os.unreadable = true;
    rejects([&] { save(os, file); });
    expect(!exists(file));
    os.unreadable = false;
    save(os, file);
    restore(os, file);
    expect(!os.reads && !os.writes);
    auto &physical = os.all.paths.emplace_back();
    physical.targetInfo.targetAvailable = TRUE;
    restore(os, file);
    expect(os.last & SDC_USE_DATABASE_CURRENT);
    remove(file);
    rejects([&] { save(os, file); });
    os.active = os.database = os.all;
    os.database.modes.emplace_back().sourceMode.width = 2560;
    save(os, file);
    os.database.modes.front().sourceMode.width = 1280;
    rejects([&] { save(os, file); });
    restore(os, file);
    expect(os.applied.modes.at(0).sourceMode.width == 2560 && exists(file));
    os.reject = true;
    restore(os, file);
    expect(os.last & SDC_USE_DATABASE_CURRENT);
    os.fail = true;
    rejects([&] { restore(os, file); });
    expect(exists(file));
    os.fail = os.reject = false;
    ++os.id;
    restore(os, file);
    expect(os.applied.paths.empty() && (os.last & SDC_USE_DATABASE_CURRENT));
    expect(activate(os, 1).empty());
    expect(scale_step(149) == 1 && scale_step(150) == 2 && scale_step(299) == 6);
    for (unsigned i = 0; i < 2; ++i) {
        DISPLAYCONFIG_PATH_INFO path{};
        path.sourceInfo.id = path.targetInfo.id = i;
        path.targetInfo.adapterId.LowPart = 7;
        path.targetInfo.targetAvailable = TRUE;
        os.all.paths.push_back(path);
        os.all.paths.push_back(path);
    }
    auto order = activate(os, 2);
    expect(order.size() == 2);
    os.active = os.applied;
    Specs specs;
    for (unsigned i = 0; i < 2; ++i) {
        auto &source = os.active.paths.at(i).sourceInfo;
        expect(source.modeInfoIdx == (0xffff0000u | i));
        source.modeInfoIdx = i << 16;
        os.active.modes.emplace_back().infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
        auto spec = specs.Add();
        spec->set_width_px(i ? 1600 : 1920);
        spec->set_height_px(1080);
        spec->set_refresh_mhz(59940);
        spec->set_x(i ? -960 : 960);
    }
    std::ranges::reverse(os.active.paths);
    expect(resize(os, specs, order));
    expect(os.applied.modes.at(0).sourceMode.width == 1920 && os.applied.modes.at(1).sourceMode.width == 1600);
    std::vector<desktoparc::v1::HostMonitor> screens(2);
    screens[0].set_device_name("right");
    screens[1].set_device_name("left");
    for (auto &screen : screens)
        screen.set_is_virtual(true);
    auto result = applied(screens, {order[1], order[0]}, order);
    expect(result.targets(0).device_name() == "left" && result.targets(1).device_name() == "right" &&
           result.monitors(0).device_name() == "right");
    auto other = order;
    ++other[0].high;
    rejects([&] { applied(screens, other, order); });
    rejects([&] { resize(os, specs, other); });
    expect(os.scales == 2 && os.applied.modes[1].sourceMode.position.x == -1920 &&
           os.applied.paths[1].targetInfo.refreshRate.Numerator == 60);
    os.active.paths.pop_back();
    rejects([&] { resize(os, specs, order); });
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
