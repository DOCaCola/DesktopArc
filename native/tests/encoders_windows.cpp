// SPDX-License-Identifier: MPL-2.0
// Encodes pictures with every encoder of every GPU. ARC_OPENH264 adds the
// OpenH264 library at this path.
#include "direct3d.hpp"
#include "encoders.hpp"
#include "stats.hpp"
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <dxgi1_6.h>
#include <iostream>
#include <fstream>
#include <mutex>
#include <objbase.h>
#include <optional>

using namespace arc::encode;
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;
static void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
namespace {
struct Video {
    size_t size;
    bool keyframe;
    uint64_t captured, time;
};
// The last output of an encoder
class Receiver {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<Video> video;
    unsigned signals = 0;
    std::vector<uint8_t> access_unit;

  public:
    Sink sink() {
        return {[this](const Encoded &encoded) {
                    std::lock_guard lock(mutex);
                    require(!video, "one output for a picture");
                    if (encoded.keyframe)
                        access_unit.assign(encoded.data.begin(), encoded.data.end());
                    video = Video{encoded.data.size(), encoded.keyframe, encoded.captured,
                                  encoded.finished - encoded.started};
                },
                [this] {
                    std::lock_guard lock(mutex);
                    ++signals;
                    changed.notify_one();
                }};
    }
    void wait(Encoder &encoder) {
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (true) {
            std::unique_lock lock(mutex);
            const auto seen = signals;
            lock.unlock();
            if (encoder.ready())
                return;
            lock.lock();
            require(changed.wait_until(lock, end, [&] { return signals != seen; }), "an encoder that gets ready");
        }
    }
    void check_hevc(const Settings &settings, unsigned adapter) {
        // Every requested IDR must work independently on a newly joined client.
        std::array<bool, 64> seen{};
        for (size_t i = 3; i + 1 < access_unit.size(); ++i)
            if (access_unit[i - 3] == 0 && access_unit[i - 2] == 0 && access_unit[i - 1] == 1)
                seen[(access_unit[i] >> 1) & 63] = true;
        require(seen[32] && seen[33] && seen[34] && (seen[19] || seen[20]), "HEVC parameter sets and IDR");
        if (auto folder = _wgetenv(L"ARC_HEVC_SAMPLES")) {
            auto name = std::to_string(adapter) + "-" + std::to_string(settings.bit_depth) +
                        (settings.hdr ? "-hdr.hevc" : "-sdr.hevc");
            std::ofstream output(std::filesystem::path(folder) / name, std::ios::binary);
            output.exceptions(std::ios::badbit | std::ios::failbit);
            output.write(reinterpret_cast<const char *>(access_unit.data()), access_unit.size());
        }
    }
    Video take() {
        std::lock_guard lock(mutex);
        require(video.has_value(), "the video of a picture");
        return *std::exchange(video, {});
    }
};
// A pattern that moves over noise
void draw(ID3D11DeviceContext &context, ID3D11Texture2D &picture, const Settings &settings, unsigned number) {
    if (settings.hdr) {
        // scRGB half floats. Four vertical stripes at 0, 80, 320 and 640 nits.
        constexpr uint16_t levels[]{0, 0x3c00, 0x4400, 0x4800};
        std::vector<std::array<uint16_t, 4>> pixels(size_t(settings.width) * settings.height);
        for (size_t i = 0; i < pixels.size(); ++i) {
            auto value = levels[4 * (i % settings.width) / settings.width];
            pixels[i] = {value, value, value, 0x3c00};
        }
        context.UpdateSubresource(&picture, 0, nullptr, pixels.data(), settings.width * 8, 0);
        return;
    }
    std::vector<uint32_t> pixels(size_t(settings.width) * settings.height);
    uint32_t noise = 1;
    for (uint32_t y = 0; y < settings.height; ++y)
        for (uint32_t x = 0; x < settings.width; ++x) {
            noise = noise * 1664525 + 1013904223;
            const bool stripe = (x + y + number * 8) / 64 % 2;
            pixels[size_t(y) * settings.width + x] = 0xff000000 | (stripe ? 0xe0c020 : 0x204060) ^ (noise >> 27);
        }
    context.UpdateSubresource(&picture, 0, nullptr, pixels.data(), settings.width * 4, 0);
}
void test(const Candidate &candidate, ID3D11Device &device, ID3D11DeviceContext &context, uint32_t width,
          uint32_t height, bool startup, unsigned adapter, bool hdr = false) {
    const Settings settings{width, height, 60, 20'000, candidate.capability.bit_depth(), candidate.capability.chroma(),
                            hdr};
    std::array<ComPtr<ID3D11Texture2D>, 2> pictures;
    D3D11_TEXTURE2D_DESC format{};
    format.Width = width;
    format.Height = height;
    format.MipLevels = format.ArraySize = 1;
    format.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    format.SampleDesc.Count = 1;
    format.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (auto &picture : pictures)
        check(device.CreateTexture2D(&format, nullptr, &picture), "create a picture");

    Receiver receiver;
    const auto encoder = candidate.open(device, context, settings, receiver.sink());
    uint64_t captured = 1'000'000;
    auto encode = [&](unsigned picture, FrameKind kind) {
        receiver.wait(*encoder);
        encoder->encode(*pictures[picture % 2].Get(), captured, kind);
        receiver.wait(*encoder);
        const auto video = receiver.take();
        require(video.size && video.captured == captured, "the video of this picture");
        require(video.keyframe == (kind == FrameKind::Keyframe), "a keyframe only on request");
        if (settings.chroma == pb::CHROMA_FORMAT_444 && video.keyframe)
            receiver.check_hevc(settings, adapter);
        captured += 16'667;
        return video;
    };
    if (startup) {
        draw(context, *pictures[0].Get(), settings, 0);
        encode(0, FrameKind::Keyframe);
        return;
    }
    arc::stats::RollingWindow times(100);
    size_t regular = 0;
    for (unsigned n = 0; n < 60; ++n) {
        draw(context, *pictures[n % 2].Get(), settings, n);
        const auto video = encode(n, n % 30 ? FrameKind::Regular : FrameKind::Keyframe);
        times.push(video.time);
        if (n % 30)
            regular = std::max(regular, video.size);
    }
    encoder->set_bitrate(2'000);
    size_t slow = 0;
    for (unsigned n = 60; n < 90; ++n) {
        draw(context, *pictures[n % 2].Get(), settings, n);
        const auto video = encode(n, FrameKind::Regular);
        if (n >= 80)
            slow = std::max(slow, video.size);
    }
    const auto refinement = encode(89, FrameKind::Refinement);
    const auto percentiles = times.percentiles();
    std::cout << candidate.capability.name() << ", " << pb::Codec_Name(candidate.capability.codec()) << ", "
              << settings.bit_depth << " bits, " << width << " x " << height << ", " << percentiles.p50 << " us and "
              << percentiles.p95 << " us in the slowest twentieth, at most " << regular << " bytes, " << slow
              << " at a tenth of the bitrate, " << refinement.size << " for a refinement\n";
    require(slow < regular, "a lower bitrate");
}
} // namespace

int main(int argc, char **argv) try {
    check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "start COM");
    const bool startup = argc == 2 && std::string_view(argv[1]) == "--startup";
    const bool only444 = argc == 2 && std::string_view(argv[1]) == "--444";
    const auto openh264 = _wgetenv(L"ARC_OPENH264");
    // Use the agent's initialization path in a fresh process. A separate
    // MFStartup here would hide a missing runtime in the agent.
    const Catalog catalog(startup || !openh264 ? L"" : openh264);
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "list the GPUs");
    ComPtr<IDXGIAdapter1> adapter;
    unsigned tested = 0;
    for (UINT n = 0; SUCCEEDED(factory->EnumAdapters1(n, &adapter)); ++n) {
        DXGI_ADAPTER_DESC1 about;
        check(adapter->GetDesc1(&about), "describe a GPU");
        if (about.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        const auto level = D3D_FEATURE_LEVEL_11_0;
        check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, &level, 1,
                                D3D11_SDK_VERSION, &device, nullptr, &context),
              "create a Direct3D device");
        auto candidates = catalog.find(about.AdapterLuid);
        for (auto &candidate : candidates) {
            bool full_color = candidate.capability.chroma() == pb::CHROMA_FORMAT_444;
            // The startup regression specifically requires a Media Foundation encoder.
            if ((only444 && !full_color) || (startup && full_color))
                continue;
            test(candidate, *device.Get(), *context.Get(), 1920, 1080, startup, n);
            if (startup)
                return 0;
            test(candidate, *device.Get(), *context.Get(), 1367, 769, false, n);
            if (full_color && candidate.capability.bit_depth() == 10)
                test(candidate, *device.Get(), *context.Get(), 1367, 769, true, n, true);
            ++tested;
        }
        // Media Foundation can change the active NVENC API version. Open
        // another session from the original catalog after those encoders.
        if (!only444 && !startup)
            for (auto &candidate : candidates)
                if (candidate.capability.chroma() == pb::CHROMA_FORMAT_444)
                    test(candidate, *device.Get(), *context.Get(), 1367, 769, true, n);
    }
    if (!tested) {
        std::cout << "No GPU with a matching encoder\n";
        return 77;
    }
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
