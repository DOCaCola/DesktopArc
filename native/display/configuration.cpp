// SPDX-License-Identifier: MPL-2.0
#include "configuration.hpp"
#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <wincrypt.h>

namespace arc::display {
namespace {
using Json = nlohmann::json;
constexpr auto supplied = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
void require(BOOL ok, const char *what) {
    if (!ok)
        throw std::system_error(GetLastError(), std::system_category(), what);
}
template <typename T> std::string encode(const std::vector<T> &values) {
    auto bytes = reinterpret_cast<const BYTE *>(values.data());
    DWORD length = DWORD(values.size() * sizeof(T)), count = 0;
    constexpr auto format = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    require(CryptBinaryToStringA(bytes, length, format, nullptr, &count), "size display data");
    std::string text(count, 0);
    require(CryptBinaryToStringA(bytes, length, format, text.data(), &count), "encode display data");
    text.resize(count);
    return text;
}
template <typename T> std::vector<T> decode(const std::string &text) {
    DWORD count = 0;
    auto read = [&](BYTE *bytes) {
        require(CryptStringToBinaryA(text.data(), DWORD(text.size()), CRYPT_STRING_BASE64, bytes, &count,
                                     nullptr, nullptr), "decode display data");
    };
    read(nullptr);
    if (!count || count % sizeof(T))
        throw std::runtime_error("invalid display data length");
    std::vector<T> values(count / sizeof(T));
    read(reinterpret_cast<BYTE *>(values.data()));
    return values;
}
bool headless(DisplaySystem &os) {
    auto all = os.read(QDC_ALL_PATHS);
    return std::ranges::none_of(all.paths, [&](const auto &path) {
        return path.targetInfo.targetAvailable && !os.managed(path.targetInfo.adapterId);
    });
}
bool same(const auto &a, const auto &b) {
    return a.id == b.id && a.adapterId.HighPart == b.adapterId.HighPart &&
           a.adapterId.LowPart == b.adapterId.LowPart;
}
LONG relative(int a, int b) {
    const auto offset = int64_t(a) - b;
    if (offset < LONG_MIN || offset > LONG_MAX)
        throw std::invalid_argument("invalid monitor offset");
    return LONG(offset);
}
} // namespace

void save(DisplaySystem &os, const std::filesystem::path &file) {
    if (std::filesystem::exists(file))
        throw std::runtime_error("a physical display restore is pending");
    Json journal{{"boot_id", os.boot()}};
    auto active = os.read(QDC_ONLY_ACTIVE_PATHS);
    if (active.paths.empty() && headless(os)) {
        journal["headless"] = true;
    } else {
        // Exclude temporary game modes from the persistent desktop.
        auto config = os.read(QDC_DATABASE_CURRENT);
        if (config.paths.empty() || config.modes.empty() ||
            std::ranges::any_of(config.paths, [&](const auto &path) { return os.managed(path.targetInfo.adapterId); }))
            throw std::runtime_error("cannot save a physical display configuration");
        journal["paths"] = encode(config.paths);
        journal["modes"] = encode(config.modes);
    }
    const auto data = journal.dump();
    auto temp = file;
    temp += L".tmp";
    std::filesystem::create_directories(file.parent_path());
    HANDLE handle = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(handle != INVALID_HANDLE_VALUE, "open display journal");
    DWORD written = 0;
    const bool saved = WriteFile(handle, data.data(), DWORD(data.size()), &written, nullptr) &&
                       written == data.size() && FlushFileBuffers(handle);
    CloseHandle(handle);
    if (!saved)
        throw std::runtime_error("could not write display journal");
    require(MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_WRITE_THROUGH), "publish display journal");
}

void restore(DisplaySystem &os, const std::filesystem::path &file) {
    try {
        std::ifstream input(file, std::ios::binary);
        auto journal = Json::parse(input);
        if (journal.at("boot_id").get<DWORD>() == os.boot()) {
            if (journal.value("headless", false)) {
                if (headless(os))
                    return; // Disabling the adapter restores the empty desktop.
            } else {
                Configuration config{decode<DISPLAYCONFIG_PATH_INFO>(journal.at("paths")),
                                     decode<DISPLAYCONFIG_MODE_INFO>(journal.at("modes"))};
                os.apply(std::move(config), supplied | SDC_SAVE_TO_DATABASE);
                return;
            }
        }
    } catch (const std::exception &) {
        // Damaged file, unreadable boot ID or rejected paths. Ask Windows
        // for its own configuration for the currently attached monitors.
    }
    os.apply({}, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
}

TargetOrder activate(DisplaySystem &os, unsigned count) {
    TargetOrder targets;
    auto all = os.read(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE);
    Configuration chosen;
    for (auto path : all.paths) {
        if (!path.targetInfo.targetAvailable || !os.managed(path.targetInfo.adapterId))
            continue;
        if (std::ranges::any_of(chosen.paths, [&](const auto &other) {
                return same(other.sourceInfo, path.sourceInfo) || same(other.targetInfo, path.targetInfo);
            }))
            continue;
        path.flags |= DISPLAYCONFIG_PATH_ACTIVE;
        // A separate clone group per source selects an extended desktop.
        path.sourceInfo.modeInfoIdx = 0xffff0000u | UINT32(chosen.paths.size());
        path.targetInfo.modeInfoIdx = UINT32_MAX;
        const auto &target = path.targetInfo;
        targets.push_back({target.adapterId.HighPart, target.adapterId.LowPart, target.id});
        chosen.paths.push_back(path);
        if (chosen.paths.size() == count) {
            os.apply(std::move(chosen), supplied | SDC_VIRTUAL_MODE_AWARE);
            return targets;
        }
    }
    return {};
}

bool resize(DisplaySystem &os, const Specs &specs, const TargetOrder &targets) {
    auto config = os.read(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE);
    if (specs.empty() || config.paths.size() != size_t(specs.size()) || targets.size() != config.paths.size())
        throw std::runtime_error("virtual desktop changed");
    std::vector<int> slots;
    for (auto &path : config.paths) {
        const auto &target = path.targetInfo;
        auto found = std::ranges::find(targets, Target{target.adapterId.HighPart, target.adapterId.LowPart, target.id});
        if (found == targets.end())
            throw std::runtime_error("virtual display identity changed");
        slots.push_back(int(found - targets.begin()));
        auto index = path.sourceInfo.modeInfoIdx >> 16;
        if (!os.managed(path.targetInfo.adapterId) || index >= config.modes.size() ||
            config.modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            throw std::runtime_error("virtual display disappeared");
        auto &source = config.modes[index].sourceMode;
        const auto &spec = specs.Get(slots.back());
        source.width = spec.width_px();
        source.height = spec.height_px();
        source.position = {relative(spec.x(), specs.Get(0).x()), relative(spec.y(), specs.Get(0).y())};
        path.targetInfo.modeInfoIdx = UINT32_MAX;
        path.targetInfo.refreshRate = {UINT32((uint64_t(spec.refresh_mhz()) + 500) / 1000), 1};
    }
    os.apply(config, supplied | SDC_VIRTUAL_MODE_AWARE | SDC_SAVE_TO_DATABASE);
    bool scaled = true;
    for (size_t i = 0; i < slots.size(); ++i)
        scaled &= os.scale(config.paths[i].sourceInfo, specs.Get(slots[i]).scale_percent());
    return scaled;
}

desktoparc::v1::TopologyApplied applied(const std::vector<desktoparc::v1::HostMonitor> &screens,
                                       const TargetOrder &actual, const TargetOrder &requested) {
    if (screens.size() != actual.size() || requested.size() != actual.size())
        throw std::runtime_error("virtual display disappeared");
    desktoparc::v1::TopologyApplied result;
    for (const auto &screen : screens)
        *result.add_monitors() = screen;
    // Keep Windows inventory order and client stream order independent.
    for (auto &id : requested) {
        auto found = std::ranges::find(actual, id);
        if (found == actual.end() || !screens[found - actual.begin()].is_virtual())
            throw std::runtime_error("Windows reverted the virtual desktop");
        const auto &monitor = screens[found - actual.begin()];
        auto slot = result.targets_size();
        auto target = result.add_targets();
        target->set_display(slot);
        target->set_device_name(monitor.device_name());
        target->set_is_virtual(true);
        target->set_width_px(monitor.width_px());
        target->set_height_px(monitor.height_px());
    }
    return result;
}
} // namespace arc::display
