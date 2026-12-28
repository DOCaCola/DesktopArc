// SPDX-License-Identifier: MPL-2.0
#include "converter.hpp"
#include "hardware.hpp"
#include "kmt.hpp"
#include "vpl_parameters.hpp"
#include <d3d11_4.h>
#include <filesystem>
#include <vpl/mfxmemory.h>

namespace arc::encode {
namespace {
using namespace std::chrono_literals;
// D3DDDI_QUERYREGISTRY_INFO from d3dukmdt.h, with enough space for a
// full driver path. The adapter key belongs to the capture GPU's driver.
struct RegistryQuery {
    UINT type = 1, flags = 0; // D3DDDI_QUERYREGISTRY_ADAPTERKEY
    wchar_t name[MAX_PATH] = L"DriverStorePathForVPL";
    ULONG value_type = REG_SZ, physical_index = 0, bytes = 0, status = 0;
    alignas(8) wchar_t path[32768]{};
};
static_assert(offsetof(RegistryQuery, path) == 544);
std::filesystem::path library_path(LUID luid) {
    KmtOpenAdapter opened{luid, 0};
    if (D3DKMTOpenAdapterFromLuid(&opened) < 0)
        throw std::runtime_error("cannot open the Intel adapter");
    const KmtCloseAdapter close{opened.adapter};
    OnExit release{[&] { D3DKMTCloseAdapter(&close); }};
    RegistryQuery value;
    constexpr int query_registry = 48;
    const KmtQueryAdapter query{opened.adapter, query_registry, &value, sizeof(value)};
    if (D3DKMTQueryAdapterInfo(&query) < 0 || value.status || !value.bytes ||
        value.bytes > sizeof(value.path) || value.bytes % sizeof(wchar_t))
        throw std::runtime_error("the Intel driver does not report a VPL runtime");
    const auto end = std::find(value.path, value.path + value.bytes / sizeof(wchar_t), wchar_t{});
    std::filesystem::path folder(value.path, end);
    if (!folder.is_absolute())
        throw std::runtime_error("invalid Intel VPL runtime directory");
    return folder / L"libmfx64-gen.dll";
}
struct Runtime {
    Driver library;
    explicit Runtime(const std::filesystem::path &path)
        : library(path.c_str(), LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR) {}
    decltype(&MFXInitialize) initialize = library.get<decltype(initialize)>("MFXInitialize");
    decltype(&MFXClose) close = library.get<decltype(close)>("MFXClose");
    decltype(&MFXVideoCORE_SetHandle) bind = library.get<decltype(bind)>("MFXVideoCORE_SetHandle");
    decltype(&MFXVideoCORE_SyncOperation) sync = library.get<decltype(sync)>("MFXVideoCORE_SyncOperation");
    decltype(&MFXVideoENCODE_Query) query = library.get<decltype(query)>("MFXVideoENCODE_Query");
    decltype(&MFXVideoENCODE_Init) init = library.get<decltype(init)>("MFXVideoENCODE_Init");
    decltype(&MFXVideoENCODE_Reset) reset = library.get<decltype(reset)>("MFXVideoENCODE_Reset");
    decltype(&MFXVideoENCODE_GetVideoParam) settings = library.get<decltype(settings)>("MFXVideoENCODE_GetVideoParam");
    decltype(&MFXVideoENCODE_Close) finish = library.get<decltype(finish)>("MFXVideoENCODE_Close");
    decltype(&MFXVideoENCODE_EncodeFrameAsync) encode =
        library.get<decltype(encode)>("MFXVideoENCODE_EncodeFrameAsync");
    decltype(&MFXMemory_GetSurfaceForEncode) surface =
        library.get<decltype(surface)>("MFXMemory_GetSurfaceForEncode");
};
const Runtime &runtime(LUID luid) {
    static std::mutex mutex;
    static std::map<std::filesystem::path, Runtime> drivers;
    auto path = library_path(luid);
    std::lock_guard lock(mutex);
    return drivers.try_emplace(path, path).first->second;
}
void require(mfxStatus status, const char *action) {
    if (status < 0)
        throw std::runtime_error(std::string("Intel VPL ") + action + " failed with status " + std::to_string(status));
}
struct Session {
    const Runtime &api;
    mfxSession handle = nullptr;
    bool encoding = false;
    Session(const Adapter &adapter, ID3D11Device &device) : api(runtime(adapter.description.AdapterLuid)) {
        ComPtr<ID3D11DeviceContext> context;
        device.GetImmediateContext(&context);
        ComPtr<ID3D11Multithread> sharing;
        check(context.As(&sharing), "share the D3D11 context with Intel VPL");
        sharing->SetMultithreadProtected(TRUE);
        mfxInitializationParam init{};
        init.AccelerationMode = MFX_ACCEL_MODE_VIA_D3D11;
        init.VendorImplID = adapter.index;
        require(api.initialize(init, &handle), "open session");
        auto status = api.bind(handle, MFX_HANDLE_D3D11_DEVICE, &device);
        if (status < 0) {
            api.close(handle);
            require(status, "bind D3D11 device");
        }
    }
    Session(const Session &) = delete;
    ~Session() {
        if (encoding)
            api.finish(handle);
        api.close(handle);
    }
};
Adapter capture_adapter(ID3D11Device &device) {
    DXGI_ADAPTER_DESC desc;
    check(adapter_of(device)->GetDesc(&desc), "identify the Intel GPU");
    return Adapter(desc.AdapterLuid);
}

class Vpl {
    ID3D11DeviceContext &context;
    vpl::Parameters parameters;
    std::unique_ptr<Converter> ayuv;
    std::unique_ptr<Yuv444> y410;
    std::vector<uint8_t> buffer;
    mfxBitstream bits{};
    Session session;

    void resize() {
        mfxVideoParam current{};
        require(session.api.settings(session.handle, &current), "read the encoder settings");
        if (!parameters.matches(current.mfx))
            throw std::runtime_error("Intel VPL changed the requested HEVC format");
        auto bytes = size_t(current.mfx.BufferSizeInKB) * std::max<unsigned>(1, current.mfx.BRCParamMultiplier) * 1000;
        if (bytes > UINT32_MAX)
            throw std::length_error("Intel VPL bitstream buffer is too large");
        if (buffer.size() < bytes)
            buffer.resize(bytes);
        bits.Data = buffer.data();
        bits.MaxLength = mfxU32(buffer.size());
    }

  public:
    Vpl(ID3D11Device &device, ID3D11DeviceContext &context, const Settings &settings)
        : context(context), parameters(settings), buffer(size_t(settings.coded_width()) * settings.coded_height() * 4),
          session(capture_adapter(device), device) {
        require(session.api.init(session.handle, &parameters.video), "initialize HEVC");
        session.encoding = true;
        resize();
        if (settings.bit_depth == 10)
            y410 = std::make_unique<Yuv444>(device, context, settings, Layout::Y410);
        else
            ayuv = std::make_unique<Converter>(device, context, settings);
    }
    ID3D11Texture2D &convert(ID3D11Texture2D &picture) {
        return y410 ? y410->convert(picture) : ayuv->convert(picture);
    }
    void rate(uint64_t kbps) {
        parameters.rate(kbps);
        require(session.api.reset(session.handle, &parameters.video), "change bitrate");
        resize();
    }
    void compress(ID3D11Texture2D &input, uint64_t, FrameKind kind, auto deliver) {
        const auto &api = session.api;
        auto handle = session.handle;
        mfxFrameSurface1 *surface;
        require(api.surface(handle, &surface), "acquire a surface");
        OnExit release{[&] { surface->FrameInterface->Release(surface); }};
        mfxHDL texture;
        mfxResourceType type;
        require(surface->FrameInterface->GetNativeHandle(surface, &texture, &type), "open the surface");
        if (type != MFX_RESOURCE_DX11_TEXTURE)
            throw std::runtime_error("Intel VPL did not return a D3D11 texture");
        auto &info = parameters.video.mfx.FrameInfo;
        D3D11_BOX area{0, 0, 0, info.CropW, info.CropH, 1};
        context.CopySubresourceRegion(static_cast<ID3D11Texture2D *>(texture), 0, 0, 0, 0, &input, 0, &area);
        mfxEncodeCtrl control{};
        control.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF | MFX_FRAMETYPE_IDR;
        mfxSyncPoint sync = nullptr;
        bits.DataOffset = bits.DataLength = 0;
        using Clock = std::chrono::steady_clock;
        auto deadline = Clock::now() + 1s;
        for (;;) {
            auto status = api.encode(handle, kind == FrameKind::Keyframe ? &control : nullptr, surface, &bits, &sync);
            if (status != MFX_WRN_DEVICE_BUSY) {
                require(status, "encode a picture");
                break;
            }
            if (Clock::now() >= deadline)
                throw std::runtime_error("Intel VPL stayed busy");
            std::this_thread::sleep_for(1ms);
        }
        auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (!sync || left <= 0 || api.sync(handle, sync, mfxU32(left)) != MFX_ERR_NONE)
            throw std::runtime_error("Intel VPL did not complete the picture");
        if (!bits.DataLength || size_t(bits.DataOffset) + bits.DataLength > buffer.size())
            throw std::runtime_error("Intel VPL returned an invalid bitstream");
        deliver({{bits.Data + bits.DataOffset, bits.DataLength}, (bits.FrameType & MFX_FRAMETYPE_IDR) != 0});
    }
};
} // namespace

std::vector<Candidate> vpl_encoders(const Adapter &adapter) {
    ComPtr<ID3D11Device> device;
    auto level = D3D_FEATURE_LEVEL_11_0;
    check(D3D11CreateDevice(adapter.gpu.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                            &level, 1, D3D11_SDK_VERSION, &device, nullptr, nullptr), "probe Intel GPU");
    Session session(adapter, *device.Get());
    std::vector<Candidate> result;
    for (unsigned depth : {8u, 10u}) {
        Settings settings{1920, 1080, 60, 20000, depth, desktoparc::v1::CHROMA_FORMAT_444, false};
        vpl::Parameters request(settings), answer(settings);
        if (session.api.query(session.handle, &request.video, &answer.video) < 0 ||
            !request.matches(answer.video.mfx))
            continue;
        UINT flags;
        if (depth == 8 ? !can_convert(*device.Get(), settings)
                       : FAILED(device->CheckFormatSupport(DXGI_FORMAT_Y410, &flags)) ||
                             !(flags & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW))
            continue;
        result.push_back(hevc444<Vpl>("Intel VPL HEVC 4:4:4 on " + adapter.name(), depth));
    }
    return result;
}
} // namespace arc::encode
