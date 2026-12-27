// SPDX-License-Identifier: MPL-2.0
#include "media_foundation.hpp"
#include "agent.hpp"
#include "converter.hpp"
#include <algorithm>
#include <codecapi.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mutex>
#include <strmif.h>
#include <thread>

// The headers of mingw-w64 lack this function of mfapi.h.
STDAPI MFTEnum2(GUID category, UINT32 flags, const MFT_REGISTER_TYPE_INFO *input,
                const MFT_REGISTER_TYPE_INFO *output, IMFAttributes *attributes, IMFActivate ***encoders,
                UINT32 *count);

namespace arc::encode {
namespace pb = desktoparc::v1;
namespace {
// MFT_ENUM_ADAPTER_LUID
constexpr GUID adapter_attribute{0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};
// eAVEncAV1VProfile_Main_420_8 and eAVEncAV1VProfile_Main_420_10
constexpr UINT32 av1_main_8 = 1, av1_main_10 = 2;

const GUID &video_format(pb::Codec codec) {
    return codec == pb::CODEC_AV1    ? MFVideoFormat_AV1
           : codec == pb::CODEC_HEVC ? MFVideoFormat_HEVC
                                     : MFVideoFormat_H264;
}
const GUID &picture_format(uint32_t bit_depth) {
    return bit_depth > 8 ? MFVideoFormat_P010 : MFVideoFormat_NV12;
}
UINT32 profile(pb::Codec codec, uint32_t bit_depth) {
    if (codec == pb::CODEC_AV1)
        return bit_depth > 8 ? av1_main_10 : av1_main_8;
    if (codec == pb::CODEC_HEVC)
        return bit_depth > 8 ? eAVEncH265VProfile_Main_420_10 : eAVEncH265VProfile_Main_420_8;
    return eAVEncH264VProfile_Main;
}
struct Found {
    ComPtr<IMFActivate> encoder;
    std::string name;
};
std::vector<Found> find(LUID adapter, pb::Codec codec, uint32_t bit_depth) {
    const MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, picture_format(bit_depth)},
        output{MFMediaType_Video, video_format(codec)};
    ComPtr<IMFAttributes> attributes;
    check(MFCreateAttributes(&attributes, 1), "describe a GPU");
    check(attributes->SetBlob(adapter_attribute, reinterpret_cast<const UINT8 *>(&adapter), sizeof(adapter)),
          "describe a GPU");
    IMFActivate **list = nullptr;
    UINT32 count = 0;
    check(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input, &output,
                   attributes.Get(), &list, &count),
          "list the encoders of a GPU");
    std::vector<Found> result(count);
    for (UINT32 n = 0; n < count; ++n)
        result[n].encoder.Attach(list[n]);
    CoTaskMemFree(list);
    for (auto &[encoder, name] : result) {
        wchar_t *text;
        UINT32 size;
        // A driver can leave the name out.
        if (FAILED(encoder->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &text, &size))) {
            name = "Media Foundation encoder";
            continue;
        }
        name.resize(size_t(size) * 3);
        name.resize(size_t(WideCharToMultiByte(CP_UTF8, 0, text, int(size), name.data(), int(name.size()), nullptr,
                                               nullptr)));
        CoTaskMemFree(text);
    }
    return result;
}
ComPtr<IMFMediaType> media_type(const GUID &format, const Settings &settings) {
    ComPtr<IMFMediaType> type;
    check(MFCreateMediaType(&type), "describe the video");
    auto set = [&](const GUID &name, UINT32 value) { check(type->SetUINT32(name, value), "describe the video"); };
    check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "describe the video");
    check(type->SetGUID(MF_MT_SUBTYPE, format), "describe the video");
    check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, settings.coded_width(), settings.coded_height()),
          "describe the video");
    check(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, settings.frame_rate, 1), "describe the video");
    set(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    set(MF_MT_YUV_MATRIX, settings.hdr ? MFVideoTransferMatrix_BT2020_10 : MFVideoTransferMatrix_BT709);
    set(MF_MT_VIDEO_PRIMARIES, settings.hdr ? MFVideoPrimaries_BT2020 : MFVideoPrimaries_BT709);
    set(MF_MT_TRANSFER_FUNCTION, settings.hdr ? MFVideoTransFunc_2084 : MFVideoTransFunc_709);
    set(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    return type;
}
// An encoder works until its shutdown, which also ends the wait for an event.
class Transform : public ComPtr<IMFTransform> {
    ComPtr<IMFShutdown> control;

  public:
    explicit Transform(IMFActivate &encoder) {
        check(encoder.ActivateObject(IID_PPV_ARGS(ReleaseAndGetAddressOf())), "start an encoder");
        check(As(&control), "start an encoder");
    }
    ~Transform() { shut_down(); }
    Transform(const Transform &) = delete;
    Transform &operator=(const Transform &) = delete;
    void shut_down() { control->Shutdown(); }
};
// Asynchronous, like all hardware encoders of Media Foundation. The encoder
// asks for pictures and announces video with events, and a thread waits for
// them. A picture goes in once the video of the one before it is out. With
// low latency the encoder needs no further picture for that.
class MediaFoundationEncoder : public Encoder {
    Converter converter;
    Sink sink;
    Transform transform;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFMediaEventGenerator> events;
    ComPtr<ICodecAPI> options;
    uint32_t kbps;
    // In units of 100 ns
    LONGLONG duration;
    bool provides_samples;
    DWORD video_size;

    std::mutex mutex;
    unsigned requests = 0;
    bool busy = false, closing = false;
    uint64_t captured, started;
    std::exception_ptr failure;
    std::jthread listener;

    HRESULT set(const GUID &option, ULONG value) {
        VARIANT variant{};
        variant.vt = VT_UI4;
        variant.ulVal = value;
        return options->SetValue(&option, &variant);
    }
    // Counts from the next picture that goes in.
    void set_rate(uint64_t rate) {
        check(set(CODECAPI_AVEncCommonMeanBitRate, ULONG(std::min<uint64_t>(rate * 1000, UINT32_MAX))),
              "set the bitrate");
    }
    void listen() {
        // The video waits for this thread.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        try {
            for (;;) {
                ComPtr<IMFMediaEvent> event;
                check(events->GetEvent(0, &event), "wait for an encoder");
                HRESULT status;
                check(event->GetStatus(&status), "wait for an encoder");
                check(status, "encode a picture");
                MediaEventType type;
                check(event->GetType(&type), "wait for an encoder");
                if (type == METransformNeedInput) {
                    std::lock_guard lock(mutex);
                    ++requests;
                } else if (type == METransformHaveOutput)
                    deliver();
                sink.ready();
            }
        } catch (...) {
            {
                std::lock_guard lock(mutex);
                if (closing)
                    return;
                failure = std::current_exception();
            }
            sink.ready();
        }
    }
    // Empty if the encoder changed the format of its video, for example after
    // it picked a profile. The video follows with the next event.
    ComPtr<IMFSample> take_video() {
        ComPtr<IMFSample> sample;
        if (!provides_samples) {
            ComPtr<IMFMediaBuffer> buffer;
            check(MFCreateSample(&sample), "prepare a sample");
            check(MFCreateMemoryBuffer(video_size, &buffer), "prepare a sample");
            check(sample->AddBuffer(buffer.Get()), "prepare a sample");
        }
        MFT_OUTPUT_DATA_BUFFER output{};
        output.pSample = sample.Get();
        DWORD status;
        std::lock_guard lock(mutex);
        const auto result = transform->ProcessOutput(0, 1, &output, &status);
        if (provides_samples)
            sample.Attach(output.pSample);
        if (output.pEvents)
            output.pEvents->Release();
        if (result == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> type;
            check(transform->GetOutputAvailableType(0, 0, &type), "follow the format of an encoder");
            check(transform->SetOutputType(0, type.Get(), 0), "follow the format of an encoder");
            return {};
        }
        check(result, "take the video of a picture");
        return sample;
    }
    void deliver() {
        const auto sample = take_video();
        if (!sample)
            return;
        const auto finished = ipc::now_micros();
        UINT32 clean = 0;
        sample->GetUINT32(MFSampleExtension_CleanPoint, &clean);
        ComPtr<IMFMediaBuffer> buffer;
        check(sample->ConvertToContiguousBuffer(&buffer), "read the video of a picture");
        BYTE *data;
        DWORD size;
        check(buffer->Lock(&data, nullptr, &size), "read the video of a picture");
        sink.output({{data, size}, clean != 0, captured, started, finished});
        buffer->Unlock();
        std::lock_guard lock(mutex);
        busy = false;
    }

  public:
    MediaFoundationEncoder(IMFActivate &encoder, pb::Codec codec, ID3D11Device &device, ID3D11DeviceContext &context,
                           const Settings &settings, Sink receiver)
        : converter(device, context, settings), sink(std::move(receiver)), transform(encoder),
          kbps(settings.bitrate_kbps), duration(10'000'000 / settings.frame_rate) {
        // The encoder uses the device on threads of its own.
        ComPtr<ID3D11Multithread> sharing;
        check(context.QueryInterface(IID_PPV_ARGS(&sharing)), "share the device with an encoder");
        sharing->SetMultithreadProtected(TRUE);
        ComPtr<IMFAttributes> attributes;
        check(transform->GetAttributes(&attributes), "configure an encoder");
        check(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE), "configure an encoder");
        check(attributes->SetUINT32(MF_LOW_LATENCY, TRUE), "configure an encoder");
        UINT token;
        check(MFCreateDXGIDeviceManager(&token, &manager), "share the device with an encoder");
        check(manager->ResetDevice(&device, token), "share the device with an encoder");
        check(transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, ULONG_PTR(manager.Get())),
              "share the device with an encoder");

        // Some encoders fix the distance of the keyframes with the formats, so
        // the formats come last.
        check(transform->QueryInterface(IID_ICodecAPI, reinterpret_cast<void **>(options.GetAddressOf())),
              "configure an encoder");
        VARIANT low_latency{};
        low_latency.vt = VT_BOOL;
        low_latency.boolVal = VARIANT_TRUE;
        check(options->SetValue(&CODECAPI_AVLowLatencyMode, &low_latency), "choose low latency");
        check(set(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR), "choose a constant bitrate");
        set_rate(kbps);
        // An encoder can refuse these two. One without a choice of B-frames
        // makes none with low latency.
        set(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        set(CODECAPI_AVEncMPVGOPSize, settings.frame_rate * group_seconds);
        auto video = media_type(video_format(codec), settings);
        check(video->SetUINT32(MF_MT_AVG_BITRATE, UINT32(std::min<uint64_t>(uint64_t(kbps) * 1000, UINT32_MAX))),
              "describe the video");
        check(video->SetUINT32(MF_MT_MPEG2_PROFILE, profile(codec, settings.bit_depth)), "describe the video");
        check(transform->SetOutputType(0, video.Get(), 0), "choose the format of the video");
        check(transform->SetInputType(0, media_type(picture_format(settings.bit_depth), settings).Get(), 0),
              "choose the format of the pictures");
        MFT_OUTPUT_STREAM_INFO info;
        check(transform->GetOutputStreamInfo(0, &info), "read the needs of an encoder");
        provides_samples = info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        video_size = std::max<DWORD>(info.cbSize, settings.coded_width() * settings.coded_height());

        check(transform.As(&events), "start an encoder");
        check(transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0), "start an encoder");
        check(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "start an encoder");
        check(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start an encoder");
        listener = std::jthread([this] { listen(); });
    }
    ~MediaFoundationEncoder() override {
        std::lock_guard lock(mutex);
        closing = true;
        transform.shut_down();
    }
    bool ready() override {
        std::lock_guard lock(mutex);
        if (failure)
            std::rethrow_exception(failure);
        return requests && !busy;
    }
    void encode(ID3D11Texture2D &picture, uint64_t time, FrameKind kind) override {
        const auto now = ipc::now_micros();
        auto &converted = converter.convert(picture);
        ComPtr<IMFMediaBuffer> buffer;
        check(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), &converted, 0, FALSE, &buffer),
              "hand over a picture");
        ComPtr<IMFSample> sample;
        check(MFCreateSample(&sample), "hand over a picture");
        check(sample->AddBuffer(buffer.Get()), "hand over a picture");
        check(sample->SetSampleTime(LONGLONG(time) * 10), "hand over a picture");
        check(sample->SetSampleDuration(duration), "hand over a picture");
        std::lock_guard lock(mutex);
        if (kind == FrameKind::Keyframe)
            check(set(CODECAPI_AVEncVideoForceKeyFrame, 1), "ask for a keyframe");
        if (kind == FrameKind::Refinement)
            set_rate(uint64_t(kbps) * refinement_factor);
        captured = time;
        started = now;
        busy = true;
        check(transform->ProcessInput(0, sample.Get(), 0), "hand over a picture");
        --requests;
        if (kind == FrameKind::Refinement)
            set_rate(kbps);
    }
    void set_bitrate(uint32_t value) override {
        std::lock_guard lock(mutex);
        set_rate(value);
        kbps = value;
    }
};
std::unique_ptr<Encoder> open(LUID adapter, const pb::CodecCapability &wanted, ID3D11Device &device,
                              ID3D11DeviceContext &context, const Settings &settings, Sink sink) {
    for (auto &[encoder, name] : find(adapter, wanted.codec(), wanted.bit_depth()))
        if (name == wanted.name())
            return std::make_unique<MediaFoundationEncoder>(*encoder.Get(), wanted.codec(), device, context, settings,
                                                            std::move(sink));
    throw std::runtime_error("the GPU no longer offers " + wanted.name());
}
} // namespace

MediaFoundation::MediaFoundation() {
    check(MFStartup(MF_VERSION, MFSTARTUP_FULL), "start Media Foundation");
}
MediaFoundation::~MediaFoundation() {
    MFShutdown();
}
std::vector<Candidate> media_foundation_encoders(LUID adapter) {
    const std::pair<pb::Codec, uint32_t> formats[]{
        {pb::CODEC_AV1, 8}, {pb::CODEC_AV1, 10}, {pb::CODEC_HEVC, 8}, {pb::CODEC_HEVC, 10}, {pb::CODEC_H264, 8}};
    std::vector<Candidate> result;
    for (auto [codec, bit_depth] : formats)
        for (auto &found : find(adapter, codec, bit_depth)) {
            pb::CodecCapability capability;
            capability.set_codec(codec);
            capability.set_chroma(pb::CHROMA_FORMAT_420);
            capability.set_bit_depth(bit_depth);
            capability.set_name(found.name);
            result.push_back({capability, [adapter, capability](auto &device, auto &context, auto &settings, Sink sink) {
                                  return open(adapter, capability, device, context, settings, std::move(sink));
                              }});
        }
    return result;
}
} // namespace arc::encode
