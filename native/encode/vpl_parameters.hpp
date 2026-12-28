// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "encoder.hpp"
#include <algorithm>
#include <iterator>
#include <vpl/mfxvideo.h>

namespace arc::encode::vpl {
struct Parameters {
    mfxVideoParam video{};
    mfxExtCodingOption coding{};
    mfxExtVideoSignalInfo signal{};
    mfxExtBuffer *extensions[2]{&coding.Header, &signal.Header};

    Parameters(const Parameters &) = delete;
    explicit Parameters(const Settings &settings) {
        coding.Header = {MFX_EXTBUFF_CODING_OPTION, sizeof(coding)};
        coding.NalHrdConformance = MFX_CODINGOPTION_OFF;
        signal.Header = {MFX_EXTBUFF_VIDEO_SIGNAL_INFO, sizeof(signal)};
        signal.VideoFormat = 5;
        signal.ColourDescriptionPresent = 1;
        signal.ColourPrimaries = signal.MatrixCoefficients = settings.hdr ? 9 : 1;
        signal.TransferCharacteristics = settings.hdr ? 16 : 1;
        video.AsyncDepth = 1;
        video.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
        video.ExtParam = extensions;
        video.NumExtParam = std::size(extensions);
        auto &mfx = video.mfx;
        mfx.CodecId = MFX_CODEC_HEVC;
        mfx.CodecProfile = MFX_PROFILE_HEVC_REXT;
        mfx.LowPower = MFX_CODINGOPTION_ON;
        auto &info = mfx.FrameInfo;
        info.FourCC = settings.bit_depth == 10 ? MFX_FOURCC_Y410 : MFX_FOURCC_AYUV;
        info.ChromaFormat = MFX_CHROMAFORMAT_YUV444;
        info.BitDepthChroma = info.BitDepthLuma = mfxU16(settings.bit_depth);
        info.FrameRateExtN = settings.frame_rate;
        info.FrameRateExtD = 1;
        info.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
        info.CropW = mfxU16(settings.coded_width());
        info.CropH = mfxU16(settings.coded_height());
        info.Width = (info.CropW + 15) & ~15;
        info.Height = (info.CropH + 15) & ~15;
        mfx.TargetUsage = MFX_TARGETUSAGE_BALANCED;
        mfx.GopPicSize = mfxU16(std::min(settings.frame_rate * group_seconds, 65535u));
        mfx.GopRefDist = mfx.IdrInterval = 1;
        mfx.RateControlMethod = MFX_RATECONTROL_CBR;
        rate(settings.bitrate_kbps);
    }
    void rate(uint64_t kbps) {
        auto &mfx = video.mfx;
        const auto scale = std::max<uint64_t>(1, (kbps + 65534) / 65535);
        const auto buffer = std::max<uint64_t>(1, kbps / 8 / mfx.FrameInfo.FrameRateExtN);
        mfx.BRCParamMultiplier = mfxU16(scale);
        mfx.TargetKbps = mfx.MaxKbps = mfxU16(kbps / scale);
        mfx.BufferSizeInKB = mfx.InitialDelayInKB = mfxU16((buffer + scale - 1) / scale);
    }
    bool matches(const mfxInfoMFX &actual) const {
        auto &wanted = video.mfx.FrameInfo;
        auto &info = actual.FrameInfo;
        return actual.CodecProfile == MFX_PROFILE_HEVC_REXT && info.ChromaFormat == MFX_CHROMAFORMAT_YUV444 &&
               info.FourCC == wanted.FourCC && info.BitDepthChroma == wanted.BitDepthChroma &&
               info.BitDepthLuma == wanted.BitDepthLuma;
    }
};
} // namespace arc::encode::vpl
