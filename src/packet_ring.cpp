#include "shadowintel/packet_ring.hpp"

#include <algorithm>
#include <stdexcept>

namespace shadowintel {
namespace {

struct NalUnit {
    std::size_t start_offset{}; // start of start code (00 00 01 or 00 00 00 01)
    std::size_t payload_offset{};
    std::size_t end_offset{};
};

std::vector<NalUnit> scan_annexb_nals(const std::vector<std::uint8_t>& data) {
    std::vector<NalUnit> nals;
    const std::size_t n = data.size();
    std::size_t i = 0;
    while (i + 3 <= n) {
        std::size_t sc_len = 0;
        if (i + 4 <= n && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
            sc_len = 4;
        } else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            sc_len = 3;
        }
        if (sc_len > 0) {
            if (!nals.empty()) nals.back().end_offset = i;
            NalUnit unit{};
            unit.start_offset = i;
            unit.payload_offset = i + sc_len;
            unit.end_offset = n;
            nals.push_back(unit);
            i += sc_len;
        } else {
            ++i;
        }
    }
    return nals;
}

} // namespace

PacketRing::PacketRing(std::int64_t retention_100ns, std::size_t byte_cap)
    : retention_100ns_(retention_100ns), byte_cap_(byte_cap) {
    if (retention_100ns <= 0 || byte_cap == 0) throw std::invalid_argument("ring limits must be positive");
}

bool PacketRing::push(EncodedPacket packet) {
    if (packet.bytes.size() > byte_cap_) {
        std::lock_guard lock(mutex_);
        ++dropped_packets_;
        return false;
    }
    std::lock_guard lock(mutex_);
    if (!packets_.empty() && packet.pts_100ns < packets_.back().pts_100ns) {
        ++dropped_packets_;
        return false;
    }
    bytes_ += packet.bytes.size();
    packets_.push_back(std::move(packet));
    evict_to_limits(packets_.back().pts_100ns);
    if (bytes_ > byte_cap_) {
        // Evict whole GOPs only; if the newest GOP alone exceeds the cap, reject its latest packet.
        while (bytes_ > byte_cap_ && packets_.size() > 1) {
            std::size_t next_idr_index = 1;
            while (next_idr_index < packets_.size() && !packets_[next_idr_index].idr) ++next_idr_index;
            if (next_idr_index == packets_.size()) break;
            for (std::size_t dropped = 0; dropped < next_idr_index; ++dropped) {
                bytes_ -= packets_.front().bytes.size();
                packets_.pop_front();
            }
        }
        if (bytes_ > byte_cap_) {
            bytes_ -= packets_.back().bytes.size();
            packets_.pop_back();
            ++dropped_packets_;
            return false;
        }
    }
    return true;
}

void PacketRing::evict_to_limits(std::int64_t newest_pts) {
    const auto cutoff = newest_pts - retention_100ns_;
    while (!packets_.empty() && packets_.front().pts_100ns < cutoff) {
        bytes_ -= packets_.front().bytes.size();
        packets_.pop_front();
    }
    align_front_to_idr();
}

void PacketRing::align_front_to_idr() {
    while (!packets_.empty() && !packets_.front().idr) {
        bytes_ -= packets_.front().bytes.size();
        packets_.pop_front();
    }
}

std::vector<EncodedPacket> PacketRing::snapshot(std::int64_t requested_start, std::int64_t latest_pts) const {
    std::lock_guard lock(mutex_);
    std::vector<EncodedPacket> result;
    if (packets_.empty() || latest_pts < requested_start) return result;
    auto start = packets_.end();
    for (auto it = packets_.begin(); it != packets_.end() && it->pts_100ns <= requested_start; ++it) {
        if (it->idr) start = it;
    }
    if (start == packets_.end()) return result;
    for (auto it = start; it != packets_.end() && it->pts_100ns <= latest_pts; ++it) result.push_back(*it);
    return result;
}

std::vector<EncodedPacket> PacketRing::snapshot_window(std::int64_t requested_start,
                                                        std::int64_t latest_pts) const {
    std::lock_guard lock(mutex_);
    std::vector<EncodedPacket> result;
    if (packets_.empty()) return result;
    auto start = packets_.end();
    for (auto it = packets_.begin(); it != packets_.end() && it->pts_100ns <= requested_start; ++it) {
        if (it->idr) start = it;
    }
    if (start == packets_.end()) {
        // After ring wrap-around, the oldest retained packet is already IDR-aligned.
        start = std::find_if(packets_.begin(), packets_.end(),
                             [](const auto& packet) { return packet.idr; });
    }
    if (start == packets_.end() || start->pts_100ns > latest_pts) return result;
    for (auto it = start; it != packets_.end() && it->pts_100ns <= latest_pts; ++it) {
        result.push_back(*it);
    }
    return result;
}

void PacketRing::clear() {
    std::lock_guard lock(mutex_);
    packets_.clear();
    bytes_ = 0;
}

RingStats PacketRing::stats() const {
    std::lock_guard lock(mutex_);
    return {bytes_, packets_.size(), dropped_packets_};
}

AudioRing::AudioRing(std::int64_t retention_100ns, std::size_t byte_cap)
    : retention_100ns_(retention_100ns), byte_cap_(byte_cap) {
    if (retention_100ns <= 0 || byte_cap == 0) throw std::invalid_argument("audio ring limits must be positive");
}

bool AudioRing::push(AudioChunk chunk) {
    const std::size_t chunk_bytes = chunk.samples.size() * sizeof(float);
    if (chunk_bytes == 0 || chunk_bytes > byte_cap_) {
        std::lock_guard lock(mutex_);
        ++dropped_chunks_;
        return false;
    }
    std::lock_guard lock(mutex_);
    bytes_ += chunk_bytes;
    const std::int64_t newest_end = chunk.pts_100ns + chunk.duration_100ns;
    chunks_.push_back(std::move(chunk));
    evict_to_limits(newest_end);
    return true;
}

void AudioRing::evict_to_limits(std::int64_t newest_pts) {
    const auto cutoff = newest_pts - retention_100ns_;
    while (!chunks_.empty() &&
           (chunks_.front().pts_100ns + chunks_.front().duration_100ns < cutoff || bytes_ > byte_cap_)) {
        bytes_ -= chunks_.front().samples.size() * sizeof(float);
        chunks_.pop_front();
    }
}

std::vector<AudioChunk> AudioRing::snapshot_range(std::int64_t start_pts_100ns,
                                                   std::int64_t end_pts_100ns) const {
    std::lock_guard lock(mutex_);
    std::vector<AudioChunk> result;
    if (end_pts_100ns <= start_pts_100ns) return result;
    for (const auto& chunk : chunks_) {
        const auto chunk_end = chunk.pts_100ns + chunk.duration_100ns;
        if (chunk_end > start_pts_100ns && chunk.pts_100ns < end_pts_100ns) {
            result.push_back(chunk);
        }
    }
    return result;
}

void AudioRing::clear() {
    std::lock_guard lock(mutex_);
    chunks_.clear();
    bytes_ = 0;
}

RingStats AudioRing::stats() const {
    std::lock_guard lock(mutex_);
    return {bytes_, chunks_.size(), dropped_chunks_};
}

std::vector<std::uint8_t> extract_annexb_headers(const std::vector<std::uint8_t>& annexb, Codec codec) {
    std::vector<std::uint8_t> headers;
    for (const auto& nal : scan_annexb_nals(annexb)) {
        if (nal.payload_offset >= nal.end_offset) continue;
        const std::uint8_t hdr = annexb[nal.payload_offset];
        bool is_param = false;
        if (codec == Codec::h264) {
            const std::uint8_t nal_type = hdr & 0x1Fu;
            is_param = (nal_type == 7u || nal_type == 8u); // SPS, PPS
        } else if (codec == Codec::hevc) {
            const std::uint8_t nal_type = (hdr >> 1) & 0x3Fu;
            is_param = (nal_type == 32u || nal_type == 33u || nal_type == 34u); // VPS, SPS, PPS
        }
        if (is_param) {
            headers.insert(headers.end(),
                           annexb.begin() + static_cast<std::ptrdiff_t>(nal.start_offset),
                           annexb.begin() + static_cast<std::ptrdiff_t>(nal.end_offset));
        }
    }
    return headers;
}

bool has_annexb_idr(const std::vector<std::uint8_t>& annexb, Codec codec) {
    for (const auto& nal : scan_annexb_nals(annexb)) {
        if (nal.payload_offset >= nal.end_offset) continue;
        const std::uint8_t hdr = annexb[nal.payload_offset];
        if (codec == Codec::h264) {
            if ((hdr & 0x1Fu) == 5u) return true; // IDR slice
        } else if (codec == Codec::hevc) {
            const std::uint8_t nal_type = (hdr >> 1) & 0x3Fu;
            if (nal_type == 19u || nal_type == 20u || nal_type == 21u) return true; // IDR_W_RADL, IDR_N_LP, CRA_NUT
        }
    }
    return false;
}

} // namespace shadowintel
