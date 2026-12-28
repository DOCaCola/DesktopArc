// SPDX-License-Identifier: MPL-2.0
#include "clipboard_formats.hpp"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <system_error>
#include <cstring>

namespace arc::clipboard {
namespace {
using Microsoft::WRL::ComPtr;
void check(HRESULT hr) {
    if (FAILED(hr))
        throw std::system_error(hr, std::system_category(), "convert clipboard image");
}
void require(bool valid) {
    if (!valid)
        throw std::invalid_argument("invalid clipboard data");
}
ComPtr<IWICImagingFactory> factory() {
    ComPtr<IWICImagingFactory> wic;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
    return wic;
}
struct Pixels {
    UINT width, height;
    std::string bytes;
};
Pixels decode(IWICImagingFactory *wic, std::string_view bytes, const GUID &format) {
    require(!bytes.empty() && bytes.size() <= UINT32_MAX);
    ComPtr<IWICStream> stream;
    check(wic->CreateStream(&stream));
    check(stream->InitializeFromMemory(reinterpret_cast<BYTE *>(const_cast<char *>(bytes.data())), DWORD(bytes.size())));
    ComPtr<IWICBitmapDecoder> decoder;
    check(wic->CreateDecoder(format, nullptr, &decoder));
    check(decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand));
    ComPtr<IWICBitmapFrameDecode> frame;
    check(decoder->GetFrame(0, &frame));
    Pixels pixels{};
    check(frame->GetSize(&pixels.width, &pixels.height));
    const auto count = uint64_t(pixels.width) * pixels.height;
    require(count && count <= 32 * 1024 * 1024);
    ComPtr<IWICBitmapSource> bgra;
    check(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra));
    pixels.bytes.resize(count * 4);
    check(bgra->CopyPixels(nullptr, pixels.width * 4, UINT(pixels.bytes.size()),
                           reinterpret_cast<BYTE *>(pixels.bytes.data())));
    return pixels;
}
} // namespace

std::string to_unicode(std::string_view wire) {
    auto utf8 = to_crlf(wire);
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, nullptr, 0);
    require(count > 0);
    std::wstring units(count, 0);
    require(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, units.data(), count) == count);
    return {reinterpret_cast<const char *>(units.data()), units.size() * sizeof(wchar_t)};
}
std::string from_unicode(std::string_view bytes) {
    std::wstring units(bytes.size() / sizeof(wchar_t), 0);
    std::memcpy(units.data(), bytes.data(), units.size() * sizeof(wchar_t));
    int count = WideCharToMultiByte(CP_UTF8, 0, units.c_str(), -1, nullptr, 0, nullptr, nullptr);
    require(count > 0);
    std::string utf8(count, 0);
    require(WideCharToMultiByte(CP_UTF8, 0, units.c_str(), -1, utf8.data(), count, nullptr, nullptr) == count);
    utf8.pop_back();
    return to_wire(utf8);
}

std::string to_dib(std::string_view png_bytes) {
    auto pixels = decode(factory().Get(), png_bytes, GUID_ContainerFormatPng);
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof header;
    header.bV5Width = LONG(pixels.width);
    header.bV5Height = -LONG(pixels.height);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5SizeImage = DWORD(pixels.bytes.size());
    header.bV5RedMask = 0xff0000;
    header.bV5GreenMask = 0xff00;
    header.bV5BlueMask = 0xff;
    header.bV5AlphaMask = 0xff000000;
    header.bV5CSType = LCS_sRGB;
    header.bV5Intent = LCS_GM_IMAGES;
    std::string out(reinterpret_cast<const char *>(&header), sizeof header);
    out += pixels.bytes;
    return out;
}

std::string to_png(std::string_view dib) {
    BITMAPINFOHEADER info{};
    require(dib.size() >= sizeof info && dib.size() <= UINT32_MAX - sizeof(BITMAPFILEHEADER));
    std::memcpy(&info, dib.data(), sizeof info);
    require(info.biSize >= sizeof info && info.biSize <= dib.size() && info.biBitCount <= 32 &&
            (info.biCompression == BI_RGB || info.biCompression == BI_BITFIELDS));
    uint64_t palette = info.biClrUsed;
    if (!palette && info.biBitCount <= 8)
        palette = 1u << info.biBitCount;
    auto offset = info.biSize + 4 * palette;
    if (info.biSize == sizeof info && info.biCompression == BI_BITFIELDS)
        offset += 3 * sizeof(DWORD);
    require(offset < dib.size());
    BITMAPFILEHEADER header{};
    header.bfType = 0x4d42;
    header.bfSize = DWORD(dib.size() + sizeof header);
    header.bfOffBits = DWORD(offset + sizeof header);
    std::string file(reinterpret_cast<const char *>(&header), sizeof header);
    file += dib;
    auto wic = factory();
    auto pixels = decode(wic.Get(), file, GUID_ContainerFormatBmp);
    ComPtr<IStream> output;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &output));
    ComPtr<IWICBitmapEncoder> encoder;
    check(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    check(encoder->Initialize(output.Get(), WICBitmapEncoderNoCache));
    ComPtr<IWICBitmapFrameEncode> frame;
    check(encoder->CreateNewFrame(&frame, nullptr));
    check(frame->Initialize(nullptr));
    check(frame->SetSize(pixels.width, pixels.height));
    auto format = GUID_WICPixelFormat32bppBGRA;
    check(frame->SetPixelFormat(&format));
    require(format == GUID_WICPixelFormat32bppBGRA);
    check(frame->WritePixels(pixels.height, pixels.width * 4, UINT(pixels.bytes.size()),
                             reinterpret_cast<BYTE *>(pixels.bytes.data())));
    check(frame->Commit());
    check(encoder->Commit());
    STATSTG stat{};
    check(output->Stat(&stat, STATFLAG_NONAME));
    require(!stat.cbSize.HighPart);
    check(output->Seek({}, STREAM_SEEK_SET, nullptr));
    std::string result(stat.cbSize.LowPart, 0);
    ULONG read = 0;
    check(output->Read(result.data(), ULONG(result.size()), &read));
    require(read == result.size());
    return result;
}
} // namespace arc::clipboard
