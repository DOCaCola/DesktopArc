// SPDX-License-Identifier: MPL-2.0
#include "duplication.hpp"
#include "agent.hpp"
#include <algorithm>
#include <system_error>

namespace arc::capture {
namespace {
void check(HRESULT result, const char *operation) {
    if (FAILED(result))
        throw std::system_error(result, std::system_category(), operation);
}
struct Output {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput6> output;
    LUID luid() const {
        DXGI_ADAPTER_DESC1 desc;
        check(adapter->GetDesc1(&desc), "describe a display adapter");
        return desc.AdapterLuid;
    }
};
Output find(const std::wstring &name) {
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "list the display adapters");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) {
        ComPtr<IDXGIOutput> output;
        for (UINT n = 0; SUCCEEDED(adapter->EnumOutputs(n, &output)); ++n) {
            DXGI_OUTPUT_DESC desc;
            check(output->GetDesc(&desc), "describe an output");
            if (_wcsicmp(desc.DeviceName, name.c_str()))
                continue;
            Output found{adapter, {}};
            check(output.As(&found.output), "open an output");
            return found;
        }
    }
    throw NoOutput("no output has this name");
}
} // namespace

Duplicator::Duplicator(const std::wstring &name, bool hdr) {
    auto source = find(name);
    adapter_ = source.luid();
    check(source.output->GetDesc1(&output), "describe an output");
    hdr = hdr && output.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const auto level = D3D_FEATURE_LEVEL_11_0;
    check(D3D11CreateDevice(source.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, &level, 1,
                            D3D11_SDK_VERSION, &device_, nullptr, &context_),
          "create a Direct3D device");
    const auto wanted = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    check(source.output->DuplicateOutput1(device_.Get(), 0, 1, &wanted, &duplication), "duplicate an output");
    DXGI_OUTDUPL_DESC desktop;
    duplication->GetDesc(&desktop);
    format.Width = desktop.ModeDesc.Width;
    format.Height = desktop.ModeDesc.Height;
    format.MipLevels = format.ArraySize = 1;
    format.Format = wanted;
    format.SampleDesc.Count = 1;
    format.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (auto &picture : pictures)
        check(device_->CreateTexture2D(&format, nullptr, &picture), "create a picture");
}
std::optional<Captured> Duplicator::next_frame(uint32_t timeout_ms) {
    DXGI_OUTDUPL_FRAME_INFO info;
    ComPtr<IDXGIResource> frame;
    auto result = duplication->AcquireNextFrame(timeout_ms, &info, &frame);
    if (result == DXGI_ERROR_WAIT_TIMEOUT)
        return {};
    if (result == DXGI_ERROR_ACCESS_LOST)
        throw AccessLost("desktop duplication lost access");
    check(result, "wait for a frame");
    // The copy is queued on the GPU, so the frame can go back right after it.
    struct Release {
        IDXGIOutputDuplication &duplication;
        ~Release() { duplication.ReleaseFrame(); }
    } release{*duplication.Get()};
    Captured captured{.time = ipc::now_micros()};
    if (info.LastPresentTime.QuadPart && changed(info)) {
        ComPtr<ID3D11Texture2D> screen;
        check(frame.As(&screen), "read a frame");
        captured.picture = pictures[next].Get();
        next = (next + 1) % pictures.size();
        context_->CopyResource(captured.picture, screen.Get());
    }
    if (info.LastMouseUpdateTime.QuadPart)
        captured.position = PointerPosition{info.PointerPosition.Position.x, info.PointerPosition.Position.y,
                                            bool(info.PointerPosition.Visible)};
    if (info.PointerShapeBufferSize)
        captured.shape = shape(info.PointerShapeBufferSize);
    return captured;
}
// A frame without metadata counts as changed.
bool Duplicator::changed(const DXGI_OUTDUPL_FRAME_INFO &info) const {
    const auto size = info.TotalMetadataBufferSize;
    if (!size)
        return true;
    UINT used;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> moved(size / sizeof(DXGI_OUTDUPL_MOVE_RECT) + 1);
    check(duplication->GetFrameMoveRects(UINT(moved.size() * sizeof(moved[0])), moved.data(), &used),
          "read what moved");
    if (used)
        return true;
    std::vector<RECT> drawn(size / sizeof(RECT) + 1);
    check(duplication->GetFrameDirtyRects(UINT(drawn.size() * sizeof(drawn[0])), drawn.data(), &used),
          "read what changed");
    drawn.resize(used / sizeof(RECT));
    return std::ranges::any_of(drawn, [](auto &area) { return area.right > area.left && area.bottom > area.top; });
}
CursorImage Duplicator::shape(UINT size) const {
    std::vector<uint8_t> data(size);
    DXGI_OUTDUPL_POINTER_SHAPE_INFO info;
    check(duplication->GetFramePointerShape(size, data.data(), &size, &info), "read a pointer shape");
    return convert({ShapeKind(info.Type), info.Width, info.Height, info.Pitch, info.HotSpot.x, info.HotSpot.y, data});
}
LUID adapter_of(const std::wstring &name) {
    return find(name).luid();
}
} // namespace arc::capture
