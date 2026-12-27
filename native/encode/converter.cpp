// SPDX-License-Identifier: MPL-2.0
#include "converter.hpp"
#include <dxgi1_6.h>

namespace arc::encode {
namespace {
struct Format {
    DXGI_FORMAT pixels;
    DXGI_COLOR_SPACE_TYPE colors;
};
Format input_format(const Settings &settings) {
    if (settings.hdr)
        return {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709};
    return {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
}
Format output_format(const Settings &settings) {
    return {settings.chroma == desktoparc::v1::CHROMA_FORMAT_444 ? DXGI_FORMAT_AYUV
            : settings.bit_depth > 8                             ? DXGI_FORMAT_P010
                                                                 : DXGI_FORMAT_NV12,
            settings.hdr ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020
                         : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709};
}
ComPtr<ID3D11VideoProcessorEnumerator1> list_formats(ID3D11VideoDevice &device, const Settings &settings) {
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputFrameRate = content.OutputFrameRate = {settings.frame_rate, 1};
    content.InputWidth = settings.width;
    content.InputHeight = settings.height;
    content.OutputWidth = settings.coded_width();
    content.OutputHeight = settings.coded_height();
    content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    ComPtr<ID3D11VideoProcessorEnumerator> formats;
    check(device.CreateVideoProcessorEnumerator(&content, &formats), "open the video processor");
    ComPtr<ID3D11VideoProcessorEnumerator1> result;
    check(formats.As(&result), "open the formats of the video processor");
    return result;
}
bool supported(ID3D11VideoProcessorEnumerator1 &formats, const Settings &settings) {
    auto from = input_format(settings), to = output_format(settings);
    BOOL result;
    check(formats.CheckVideoProcessorFormatConversion(from.pixels, from.colors, to.pixels, to.colors, &result),
          "check a format of the video processor");
    return result;
}
} // namespace

bool can_convert(ID3D11Device &device, const Settings &settings) {
    ComPtr<ID3D11VideoDevice> video;
    check(device.QueryInterface(IID_PPV_ARGS(&video)), "open the video device");
    return supported(*list_formats(*video.Get(), settings).Get(), settings);
}
Converter::Converter(ID3D11Device &owner, ID3D11DeviceContext &commands, const Settings &settings) {
    check(owner.QueryInterface(IID_PPV_ARGS(&device)), "open the video device");
    check(commands.QueryInterface(IID_PPV_ARGS(&context)), "open the video context");
    formats = list_formats(*device.Get(), settings);
    if (!supported(*formats.Get(), settings))
        throw std::runtime_error("the video processor lacks this conversion");
    check(device->CreateVideoProcessor(formats.Get(), 0, &processor), "create a video processor");
    const auto output = output_format(settings);
    context->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, input_format(settings).colors);
    context->VideoProcessorSetOutputColorSpace1(processor.Get(), output.colors);
    const RECT source{0, 0, LONG(settings.coded_width()), LONG(settings.coded_height())};
    context->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
    D3D11_TEXTURE2D_DESC picture{};
    picture.Width = settings.coded_width();
    picture.Height = settings.coded_height();
    picture.MipLevels = picture.ArraySize = 1;
    picture.Format = output.pixels;
    picture.SampleDesc.Count = 1;
    picture.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (auto &result : results) {
        check(owner.CreateTexture2D(&picture, nullptr, &result.picture), "create a YUV picture");
        check(device->CreateVideoProcessorOutputView(result.picture.Get(), formats.Get(), &view, &result.view),
              "open a YUV picture");
    }
}
ID3D11Texture2D &Converter::convert(ID3D11Texture2D &picture) {
    auto &input = inputs[&picture];
    if (!input) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        check(device->CreateVideoProcessorInputView(&picture, formats.Get(), &view, &input), "open a picture");
    }
    auto &result = results[next];
    next = (next + 1) % results.size();
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    check(context->VideoProcessorBlt(processor.Get(), result.view.Get(), 0, 1, &stream), "convert a picture");
    return *result.picture.Get();
}
} // namespace arc::encode
