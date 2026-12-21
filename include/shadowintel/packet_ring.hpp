#pragma once

#include "shadowintel/config.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace shadowintel {

struct EncodedPacket {
    Codec codec{Codec::h264};
    std::int64_t pts_100ns{};
    std::int64_t dts_100ns{};
    std::int64_t duration_100ns{};
    bool idr{false};
    bool codec_config{false};
    std::vector<std::uint8_t> bytes;
};

struct RingStats {
    std::size_t bytes{};
    std::size_t packets{};
    std::uint64_t dropped_packets{};
};

class PacketRing {
public:
    PacketRing(std::int64_t retention_100ns, std::size_t byte_cap);
    // Returns false if the packet cannot fit without violating the hard byte cap.
    bool push(EncodedPacket packet);
    // Copies a GOP-aligned range beginning at the latest IDR <= requested_start.
    // Returns empty if no IDR exists at or before requested_start.
    [[nodiscard]] std::vector<EncodedPacket> snapshot(std::int64_t requested_start,
                                                       std::int64_t latest_pts) const;
    // Copies a GOP-aligned replay window up to latest_pts: prefers the latest IDR
    // <= requested_start, or falls back to the oldest retained IDR when the buffer
    // has not yet spanned back to requested_start (e.g. immediately after wrap-around).
    [[nodiscard]] std::vector<EncodedPacket> snapshot_window(std::int64_t requested_start,
                                                              std::int64_t latest_pts) const;
    void clear();
    [[nodiscard]] RingStats stats() const;

private:
    void evict_to_limits(std::int64_t newest_pts);
    void align_front_to_idr();

    const std::int64_t retention_100ns_;
    const std::size_t byte_cap_;
    mutable std::mutex mutex_;
    std::deque<EncodedPacket> packets_;
    std::size_t bytes_{0};
    std::uint64_t dropped_packets_{0};
};

// Raw PCM stereo float32 audio chunk captured on the shared QPC clock domain.
struct AudioChunk {
    std::int64_t pts_100ns{};
    std::int64_t duration_100ns{};
    std::uint32_t sample_rate{48000};
    std::uint32_t channels{2};
    std::vector<float> samples; // interleaved float32 in [-1, 1]
};

class AudioRing {
public:
    AudioRing(std::int64_t retention_100ns, std::size_t byte_cap);
    bool push(AudioChunk chunk);
    [[nodiscard]] std::vector<AudioChunk> snapshot_range(std::int64_t start_pts_100ns,
                                                          std::int64_t end_pts_100ns) const;
    void clear();
    [[nodiscard]] RingStats stats() const;

private:
    void evict_to_limits(std::int64_t newest_pts);

    const std::int64_t retention_100ns_;
    const std::size_t byte_cap_;
    mutable std::mutex mutex_;
    std::deque<AudioChunk> chunks_;
    std::size_t bytes_{0};
    std::uint64_t dropped_chunks_{0};
};

// Extracts Annex-B parameter sets (SPS/PPS for H.264, VPS/SPS/PPS for HEVC) from an access unit.
[[nodiscard]] std::vector<std::uint8_t> extract_annexb_headers(const std::vector<std::uint8_t>& annexb,
                                                                Codec codec);
[[nodiscard]] bool has_annexb_idr(const std::vector<std::uint8_t>& annexb, Codec codec);

} // namespace shadowintel
