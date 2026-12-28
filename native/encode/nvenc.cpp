// SPDX-License-Identifier: MPL-2.0
#include "cuda.hpp"
#include <nvEncodeAPI-12.1.h>

namespace arc::encode {
namespace {
void require(NVENCSTATUS status, const char *action) {
    if (status != NV_ENC_SUCCESS)
        throw std::runtime_error(std::string("NVENC ") + action + " failed with status " + std::to_string(status));
}

struct Session {
    NV_ENCODE_API_FUNCTION_LIST api{};
    void *handle = nullptr;
    NV_ENC_OUTPUT_PTR output = nullptr;
    NV_ENC_REGISTERED_PTR registered = nullptr;

    explicit Session(cuda::Context &context) {
        static Driver library(L"nvEncodeAPI64.dll");
        static auto version = library.get<decltype(&NvEncodeAPIGetMaxSupportedVersion)>("NvEncodeAPIGetMaxSupportedVersion");
        static auto create = library.get<decltype(&NvEncodeAPICreateInstance)>("NvEncodeAPICreateInstance");
        uint32_t supported;
        require(version(&supported), "query version");
        if (supported < ((NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION))
            throw std::runtime_error("NVENC needs driver API 12.1");
        // Media Foundation can select a different NVENC API version in
        // this process. Set ours immediately before each session opens.
        api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        require(create(&api), "load functions");
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
        open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open.apiVersion = NVENCAPI_VERSION;
        open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        open.device = context.handle();
        require(api.nvEncOpenEncodeSessionEx(&open, &handle), "open session");
    }
    Session(const Session &) = delete;
    ~Session() {
        if (registered)
            api.nvEncUnregisterResource(handle, registered);
        if (output)
            api.nvEncDestroyBitstreamBuffer(handle, output);
        api.nvEncDestroyEncoder(handle);
    }
    bool hevc() const {
        uint32_t count;
        require(api.nvEncGetEncodeGUIDCount(handle, &count), "count codecs");
        std::vector<GUID> codecs(count);
        require(api.nvEncGetEncodeGUIDs(handle, codecs.data(), count, &count), "list codecs");
        codecs.resize(count);
        return std::ranges::find(codecs, NV_ENC_CODEC_HEVC_GUID) != codecs.end();
    }
    int capability(NV_ENC_CAPS name) const {
        NV_ENC_CAPS_PARAM query{};
        query.version = NV_ENC_CAPS_PARAM_VER;
        query.capsToQuery = name;
        int value;
        require(api.nvEncGetEncodeCaps(handle, NV_ENC_CODEC_HEVC_GUID, &query, &value), "query HEVC support");
        return value;
    }
};

class Nvenc {
    Yuv444 converter;
    cuda::Context cuda;
    NV_ENC_CONFIG config{};
    NV_ENC_RECONFIGURE_PARAMS parameters{};
    Session session;

    void configure_rate(uint64_t kbps) {
        auto &rate = config.rcParams;
        rate.averageBitRate = rate.maxBitRate = uint32_t(std::min<uint64_t>(kbps * 1000, UINT32_MAX));
        rate.vbvBufferSize = rate.vbvInitialDelay = rate.averageBitRate / parameters.reInitEncodeParams.frameRateNum;
    }
  public:
    Nvenc(ID3D11Device &device, ID3D11DeviceContext &context, const Settings &settings)
        : converter(device, context, settings, Layout::Planes), cuda(*adapter_of(device).Get()), session(cuda) {
        cuda.bind(converter.result(), settings);
        parameters.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        auto &init = parameters.reInitEncodeParams;
        init.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
        init.presetGUID = NV_ENC_PRESET_P3_GUID;
        init.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        init.encodeWidth = init.darWidth = init.maxEncodeWidth = settings.coded_width();
        init.encodeHeight = init.darHeight = init.maxEncodeHeight = settings.coded_height();
        init.frameRateNum = settings.frame_rate;
        init.frameRateDen = 1;
        init.enablePTD = 1;
        init.encodeConfig = &config;
        NV_ENC_PRESET_CONFIG preset{};
        preset.version = NV_ENC_PRESET_CONFIG_VER;
        preset.presetCfg.version = NV_ENC_CONFIG_VER;
        const auto &api = session.api;
        auto handle = session.handle;
        require(api.nvEncGetEncodePresetConfigEx(handle, init.encodeGUID, init.presetGUID, init.tuningInfo,
                                                 &preset), "read the preset");
        config = preset.presetCfg;
        config.version = NV_ENC_CONFIG_VER;
        config.profileGUID = NV_ENC_HEVC_PROFILE_FREXT_GUID;
        config.gopLength = settings.frame_rate * group_seconds;
        config.frameIntervalP = 1;
        config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        configure_rate(settings.bitrate_kbps);
        auto &hevc = config.encodeCodecConfig.hevcConfig;
        hevc.idrPeriod = config.gopLength;
        hevc.repeatSPSPPS = 1;
        hevc.chromaFormatIDC = 3;
        hevc.pixelBitDepthMinus8 = settings.bit_depth - 8;
        auto &vui = hevc.hevcVUIParameters;
        vui.videoSignalTypePresentFlag = vui.colourDescriptionPresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = 0;
        vui.colourPrimaries = settings.hdr ? NV_ENC_VUI_COLOR_PRIMARIES_BT2020 : NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics = settings.hdr ? NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084
                                                   : NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        vui.colourMatrix = settings.hdr ? NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL : NV_ENC_VUI_MATRIX_COEFFS_BT709;
        require(api.nvEncInitializeEncoder(handle, &init), "initialize HEVC");

        NV_ENC_CREATE_BITSTREAM_BUFFER buffer{};
        buffer.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        require(api.nvEncCreateBitstreamBuffer(handle, &buffer), "create bitstream");
        session.output = buffer.bitstreamBuffer;
        NV_ENC_REGISTER_RESOURCE resource{};
        resource.version = NV_ENC_REGISTER_RESOURCE_VER;
        resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
        resource.width = init.encodeWidth;
        resource.height = init.encodeHeight;
        resource.pitch = cuda.pitch();
        resource.resourceToRegister = cuda.buffer();
        resource.bufferFormat = settings.bit_depth == 10 ? NV_ENC_BUFFER_FORMAT_YUV444_10BIT
                                                         : NV_ENC_BUFFER_FORMAT_YUV444;
        resource.bufferUsage = NV_ENC_INPUT_IMAGE;
        require(api.nvEncRegisterResource(handle, &resource), "register YUV planes");
        session.registered = resource.registeredResource;
    }
    void rate(uint64_t kbps) {
        configure_rate(kbps);
        require(session.api.nvEncReconfigureEncoder(session.handle, &parameters), "change bitrate");
    }
    ID3D11Texture2D &convert(ID3D11Texture2D &picture) { return converter.convert(picture); }
    void compress(ID3D11Texture2D &, uint64_t captured, FrameKind kind, auto deliver) {
        cuda.transfer();
        const auto &api = session.api;
        auto handle = session.handle;
        NV_ENC_MAP_INPUT_RESOURCE input{};
        input.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        input.registeredResource = session.registered;
        require(api.nvEncMapInputResource(handle, &input), "map input");
        OnExit unmap{[&] { api.nvEncUnmapInputResource(handle, input.mappedResource); }};
        NV_ENC_PIC_PARAMS picture{};
        picture.version = NV_ENC_PIC_PARAMS_VER;
        picture.inputWidth = parameters.reInitEncodeParams.encodeWidth;
        picture.inputHeight = parameters.reInitEncodeParams.encodeHeight;
        if (kind == FrameKind::Keyframe)
            picture.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        picture.inputTimeStamp = captured;
        picture.inputBuffer = input.mappedResource;
        picture.bufferFmt = input.mappedBufferFmt;
        picture.outputBitstream = session.output;
        picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        require(api.nvEncEncodePicture(handle, &picture), "encode a picture");
        NV_ENC_LOCK_BITSTREAM bits{};
        bits.version = NV_ENC_LOCK_BITSTREAM_VER;
        bits.outputBitstream = session.output;
        require(api.nvEncLockBitstream(handle, &bits), "lock the bitstream");
        OnExit unlock{[&] { api.nvEncUnlockBitstream(handle, session.output); }};
        deliver({{static_cast<const uint8_t *>(bits.bitstreamBufferPtr), bits.bitstreamSizeInBytes},
                 bits.pictureType == NV_ENC_PIC_TYPE_IDR});
    }
};
} // namespace

std::vector<Candidate> nvenc_encoders(const Adapter &adapter) {
    cuda::Context cuda(*adapter.gpu.Get());
    Session session(cuda);
    if (!session.hevc() || !session.capability(NV_ENC_CAPS_SUPPORT_YUV444_ENCODE))
        return {};
    std::vector<Candidate> result;
    auto width = session.capability(NV_ENC_CAPS_WIDTH_MAX);
    auto height = session.capability(NV_ENC_CAPS_HEIGHT_MAX);
    for (auto depth : {8u, 10u}) {
        if (depth == 10 && !session.capability(NV_ENC_CAPS_SUPPORT_10BIT_ENCODE))
            continue;
        auto candidate = hevc444<Nvenc>("NVENC HEVC 4:4:4 on " + adapter.name(), depth);
        candidate.capability.set_max_width(width);
        candidate.capability.set_max_height(std::min(height, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION / 3));
        result.push_back(std::move(candidate));
    }
    return result;
}
} // namespace arc::encode
