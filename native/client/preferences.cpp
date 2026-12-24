// SPDX-License-Identifier: MPL-2.0
#include "preferences.hpp"

namespace arc::client {
namespace pb = desktoparc::v1;

void Preferences::monitors(const google::protobuf::RepeatedPtrField<pb::HostMonitor> &list) {
    offered.clear();
    for (auto &monitor : list)
        offered.insert(monitor.index());
}
void Preferences::offer(const pb::DisplayOffer &value) {
    std::lock_guard lock(mutex);
    monitors(value.monitors());
    auto offers = [&](auto mode) { return std::ranges::find(value.modes(), mode) != value.modes().end(); };
    host_mode = offers(pb::DISPLAY_MODE_HOST_DISPLAYS);
    virtual_count = offers(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY) ? value.max_virtual_displays() : 0;
    running_virtual = false;
}
void Preferences::layout(const pb::DisplayStatus &value) {
    std::lock_guard lock(mutex);
    monitors(value.monitors());
    bool virtual_now = value.mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY;
    // A restore shortcut or a removed display can supersede an earlier
    // virtual layout. Do not recreate it on a later transport interruption.
    if (running_virtual && !virtual_now && !display_change.load(std::memory_order_relaxed) &&
        selected.mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY) {
        selected.Clear();
        selected.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        for (auto &item : value.displays())
            selected.add_host_monitor_indexes(item.monitor_index());
    }
    running_virtual = virtual_now;
}
void Preferences::select(pb::DisplayRequest value) {
    selected = std::move(value);
    display_change.store(true, std::memory_order_release);
    if (auto worker = wake.lock())
        worker->notify();
}
bool Preferences::displays(std::span<const uint32_t> ids) {
    if (ids.size() > max_displays)
        return false;
    std::lock_guard lock(mutex);
    if (!host_mode)
        return false;
    pb::DisplayRequest request;
    request.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    std::set<uint32_t> seen;
    for (auto id : ids) {
        if (!offered.contains(id) || !seen.insert(id).second)
            return false;
        request.add_host_monitor_indexes(id);
    }
    select(std::move(request));
    return true;
}
bool Preferences::virtual_displays(pb::DisplayRequest request) {
    std::lock_guard lock(mutex);
    auto count = unsigned(request.virtual_displays_size());
    if (!count || count > std::min<unsigned>(virtual_count, max_displays) ||
        (request.fit_running_modes() && count != 1) || request.ByteSizeLong() > 64 * 1024)
        return false;
    for (auto &item : request.virtual_displays())
        if (item.width_px() < 2 || item.height_px() < 2)
            return false;
    select(std::move(request));
    return true;
}
pb::DisplayRequest Preferences::take_displays(bool initial) {
    std::lock_guard lock(mutex);
    if (selected.mode() == pb::DISPLAY_MODE_UNSPECIFIED)
        selected.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    if (selected.mode() == pb::DISPLAY_MODE_HOST_DISPLAYS && !host_mode)
        throw std::runtime_error("host display mode unavailable");
    if (unsigned(selected.virtual_displays_size()) > virtual_count)
        throw std::runtime_error("virtual display mode unavailable");
    display_change.store(false, std::memory_order_relaxed);
    // Fitting only makes sense for the already running stream.
    if (initial)
        selected.set_fit_running_modes(false);
    return selected;
}
} // namespace arc::client
