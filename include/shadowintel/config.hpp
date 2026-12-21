#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace shadowintel {

enum class Codec { h264, hevc, av1 };
enum class RateMode { cqp, crf };
enum class PaceMode { cfr, vfr };

struct HotkeySpec {
    std::uint32_t modifiers{0}; // Win32 MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN
    std::uint32_t vk{0x79};     // VK_F10
    std::string label{"F10"};
};

struct Config {
    std::filesystem::path output_dir{"./replays"};
    std::uint32_t ring_seconds{30};
    std::uint32_t target_fps{0}; // 0 = auto-detect from display refresh rate (clamped to 24..60)
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t gop_seconds{1};
    std::uint32_t monitor_index{0};
    Codec codec{Codec::h264};
    RateMode rate_mode{RateMode::cqp};
    PaceMode pace_mode{PaceMode::cfr};
    std::uint32_t quality{23};
    bool audio_loopback{true};
    bool audio_mic{false};
    HotkeySpec hotkey{};
    bool dump_now{false};
    bool query_status{false};
    bool list_monitors{false};
    bool self_test{false};
    std::optional<std::filesystem::path> config_file;
};

// Parses a hotkey string such as "F10", "Ctrl+Shift+F9", or "Alt+F10".
[[nodiscard]] HotkeySpec parse_hotkey(const std::string& text);
// Parses a deliberately small TOML subset (scalar key/value pairs) and CLI overrides.
[[nodiscard]] Config parse_config(int argc, char** argv);
[[nodiscard]] std::string usage_text();

} // namespace shadowintel
