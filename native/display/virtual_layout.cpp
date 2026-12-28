// SPDX-License-Identifier: MPL-2.0
#include "virtual_layout.hpp"
#include <pugixml.hpp>
#include <sstream>

namespace arc::display {
namespace pb = desktoparc::v1;
namespace {
VirtualDisplaySpec bounded(VirtualDisplaySpec spec) {
    spec.set_width_px(std::min(spec.width_px(), max_virtual_width) & ~1u);
    spec.set_height_px(std::min(spec.height_px(), max_virtual_height) & ~1u);
    spec.set_scale_percent(std::clamp(spec.scale_percent(), 100u, 300u));
    if (!spec.refresh_mhz())
        spec.set_refresh_mhz(60000);
    if (!spec.width_px() || !spec.height_px() || !hz(spec.refresh_mhz()))
        throw std::invalid_argument("invalid virtual display mode");
    return spec;
}
} // namespace

VirtualLayout VirtualLayout::plan(const pb::DisplayRequest &request, std::span<const ClientScreen> screens) {
    if (request.mode() != pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY ||
        request.virtual_displays_size() > max_displays)
        throw std::invalid_argument("invalid virtual display request");
    VirtualLayout layout;
    if (request.sizing() == pb::VIRTUAL_DISPLAY_SIZING_MATCHED || request.virtual_displays().empty()) {
        if (screens.empty())
            throw std::invalid_argument("matched sizing needs a client screen");
        auto &screen = screens.front();
        VirtualDisplaySpec spec;
        spec.set_width_px(screen.width_px());
        spec.set_height_px(screen.height_px());
        spec.set_refresh_mhz(screen.refresh_mhz());
        spec.set_scale_percent(screen.scale_percent());
        layout.displays.push_back(bounded(spec));
    } else {
        for (auto &spec : request.virtual_displays())
            layout.displays.push_back(bounded(spec));
    }
    for (auto &spec : request.anticipated_sizes())
        if (spec.width_px() > 1 && spec.height_px() > 1 && (!spec.refresh_mhz() || hz(spec.refresh_mhz())))
            layout.anticipated.push_back(bounded(spec));
    return layout;
}

VirtualCatalog VirtualCatalog::build(const VirtualLayout &layout, std::span<const ClientScreen> screens) {
    std::vector<ClientScreen> bounded_screens(screens.begin(), screens.end());
    for (auto &screen : bounded_screens) {
        screen.set_width_px(std::min(screen.width_px(), max_virtual_width));
        screen.set_height_px(std::min(screen.height_px(), max_virtual_height));
        screen.set_fullscreen_width_px(std::min(screen.fullscreen_width_px(), max_virtual_width));
        screen.set_fullscreen_height_px(std::min(screen.fullscreen_height_px(), max_virtual_height));
    }
    return {unsigned(layout.displays.size()), catalog(bounded_screens, layout.displays, layout.anticipated, {})};
}
bool VirtualCatalog::serves(const VirtualLayout &layout) const {
    auto contains = [&](const VirtualDisplaySpec &spec) {
        const Mode mode{spec.width_px(), spec.height_px(), hz(spec.refresh_mhz())};
        return std::ranges::find(modes, mode) != modes.end();
    };
    return outputs >= layout.displays.size() && std::ranges::all_of(layout.displays, contains) &&
           std::ranges::all_of(layout.anticipated, contains);
}
std::optional<VirtualDisplaySpec> VirtualCatalog::fit(const VirtualLayout &layout,
                                                       const pb::DisplayStatus &current) const {
    if (layout.displays.size() != 1 || current.mode() != pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY ||
        current.displays_size() != 1 || current.displays(0).resolution_set_by_app())
        return {};
    auto spec = layout.displays.front();
    auto mode = largest_fitting(modes, spec);
    auto &active = current.displays(0);
    if (!mode || *mode == Mode{active.width_px(), active.height_px(), hz(active.refresh_mhz())})
        return {};
    spec.set_width_px(mode->width);
    spec.set_height_px(mode->height);
    return spec;
}
std::string VirtualCatalog::settings_xml() const {
    if (!outputs || outputs > max_displays || modes.empty() || modes.size() > 100)
        throw std::invalid_argument("invalid virtual display catalog");
    pugi::xml_document document;
    auto root = document.append_child("vdd_settings");
    root.append_child("monitors").append_child("count").text() = outputs;
    root.append_child("gpu").append_child("friendlyname").text() = "default";
    root.append_child("global").append_child("g_refresh_rate").text() = 60;
    auto resolutions = root.append_child("resolutions");
    for (auto mode : modes) {
        if (!mode.width || !mode.height || !mode.hz || mode.width > max_virtual_width ||
            mode.height > max_virtual_height || (mode.width | mode.height) & 1u)
            throw std::invalid_argument("invalid virtual driver mode");
        auto resolution = resolutions.append_child("resolution");
        resolution.append_child("width").text() = mode.width;
        resolution.append_child("height").text() = mode.height;
        resolution.append_child("refresh_rate").text() = mode.hz;
    }
    auto logging = root.append_child("logging");
    logging.append_child("SendLogsThroughPipe").text() = false;
    logging.append_child("logging").text() = false;
    logging.append_child("debuglogging").text() = false;
    auto colour = root.append_child("colour");
    colour.append_child("SDR10bit").text() = false;
    colour.append_child("HDRPlus").text() = false;
    colour.append_child("ColourFormat").text() = "RGB";
    auto cursor = root.append_child("cursor");
    cursor.append_child("HardwareCursor").text() = true;
    cursor.append_child("CursorMaxX").text() = 128;
    cursor.append_child("CursorMaxY").text() = 128;
    cursor.append_child("AlphaCursorSupport").text() = true;
    cursor.append_child("XorCursorSupportLevel").text() = 2;
    auto edid = root.append_child("edid");
    for (auto name : {"CustomEdid", "CustomDisplayId", "PreventSpoof", "EdidCeaOverride"})
        edid.append_child(name).text() = false;
    auto iddcx = root.append_child("iddcx");
    iddcx.append_child("D3D12SwapChain").text() = true;
    iddcx.append_child("VirtualI2c").text() = false;
    iddcx.append_child("StaticDesktopReencodeFrameCount").text() = 0;
    std::ostringstream stream;
    document.save(stream, "    ", pugi::format_default, pugi::encoding_utf8);
    return stream.str();
}
} // namespace arc::display
