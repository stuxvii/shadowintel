#pragma once

#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#else
#include <chrono>
#endif

namespace shadowintel {

// Shared monotonic clock anchored at startup (t0), emitting 100ns ticks.
class QpcClock {
public:
    QpcClock() { reset(); }

    void reset() noexcept {
#ifdef _WIN32
        LARGE_INTEGER freq{};
        LARGE_INTEGER start{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        freq_ = freq.QuadPart > 0 ? freq.QuadPart : 10'000'000LL;
        t0_ = start.QuadPart;
        t0_100ns_ = raw_ticks_to_100ns(t0_, freq_);
#else
        t0_ = std::chrono::steady_clock::now().time_since_epoch().count();
        t0_100ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::duration(t0_)).count() / 100;
#endif
    }

    [[nodiscard]] std::int64_t now_100ns() const noexcept {
#ifdef _WIN32
        LARGE_INTEGER cur{};
        QueryPerformanceCounter(&cur);
        return ticks_to_100ns(cur.QuadPart);
#else
        const auto cur = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto delta = std::chrono::steady_clock::duration(cur - t0_);
        return std::chrono::duration_cast<std::chrono::nanoseconds>(delta).count() / 100;
#endif
    }

    // Converts a raw QPC tick (from QueryPerformanceCounter) to relative 100ns ticks.
    [[nodiscard]] std::int64_t ticks_to_100ns(std::int64_t qpc_ticks) const noexcept {
#ifdef _WIN32
        return raw_ticks_to_100ns(qpc_ticks - t0_, freq_);
#else
        return qpc_ticks;
#endif
    }

    // Converts an absolute QPC timestamp ALREADY expressed in 100ns units
    // (such as WASAPI IAudioCaptureClient::GetBuffer pu64QPCPosition) to relative 100ns ticks.
    [[nodiscard]] std::int64_t qpc_100ns_to_relative(std::int64_t abs_qpc_100ns) const noexcept {
        return abs_qpc_100ns - t0_100ns_;
    }

private:
    static std::int64_t raw_ticks_to_100ns(std::int64_t ticks, std::int64_t freq) noexcept {
        const std::int64_t whole = ticks / freq;
        const std::int64_t rem = ticks % freq;
        return whole * 10'000'000LL + (rem * 10'000'000LL) / freq;
    }

    std::int64_t freq_{10'000'000LL};
    std::int64_t t0_{0};
    std::int64_t t0_100ns_{0};
};

} // namespace shadowintel
