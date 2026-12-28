// SPDX-License-Identifier: MPL-2.0
#include "configuration.hpp"
#include <algorithm>
#include <cwctype>
#include <set>
#include <system_error>
#include <tuple>
#include <windows.h>

namespace arc::display {
namespace {
void check(LONG status, const char *operation) {
    if (status != ERROR_SUCCESS)
        throw std::system_error(status, std::system_category(), operation);
}

Configuration query(UINT32 flags) {
    Configuration config;
    for (;;) {
        UINT32 paths, modes;
        check(GetDisplayConfigBufferSizes(flags, &paths, &modes), "GetDisplayConfigBufferSizes");
        // QueryDisplayConfig requires both pointers even for a headless desktop.
        paths = std::max(paths, 1u);
        modes = std::max(modes, 1u);
        config.paths.resize(paths);
        config.modes.resize(modes);
        DISPLAYCONFIG_TOPOLOGY_ID topology;
        const auto status = QueryDisplayConfig(flags, &paths, config.paths.data(), &modes, config.modes.data(),
                                               flags == QDC_DATABASE_CURRENT ? &topology : nullptr);
        // Hotplug between the size query and the read can grow either array.
        if (status == ERROR_INSUFFICIENT_BUFFER)
            continue;
        check(status, "QueryDisplayConfig");
        config.paths.resize(paths);
        config.modes.resize(modes);
        return config;
    }
}

template <size_t N> std::string utf8(const WCHAR (&text)[N]) {
    const int count = int(std::find(text, text + N, L'\0') - text);
    if (!count)
        return {};
    std::string out(count * 3, '\0');
    int size = WideCharToMultiByte(CP_UTF8, 0, text, count, out.data(), int(out.size()), nullptr, nullptr);
    if (!size)
        throw std::system_error(GetLastError(), std::system_category(), "WideCharToMultiByte");
    out.resize(size);
    return out;
}

bool virtual_adapter(LUID adapter, const std::wstring &fragment) {
    if (fragment.empty())
        return false;
    DISPLAYCONFIG_ADAPTER_NAME name{};
    name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof name, adapter, 0};
    check(DisplayConfigGetDeviceInfo(&name.header), "display adapter path");
    std::wstring_view path(name.adapterDevicePath);
    return std::search(path.begin(), path.end(), fragment.begin(), fragment.end(),
                       [](wchar_t a, wchar_t b) { return std::towupper(a) == std::towupper(b); }) != path.end();
}

// DisplayConfig reports offsets from the recommended DPI step. The query
// is undocumented and some drivers do not expose it.
constexpr uint32_t steps[] = {100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500};
uint32_t scale(const DISPLAYCONFIG_PATH_SOURCE_INFO &source) {
    struct {
        DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        int32_t minimum, current, maximum;
    } dpi{};
    dpi.header = {static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3), sizeof dpi, source.adapterId, source.id};
    if (DisplayConfigGetDeviceInfo(&dpi.header) != ERROR_SUCCESS)
        return 100;
    const auto index = int64_t(dpi.current) - dpi.minimum;
    return steps[std::clamp<int64_t>(index, 0, std::size(steps) - 1)];
}
} // namespace

WindowsDisplays::WindowsDisplays(std::wstring_view instance) : fragment(instance) {
    std::replace(fragment.begin(), fragment.end(), L'\\', L'#');
}
Configuration WindowsDisplays::read(UINT32 flags) { return query(flags); }
bool WindowsDisplays::managed(LUID adapter) { return virtual_adapter(adapter, fragment); }
DWORD WindowsDisplays::boot() {
    DWORD id, size = sizeof id;
    check(RegGetValueW(HKEY_LOCAL_MACHINE,
                       LR"(SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management\PrefetchParameters)",
                       L"BootId", RRF_RT_REG_DWORD, nullptr, &id, &size), "read Windows boot ID");
    return id;
}
void WindowsDisplays::apply(Configuration config, UINT32 flags) {
    check(SetDisplayConfig(UINT32(config.paths.size()), config.paths.empty() ? nullptr : config.paths.data(),
                           UINT32(config.modes.size()), config.modes.empty() ? nullptr : config.modes.data(), flags),
          "apply display configuration");
}
int scale_step(uint32_t percent) {
    auto above = std::ranges::upper_bound(steps, percent);
    return std::max(0, int(above - steps) - 1);
}
bool WindowsDisplays::scale(const DISPLAYCONFIG_PATH_SOURCE_INFO &source, uint32_t percent) {
    struct {
        DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        int32_t minimum, current, maximum;
    } dpi{};
    dpi.header = {static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3), sizeof dpi, source.adapterId, source.id};
    if (DisplayConfigGetDeviceInfo(&dpi.header) != ERROR_SUCCESS || dpi.minimum > dpi.maximum)
        return false;
    struct {
        DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        int32_t offset;
    } set{};
    set.header = {static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4), sizeof set, source.adapterId, source.id};
    set.offset = std::clamp(dpi.minimum + scale_step(percent), dpi.minimum, dpi.maximum);
    return set.offset == dpi.current || DisplayConfigSetDeviceInfo(&set.header) == ERROR_SUCCESS;
}

std::vector<desktoparc::v1::HostMonitor> monitors(std::wstring_view instance_id, TargetOrder *order) {
    if (order)
        order->clear();
    WindowsDisplays displays(instance_id);
    const auto config = query(QDC_ONLY_ACTIVE_PATHS);
    std::vector<desktoparc::v1::HostMonitor> result;
    std::set<std::tuple<LONG, DWORD, UINT32>> seen;
    for (const auto &path : config.paths) {
        const auto &source = path.sourceInfo;
        const auto &target = path.targetInfo;
        if (source.modeInfoIdx >= config.modes.size())
            continue;
        const auto &mode = config.modes[source.modeInfoIdx];
        if (mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
            !seen.emplace(source.adapterId.HighPart, source.adapterId.LowPart, source.id).second)
            continue;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME device{};
        device.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof device, source.adapterId, source.id};
        check(DisplayConfigGetDeviceInfo(&device.header), "display source name");
        DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof name, target.adapterId, target.id};

        if (order)
            order->push_back({target.adapterId.HighPart, target.adapterId.LowPart, target.id});
        auto &monitor = result.emplace_back();
        monitor.set_index(uint32_t(result.size() - 1));
        monitor.set_device_name(utf8(device.viewGdiDeviceName));
        if (DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS)
            monitor.set_friendly_name(utf8(name.monitorFriendlyDeviceName));
        const auto &screen = mode.sourceMode;
        monitor.set_width_px(screen.width);
        monitor.set_height_px(screen.height);
        monitor.set_x(screen.position.x);
        monitor.set_y(screen.position.y);
        monitor.set_primary(screen.position.x == 0 && screen.position.y == 0);
        monitor.set_scale_percent(scale(source));
        const auto rate = target.refreshRate;
        if (rate.Denominator)
            monitor.set_refresh_mhz(uint32_t(uint64_t(rate.Numerator) * 1000 / rate.Denominator));
        monitor.set_is_virtual(displays.managed(target.adapterId));
    }
    return result;
}
} // namespace arc::display
