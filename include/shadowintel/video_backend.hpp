#pragma once

#include "shadowintel/config.hpp"
#include "shadowintel/packet_ring.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace shadowintel {

struct EncoderStats {
    std::uint64_t inputs_queued{};
    std::uint64_t inputs_submitted{};
    std::uint64_t need_input_events{};
    std::uint64_t have_output_events{};
    std::uint64_t output_calls{};
    std::uint64_t output_samples{};
    std::uint64_t encode_drops{};
    std::uint64_t pending_inputs{};
    bool device_invalidated{false};
};

class VideoBackend {
public:
    VideoBackend();
    ~VideoBackend();
    VideoBackend(const VideoBackend&) = delete;
    VideoBackend& operator=(const VideoBackend&) = delete;

    bool initialize(const Config& config, std::uint32_t width, std::uint32_t height,
                    void* dxgi_device_manager, std::string& diagnostic);
    [[nodiscard]] std::vector<EncodedPacket> encode(void* nv12_texture,
                                                     std::int64_t pts_100ns,
                                                     std::int64_t duration_100ns,
                                                     bool force_keyframe = false);
    [[nodiscard]] std::vector<EncodedPacket> drain();
    void shutdown();

    [[nodiscard]] std::string status() const;
    [[nodiscard]] EncoderStats stats() const;
    [[nodiscard]] bool device_invalidated() const;

    // Exports a GOP-aligned video slice and optional 48 kHz stereo PCM16 audio
    // buffer to an MP4 file using an atomic .mp4.part temp file + rename.
    bool export_mp4(const Config& config,
                    const std::vector<EncodedPacket>& packets,
                    const std::vector<std::int16_t>& audio_pcm16_stereo_48k,
                    std::string& diagnostic);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace shadowintel
