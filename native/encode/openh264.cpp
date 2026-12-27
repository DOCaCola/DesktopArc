// SPDX-License-Identifier: MPL-2.0
#include "openh264.hpp"
#include "agent.hpp"
#include "direct3d.hpp"
#include "encode_thread.hpp"
#include "i420.hpp"
#include <algorithm>
#include <array>
#include <bcrypt.h>
#include <wels/codec_api.h>

namespace arc::encode {
namespace pb = desktoparc::v1;
namespace {
// SHA-256 of Cisco's builds of the versions 2.6.0 and 2.7.0
constexpr std::string_view builds[]{
#ifdef _M_ARM64
    "fb75103938f4f47d119b983e06334df41a803bc72fb5c46e3623f6fea5782732",
    "2f8f11a40d1450fd5c7afc1c5e38b9f6ba6c95c47582845b16c0bfe154ed75a4",
#else
    "2076cb5675ec6c1a4c70e7a2a322552f547b6eeed649d6dfcd9e02a543b24691",
    "0ef5e7f3b38753b15c13afa0418d4d7805fa228e6adfd3e425bbf758cff1c288",
#endif
};
void check(BOOL result, const char *operation) {
    if (!result)
        throw std::system_error(int(GetLastError()), std::system_category(), operation);
}
void require(int result, const char *operation) {
    if (result != cmResultSuccess)
        throw std::runtime_error("OpenH264 returned " + std::to_string(result) + " while it had to " + operation);
}
std::string digest(HANDLE file) {
    LARGE_INTEGER size;
    check(GetFileSizeEx(file, &size), "read the OpenH264 library");
    std::vector<UCHAR> bytes(size_t(size.QuadPart));
    DWORD count;
    check(ReadFile(file, bytes.data(), DWORD(bytes.size()), &count, nullptr), "read the OpenH264 library");
    std::array<UCHAR, 32> hash;
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, bytes.data(), count, hash.data(), ULONG(hash.size())) < 0)
        throw std::runtime_error("Windows cannot hash the OpenH264 library");
    std::string text;
    for (auto byte : hash)
        for (auto part : {byte >> 4, byte & 15})
            text += "0123456789abcdef"[part];
    return text;
}
class Library {
    struct Close {
        void operator()(HANDLE file) const { CloseHandle(file); }
    };
    struct Unload {
        void operator()(HMODULE library) const { FreeLibrary(library); }
    };
    std::unique_ptr<std::remove_pointer_t<HMODULE>, Unload> library;

  public:
    explicit Library(const std::filesystem::path &path) {
        // Nobody can replace the file while it is open here.
        const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        check(handle != INVALID_HANDLE_VALUE, "open the OpenH264 library");
        const std::unique_ptr<void, Close> file(handle);
        if (std::ranges::find(builds, digest(handle)) == std::end(builds))
            throw std::runtime_error("the OpenH264 library is not one of Cisco's builds");
        library.reset(LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        check(library != nullptr, "load the OpenH264 library");
    }
    template <class Function> Function *function(const char *name) const {
        const auto address = GetProcAddress(library.get(), name);
        check(address != nullptr, "find a function of OpenH264");
        return reinterpret_cast<Function *>(reinterpret_cast<void *>(address));
    }
};
class OpenH264 : public Encoder {
    const Library library;
    const std::unique_ptr<ISVCEncoder, decltype(&WelsDestroySVCEncoder)> encoder;
    ComPtr<ID3D11DeviceContext> context;
    // The processor cannot read the picture of the capture.
    ComPtr<ID3D11Texture2D> copy;
    const uint32_t width, height;
    uint32_t kbps;
    std::vector<uint8_t> planes, video;
    const Sink sink;
    EncodeThread thread;

    static ISVCEncoder *create(const Library &library) {
        ISVCEncoder *result = nullptr;
        require(library.function<decltype(WelsCreateSVCEncoder)>("WelsCreateSVCEncoder")(&result), "start");
        return result;
    }
    void apply_rate(uint32_t value) {
        SBitrateInfo rate{SPATIAL_LAYER_ALL, int(value * 1000)};
        require(encoder->SetOption(ENCODER_OPTION_BITRATE, &rate), "change the bitrate");
    }
    void read(ID3D11Texture2D &picture) {
        context->CopyResource(copy.Get(), &picture);
        D3D11_MAPPED_SUBRESOURCE pixels;
        encode::check(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &pixels), "read a picture");
        convert_to_i420(static_cast<const uint8_t *>(pixels.pData), pixels.RowPitch, width, height, planes.data());
        context->Unmap(copy.Get(), 0);
    }
    void compress(uint64_t captured, uint64_t started, FrameKind kind) {
        if (kind == FrameKind::Keyframe)
            require(encoder->ForceIntraFrame(true), "start with a keyframe");
        if (kind == FrameKind::Refinement)
            apply_rate(kbps * refinement_factor);
        SSourcePicture picture{};
        picture.iColorFormat = videoFormatI420;
        picture.iPicWidth = int(width);
        picture.iPicHeight = int(height);
        picture.iStride[0] = int(width);
        picture.iStride[1] = picture.iStride[2] = int(width / 2);
        picture.pData[0] = planes.data();
        picture.pData[1] = picture.pData[0] + size_t(width) * height;
        picture.pData[2] = picture.pData[1] + size_t(width / 2) * (height / 2);
        SFrameBSInfo result{};
        require(encoder->EncodeFrame(&picture, &result), "encode a picture");
        if (kind == FrameKind::Refinement)
            apply_rate(kbps);
        // At a low bitrate it leaves out pictures.
        if (result.eFrameType == videoFrameTypeSkip)
            return;
        video.clear();
        for (int n = 0; n < result.iLayerNum; ++n) {
            const auto &layer = result.sLayerInfo[n];
            size_t size = 0;
            for (int part = 0; part < layer.iNalCount; ++part)
                size += size_t(layer.pNalLengthInByte[part]);
            video.insert(video.end(), layer.pBsBuf, layer.pBsBuf + size);
        }
        sink.output({video, result.eFrameType == videoFrameTypeIDR, captured, started, ipc::now_micros()});
    }

  public:
    OpenH264(const std::filesystem::path &path, ID3D11Device &device, ID3D11DeviceContext &commands,
             const Settings &settings, Sink receiver)
        : library(path),
          encoder(create(library), library.function<decltype(WelsDestroySVCEncoder)>("WelsDestroySVCEncoder")),
          context(&commands), width(settings.coded_width()), height(settings.coded_height()),
          kbps(settings.bitrate_kbps), planes(size_t(width) * height * 3 / 2), sink(std::move(receiver)),
          thread(sink.ready) {
        D3D11_TEXTURE2D_DESC format{};
        format.Width = settings.width;
        format.Height = settings.height;
        format.MipLevels = format.ArraySize = 1;
        format.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        format.SampleDesc.Count = 1;
        format.Usage = D3D11_USAGE_STAGING;
        format.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        encode::check(device.CreateTexture2D(&format, nullptr, &copy), "create a picture for the processor");

        SEncParamExt options;
        require(encoder->GetDefaultParams(&options), "list its options");
        options.iUsageType = SCREEN_CONTENT_REAL_TIME;
        options.iPicWidth = int(width);
        options.iPicHeight = int(height);
        options.iTargetBitrate = int(kbps * 1000);
        options.iRCMode = RC_BITRATE_MODE;
        options.fMaxFrameRate = float(settings.frame_rate);
        options.iComplexityMode = MEDIUM_COMPLEXITY;
        options.eSpsPpsIdStrategy = CONSTANT_ID;
        options.bEnableFrameSkip = true;
        options.iMinQp = 0;
        options.iMaxQp = 51;
        // The library chooses the number of threads.
        options.iMultipleThreadIdc = 0;
        auto &layer = options.sSpatialLayers[0];
        layer.iVideoWidth = options.iPicWidth;
        layer.iVideoHeight = options.iPicHeight;
        layer.fFrameRate = options.fMaxFrameRate;
        layer.iSpatialBitrate = layer.iMaxSpatialBitrate = options.iTargetBitrate;
        layer.sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;
        layer.sSliceArgument.uiSliceNum = 1;
        layer.bVideoSignalTypePresent = layer.bColorDescriptionPresent = true;
        layer.uiColorPrimaries = CP_BT709;
        layer.uiTransferCharacteristics = TRC_BT709;
        layer.uiColorMatrix = CM_BT709;
        require(encoder->InitializeExt(&options), "take its options");
        int quiet = WELS_LOG_QUIET;
        require(encoder->SetOption(ENCODER_OPTION_TRACE_LEVEL, &quiet), "keep quiet");
    }
    bool ready() override { return thread.ready(); }
    void encode(ID3D11Texture2D &picture, uint64_t captured, FrameKind kind) override {
        const auto started = ipc::now_micros();
        read(picture);
        thread.start([this, captured, started, kind] { compress(captured, started, kind); });
    }
    void set_bitrate(uint32_t value) override {
        apply_rate(value);
        kbps = value;
    }
};
} // namespace

Candidate openh264_encoder(const std::filesystem::path &library) {
    pb::CodecCapability capability;
    capability.set_codec(pb::CODEC_H264);
    capability.set_chroma(pb::CHROMA_FORMAT_420);
    capability.set_bit_depth(8);
    capability.set_name("OpenH264");
    return {capability, [library](auto &device, auto &context, auto &settings, Sink sink) {
                return std::make_unique<OpenH264>(library, device, context, settings, std::move(sink));
            }};
}
} // namespace arc::encode
