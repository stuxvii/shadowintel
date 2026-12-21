#include "shadowintel/audio_capture.hpp"
#include "shadowintel/config.hpp"
#include "shadowintel/packet_ring.hpp"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

#define REQUIRE(cond)                                                                      \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::cerr << "FAIL at line " << __LINE__ << ": " << #cond << '\n';             \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

using shadowintel::AudioChunk;
using shadowintel::AudioRing;
using shadowintel::Codec;
using shadowintel::EncodedPacket;
using shadowintel::PaceMode;
using shadowintel::PacketRing;
using shadowintel::RateMode;

static EncodedPacket make_packet(std::int64_t pts, bool idr, std::size_t size = 4, Codec codec = Codec::h264) {
    EncodedPacket value;
    value.codec = codec;
    value.pts_100ns = pts;
    value.dts_100ns = pts;
    value.duration_100ns = 1;
    value.idr = idr;
    value.bytes.resize(size, 0x2a);
    return value;
}

int main() {
    // 1. Default config checks.
    {
        char exe[] = "shadowintel";
        char* argv[] = {exe};
        const auto cfg = shadowintel::parse_config(1, argv);
        REQUIRE(cfg.width == 0 && cfg.height == 0);
        REQUIRE(cfg.target_fps == 0); // auto from display refresh rate
        REQUIRE(cfg.gop_seconds == 1);
        REQUIRE(cfg.codec == Codec::h264);
        REQUIRE(cfg.pace_mode == PaceMode::cfr);
        REQUIRE(cfg.rate_mode == RateMode::cqp);
        REQUIRE(cfg.quality == 23);
        REQUIRE(cfg.audio_loopback && !cfg.audio_mic);
        REQUIRE(cfg.hotkey.vk == 0x79 && cfg.hotkey.modifiers == 0);
    }

    // 2. CLI overrides.
    {
        char exe[] = "shadowintel";
        char a1[] = "--width", a2[] = "1280", a3[] = "--height", a4[] = "720";
        char a5[] = "--codec", a6[] = "hevc", a7[] = "--pace-mode", a8[] = "vfr";
        char a9[] = "--rate-mode", a10[] = "crf", a11[] = "--quality", a12[] = "20";
        char a13[] = "--hotkey", a14[] = "Ctrl+Shift+F9";
        char a15[] = "--no-audio", a16[] = "--mic", a17[] = "--gop-seconds", a18[] = "1";
        char* argv[] = {exe, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18};
        const auto cfg = shadowintel::parse_config(19, argv);
        REQUIRE(cfg.width == 1280 && cfg.height == 720);
        REQUIRE(cfg.codec == Codec::hevc);
        REQUIRE(cfg.pace_mode == PaceMode::vfr);
        REQUIRE(cfg.rate_mode == RateMode::crf);
        REQUIRE(cfg.quality == 20 && cfg.gop_seconds == 1);
        REQUIRE(!cfg.audio_loopback && cfg.audio_mic);
        REQUIRE(cfg.hotkey.vk == 0x78 && cfg.hotkey.modifiers == (0x0002u | 0x0004u));
    }

    // 3. Invalid inputs rejected.
    {
        char exe[] = "shadowintel";
        char w[] = "--width", odd[] = "1365", h[] = "--height", hv[] = "768";
        char* argv_odd[] = {exe, w, odd, h, hv};
        bool threw = false;
        try { (void)shadowintel::parse_config(5, argv_odd); }
        catch (const std::invalid_argument&) { threw = true; }
        REQUIRE(threw);

        char q[] = "--quality", qbad[] = "52";
        char* argv_q[] = {exe, q, qbad};
        threw = false;
        try { (void)shadowintel::parse_config(3, argv_q); }
        catch (const std::invalid_argument&) { threw = true; }
        REQUIRE(threw);

        char fps[] = "--fps", fps_bad[] = "-5";
        char* argv_fps[] = {exe, fps, fps_bad};
        threw = false;
        try { (void)shadowintel::parse_config(3, argv_fps); }
        catch (const std::invalid_argument&) { threw = true; }
        REQUIRE(threw);

        char fps_trail[] = "60fps";
        char* argv_trail[] = {exe, fps, fps_trail};
        threw = false;
        try { (void)shadowintel::parse_config(3, argv_trail); }
        catch (const std::invalid_argument&) { threw = true; }
        REQUIRE(threw);

        char hk[] = "--hotkey", hk_bad[] = "Ctrl+";
        char* argv_hk[] = {exe, hk, hk_bad};
        threw = false;
        try { (void)shadowintel::parse_config(3, argv_hk); }
        catch (const std::invalid_argument&) { threw = true; }
        REQUIRE(threw);
    }

    // 4. TOML subset loading (including quoted '#' in path).
    {
        const auto tmp = std::filesystem::temp_directory_path() / "shadowintel_test_cfg.toml";
        {
            std::ofstream f(tmp);
            f << "# header comment\n"
              << "output_dir = \"./clips#1\" # inline comment\n"
              << "ring_seconds = 15\n"
              << "target_fps = 30\n"
              << "codec = \"h264\"\n"
              << "pace_mode = \"vfr\"\n"
              << "audio_loopback = false\n"
              << "audio_mic = true\n"
              << "hotkey = \"Alt+F10\"\n";
        }
        char exe[] = "shadowintel";
        char flag[] = "--config";
        const std::string path_s = tmp.string();
        char* argv[] = {exe, flag, const_cast<char*>(path_s.c_str())};
        const auto cfg = shadowintel::parse_config(3, argv);
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        REQUIRE(cfg.output_dir == "./clips#1");
        REQUIRE(cfg.ring_seconds == 15 && cfg.target_fps == 30);
        REQUIRE(cfg.pace_mode == PaceMode::vfr);
        REQUIRE(!cfg.audio_loopback && cfg.audio_mic);
        REQUIRE(cfg.hotkey.vk == 0x79 && cfg.hotkey.modifiers == 0x0001u);
    }

    // 5. PacketRing GOP alignment & snapshot / snapshot_window.
    {
        PacketRing ring(100, 64);
        REQUIRE(ring.push(make_packet(0, true)));
        REQUIRE(ring.push(make_packet(10, false)));
        REQUIRE(ring.push(make_packet(20, true)));
        REQUIRE(ring.push(make_packet(30, false)));
        const auto clip = ring.snapshot(25, 30);
        REQUIRE(clip.size() == 2 && clip.front().pts_100ns == 20 && clip.front().idr);

        PacketRing expiring(15, 64);
        REQUIRE(expiring.push(make_packet(0, true)));
        REQUIRE(expiring.push(make_packet(10, false)));
        REQUIRE(expiring.push(make_packet(20, true)));
        REQUIRE(expiring.push(make_packet(30, false)));
        const auto stats = expiring.stats();
        REQUIRE(stats.packets == 2 && stats.bytes == 8);
        // Exact snapshot returns empty when no IDR <= requested_start.
        REQUIRE(expiring.snapshot(10, 30).empty());
        // snapshot_window falls back to oldest retained IDR (pts=20) after wrap-around.
        const auto win = expiring.snapshot_window(10, 30);
        REQUIRE(win.size() == 2 && win.front().pts_100ns == 20 && win.front().idr);

        PacketRing bounded(1000, 12);
        REQUIRE(bounded.push(make_packet(0, true)));
        REQUIRE(bounded.push(make_packet(10, false)));
        REQUIRE(bounded.push(make_packet(20, true)));
        REQUIRE(bounded.push(make_packet(30, false)));
        const auto bounded_clip = bounded.snapshot(25, 30);
        REQUIRE(bounded_clip.size() == 2 && bounded_clip.front().pts_100ns == 20);

        PacketRing single_gop(1000, 8);
        REQUIRE(single_gop.push(make_packet(0, true)));
        REQUIRE(single_gop.push(make_packet(10, false)));
        REQUIRE(!single_gop.push(make_packet(20, false)));
        REQUIRE(single_gop.stats().bytes == 8);
    }

    // 6. AudioRing + mix_audio_window alignment & clamping.
    {
        AudioRing aring(10'000'000LL, 1024 * 1024);
        AudioChunk c1;
        c1.pts_100ns = 0;
        c1.duration_100ns = 10'000'000LL / 48000LL * 48; // 1 ms
        c1.sample_rate = 48000;
        c1.channels = 2;
        c1.samples.assign(48 * 2, 0.75f);
        REQUIRE(aring.push(c1));
        auto slice = aring.snapshot_range(0, 10'000);
        REQUIRE(slice.size() == 1);

        // Mix two overlapping 0.75 signals -> clamped to 1.0 (32767).
        auto mixed = shadowintel::mix_audio_window(slice, slice, 0, c1.duration_100ns, 48000);
        REQUIRE(!mixed.empty());
        REQUIRE(mixed.front() == 32767);
    }

    // 7. Annex-B header & IDR extraction (H.264 & HEVC).
    {
        // H.264: SPS (0x67) + PPS (0x68) + IDR (0x65)
        const std::vector<std::uint8_t> h264_au = {
            0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e,
            0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80,
            0, 0, 0, 1, 0x65, 0x88, 0x84
        };
        REQUIRE(shadowintel::has_annexb_idr(h264_au, Codec::h264));
        const auto h264_hdrs = shadowintel::extract_annexb_headers(h264_au, Codec::h264);
        REQUIRE(h264_hdrs.size() == 16);

        const std::vector<std::uint8_t> h264_p = {0, 0, 0, 1, 0x41, 0x9a, 0x22};
        REQUIRE(!shadowintel::has_annexb_idr(h264_p, Codec::h264));
        REQUIRE(shadowintel::extract_annexb_headers(h264_p, Codec::h264).empty());

        // HEVC: VPS (32 -> 0x40) + SPS (33 -> 0x42) + PPS (34 -> 0x44) + IDR_W_RADL (19 -> 0x26)
        const std::vector<std::uint8_t> hevc_au = {
            0, 0, 0, 1, 0x40, 0x01, 0x0c,
            0, 0, 0, 1, 0x42, 0x01, 0x01,
            0, 0, 0, 1, 0x44, 0x01, 0xc0,
            0, 0, 0, 1, 0x26, 0x01, 0xaf
        };
        REQUIRE(shadowintel::has_annexb_idr(hevc_au, Codec::hevc));
        const auto hevc_hdrs = shadowintel::extract_annexb_headers(hevc_au, Codec::hevc);
        REQUIRE(hevc_hdrs.size() == 21);
    }

    std::cout << "core tests passed\n";
    return 0;
}
