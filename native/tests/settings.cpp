// SPDX-License-Identifier: MPL-2.0
#include "display.hpp"
#include "stats.hpp"
#include "discovery.hpp"
#include <iostream>

namespace {
void require(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}
void stats() {
    using namespace arc::stats;
    ClockSync sync(2);
    require(!sync.to_host_us(5), "no clock sample");
    sync.push({0, 55, 57, 12});
    sync.push({100, 170, 170, 160});
    require(sync.offset_us() == 50 && sync.to_host_us(UINT64_MAX - 1) == UINT64_MAX, "least RTT");
    sync.push({100, 42, 44, 106});
    require(sync.to_host_us(30) == 0 && sync.offset_us() == -60, "clock eviction");
    DisplayStats d(3);
    require(d.frame_bytes.empty() && d.encode_us.percentiles() == Percentiles{}, "empty");
    FrameTimeline frame{10, 12, 17, 19, 21, 28, 30};
    for (auto bytes : {10, 40, 20, 30})
        d.record_sent(frame, bytes);
    d.record_presented(frame);
    require(d.encode_us.sum() == 15 && d.capture_to_present_us.sum() == 20 &&
                d.capture_to_send_us.sum() == 27,
            "timeline");
    require(d.frame_bytes.sum() == 90 && d.frame_bytes.percentiles() == Percentiles{30, 40, 40, 40},
            "percentiles");
}
void discovery() {
    using namespace arc::discovery;
    Mac address{0, 26, 43, 60, 77, 239};
    require(parse_mac("00:1a:2b:3c:4d:ef") == address && parse_mac("00-1A-2B-3C-4D-EF") == address, "MAC");
    for (auto value : {"", "00:1a:2b:3c:4d", "00:1a:2b:3c:4d:ef:01", "0:1a:2b:3c:4d:ef", "00:1a:2b:3c:4d:eg",
                       "+0:1a:2b:3c:4d:ef"}) {
        bool failed = false;
        try {
            parse_mac(value);
        } catch (const std::invalid_argument &) {
            failed = true;
        }
        require(failed, "invalid MAC");
    }
    auto packet = magic_packet(address);
    for (size_t i = 0; i < packet.size(); i++)
        require(packet[i] == (i < 6 ? 255 : address[i % 6]), "wake packet");
    Service service{"Desk", " Office PC ", 77, "host", OS::Windows, {"00:1a:2b:3c:4d:ef"}};
    require(service.hostname() == "office-pc.local.", "DNS label");
    auto international = service;
    international.computer = "Büro_PC";
    require(international.hostname() == "büro_pc.local.", "preserve DNS host label");
    std::array<Host, 1> hosts{Host{service.instance, service.hostname(), service.port}};
    auto &host = hosts.front();
    host.read(service.text());
    require(host.version == 1 && host.os == OS::Windows && host.key == "host" &&
                host.adapters == service.adapters,
            "TXT");
    Browser b;
    using K = Change::Kind;
    require(b.update(hosts).at(0).kind == K::Found && b.update(hosts).empty(), "found");
    host.port++;
    require(b.update(hosts).at(0).kind == K::Updated && b.update({}).empty() && b.update({}).empty() &&
                b.update({}).at(0).kind == K::Lost,
            "expire");
}
void settings() {
    using namespace arc::display;
    using namespace desktoparc::v1;
    auto spec = [](unsigned w, unsigned h, unsigned rate) {
        VirtualDisplaySpec s;
        s.set_width_px(w);
        s.set_height_px(h);
        s.set_refresh_mhz(rate);
        return s;
    };
    ClientScreen screen;
    screen.set_width_px(3024);
    screen.set_height_px(1964);
    screen.set_refresh_mhz(120000);
    screen.set_fullscreen_width_px(3024);
    screen.set_fullscreen_height_px(1900);
    auto requested = std::array{spec(1201, 801, 120000)}, anticipated = std::array{spec(1512, 950, 120000)};
    auto catalog1 = catalog(std::array{screen}, requested, anticipated, {});
    std::array first{Mode{1200, 800, 120}, Mode{1200, 800, 60}, Mode{1512, 950, 120}, Mode{1512, 950, 60}};
    require(std::ranges::equal(first, std::span(catalog1).first(4)), "display order");
    require(largest_fitting(catalog1, spec(1200, 800, 59940)) == first[1], "largest fitting");
    std::vector<VirtualDisplaySpec> many;
    for (unsigned i = 0; i < 200; ++i)
        many.push_back(spec(1280 + i * 2, 720, 90000));
    auto all = catalog({}, many, {}, {});
    require(all.size() == 100 && all.back() == Mode{1378, 720, 60}, "driver limit");
    auto capability = [](Codec codec, ChromaFormat chroma, unsigned bits = 8) {
        CodecCapability c;
        c.set_codec(codec);
        c.set_chroma(chroma);
        c.set_bit_depth(bits);
        return c;
    };
    auto av1 = capability(CODEC_AV1, CHROMA_FORMAT_420);
    auto hevc = capability(CODEC_HEVC, CHROMA_FORMAT_444);
    auto h264 = capability(CODEC_H264, CHROMA_FORMAT_420);
    auto host = std::array{av1, h264, hevc}, client = std::array{hevc, av1, h264};
    require(choose(host, client, CODEC_H264, 1920, 1080)->codec() == CODEC_HEVC, "client color format");
    client[0].set_max_width(1919);
    require(choose(host, client, CODEC_H264, 1920, 1080)->codec() == CODEC_H264, "preferred codec");
    require(choose(host, client, {}, 1920, 1080)->codec() == CODEC_AV1, "host preference");
    host[0].set_max_height(1079);
    host[1].set_bit_depth(10);
    require(!choose(host, client, {}, 1920, 1080), "incompatible formats");
    constexpr auto pixels = 2560 * 1440;
    require(quality_rate(QUALITY_PREFERENCE_SMOOTHNESS, 500, pixels, 60) == 60, "smoothness");
    require(quality_rate(QUALITY_PREFERENCE_BALANCED, 20000, pixels, 60) == 60 &&
                quality_rate(QUALITY_PREFERENCE_BALANCED, 6000, pixels, 60) == 40 &&
                quality_rate(QUALITY_PREFERENCE_BALANCED, 1000, pixels, 60) == 30,
            "balanced");
    require(quality_rate(QUALITY_PREFERENCE_SHARPNESS, 10000, pixels, 60) == 27 &&
                quality_rate(QUALITY_PREFERENCE_SHARPNESS, 1000, pixels, 60) == 15 &&
                quality_rate(QUALITY_PREFERENCE_SHARPNESS, 1000, pixels, 10) == 10,
            "sharpness");
    StreamSettings s;
    require(arc::desired_kbps(s) == 50000, "default rate");
    s.set_bandwidth_mode(BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT);
    require(arc::desired_kbps(s) == 1000, "minimum limit");
}
} // namespace
int main() try {
    stats();
    discovery();
    settings();
    std::cout << "Display catalog, codec negotiation and timing passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
