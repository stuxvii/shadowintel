#pragma once

#include "shadowintel/clock.hpp"
#include "shadowintel/packet_ring.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace shadowintel {

struct AudioCaptureStats {
    std::uint64_t packets_captured{};
    std::uint64_t packets_dropped{};
    std::uint32_t sample_rate{48000};
    std::uint32_t channels{2};
    bool active{false};
};

// Captures Windows WASAPI loopback (desktop mix) or default microphone into a bounded AudioRing.
// Both streams are stamped on the shared QpcClock epoch and converted to 48 kHz stereo float32.
class WasapiCapture {
public:
    enum class Source { loopback, microphone };

    WasapiCapture(Source source, const QpcClock& clock, AudioRing& ring);
    ~WasapiCapture();
    WasapiCapture(const WasapiCapture&) = delete;
    WasapiCapture& operator=(const WasapiCapture&) = delete;

    bool start(std::string& diagnostic);
    void stop();
    [[nodiscard]] AudioCaptureStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Mixes loopback and optional microphone chunks covering [start_pts, end_pts]
// into a contiguous 48 kHz stereo PCM16 buffer aligned so start_pts maps to sample 0.
[[nodiscard]] std::vector<std::int16_t> mix_audio_window(
    const std::vector<AudioChunk>& loopback,
    const std::vector<AudioChunk>& mic,
    std::int64_t start_pts_100ns,
    std::int64_t end_pts_100ns,
    std::uint32_t target_rate = 48000);

} // namespace shadowintel
