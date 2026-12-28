// SPDX-License-Identifier: MPL-2.0
#include "vpl_parameters.hpp"
#include <iostream>

using namespace arc::encode;
void require(bool ok, const char *what) {
    if (!ok)
        throw std::runtime_error(what);
}
int main() try {
    for (auto depth : {8u, 10u}) {
        const Settings settings{1367, 769, 120, 20000, depth, desktoparc::v1::CHROMA_FORMAT_444, depth == 10};
        vpl::Parameters params(settings);
        auto &video = params.video;
        auto &mfx = video.mfx;
        auto &info = mfx.FrameInfo;
        require(video.AsyncDepth == 1 && video.IOPattern == MFX_IOPATTERN_IN_VIDEO_MEMORY, "surface pool");
        require(video.NumExtParam == 2 && video.ExtParam[0] == &params.coding.Header &&
                video.ExtParam[1] == &params.signal.Header, "VPL extension lifetimes");
        require(info.CropW == 1366 && info.CropH == 768 && info.Width == 1376 && info.Height == 768, "crop");
        require(mfx.CodecId == MFX_CODEC_HEVC && mfx.CodecProfile == MFX_PROFILE_HEVC_REXT &&
                info.ChromaFormat == MFX_CHROMAFORMAT_YUV444 && info.BitDepthLuma == depth &&
                info.FourCC == (depth == 10 ? MFX_FOURCC_Y410 : MFX_FOURCC_AYUV), "HEVC 4:4:4");
        require(mfx.GopRefDist == 1 && mfx.GopPicSize == 65535 && mfx.IdrInterval == 1, "low latency GOP");
        require(params.coding.NalHrdConformance == MFX_CODINGOPTION_OFF, "live rate changes");
        require(params.signal.ColourPrimaries == (settings.hdr ? 9 : 1) &&
                params.signal.MatrixCoefficients == (settings.hdr ? 9 : 1) &&
                params.signal.TransferCharacteristics == (settings.hdr ? 16 : 1), "color signal");
        require(params.matches(mfx), "accept supported output");
        auto changed = mfx;
        changed.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
        require(!params.matches(changed), "reject chroma substitution");
        changed = mfx;
        changed.FrameInfo.BitDepthChroma = 0;
        require(!params.matches(changed), "reject depth substitution");
        params.rate(settings.bitrate_kbps * refinement_factor);
        require(mfx.TargetKbps * mfx.BRCParamMultiplier == 320000 && mfx.MaxKbps == mfx.TargetKbps &&
                mfx.BufferSizeInKB == 67 && mfx.InitialDelayInKB == 67, "scaled refinement rate");
        params.rate(300);
        require(mfx.BRCParamMultiplier == 1 && mfx.TargetKbps == 300 && mfx.BufferSizeInKB == 1, "low bitrate");
    }
    std::cout << "Intel VPL 4:4:4 parameter checks passed\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
