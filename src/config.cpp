#include "shadowintel/config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <stdexcept>

namespace shadowintel {
namespace {

constexpr std::uint32_t kModAlt = 0x0001;
constexpr std::uint32_t kModControl = 0x0002;
constexpr std::uint32_t kModShift = 0x0004;
constexpr std::uint32_t kModWin = 0x0008;

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string to_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string strip_toml_comment(const std::string& line) {
    bool in_double = false;
    bool in_single = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"' && !in_single && (i == 0 || line[i - 1] != '\\')) in_double = !in_double;
        else if (ch == '\'' && !in_double) in_single = !in_single;
        else if (ch == '#' && !in_double && !in_single) return line.substr(0, i);
    }
    return line;
}

std::string unquote(std::string value) {
    value = trim(std::move(value));
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                              (value.front() == '\'' && value.back() == '\''))) {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

std::uint32_t parse_uint32(const std::string& key, const std::string& raw) {
    const std::string text = trim(raw);
    if (text.empty()) throw std::invalid_argument(key + " must be an unsigned integer");
    std::uint32_t value = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        throw std::invalid_argument(key + " must be a valid unsigned integer: " + text);
    }
    return value;
}

bool parse_bool(const std::string& key, const std::string& raw) {
    const std::string lower = to_lower(unquote(raw));
    if (lower == "true" || lower == "1" || lower == "yes") return true;
    if (lower == "false" || lower == "0" || lower == "no") return false;
    throw std::invalid_argument(key + " must be true or false");
}

void apply_value(Config& config, const std::string& key, const std::string& raw) {
    const auto value = unquote(raw);
    if (key == "output_dir") config.output_dir = value;
    else if (key == "ring_seconds") config.ring_seconds = parse_uint32(key, value);
    else if (key == "target_fps") config.target_fps = parse_uint32(key, value);
    else if (key == "width") config.width = parse_uint32(key, value);
    else if (key == "height") config.height = parse_uint32(key, value);
    else if (key == "gop_seconds") config.gop_seconds = parse_uint32(key, value);
    else if (key == "monitor_index") config.monitor_index = parse_uint32(key, value);
    else if (key == "quality") config.quality = parse_uint32(key, value);
    else if (key == "audio_loopback") config.audio_loopback = parse_bool(key, raw);
    else if (key == "audio_mic") config.audio_mic = parse_bool(key, raw);
    else if (key == "hotkey") config.hotkey = parse_hotkey(value);
    else if (key == "codec") {
        const auto lower = to_lower(value);
        if (lower == "h264") config.codec = Codec::h264;
        else if (lower == "hevc" || lower == "h265") config.codec = Codec::hevc;
        else if (lower == "av1") config.codec = Codec::av1;
        else throw std::invalid_argument("codec must be h264, hevc, or av1");
    } else if (key == "rate_mode") {
        const auto lower = to_lower(value);
        if (lower == "cqp") config.rate_mode = RateMode::cqp;
        else if (lower == "crf") config.rate_mode = RateMode::crf;
        else throw std::invalid_argument("rate_mode must be cqp or crf");
    } else if (key == "pace_mode") {
        const auto lower = to_lower(value);
        if (lower == "cfr") config.pace_mode = PaceMode::cfr;
        else if (lower == "vfr") config.pace_mode = PaceMode::vfr;
        else throw std::invalid_argument("pace_mode must be cfr or vfr");
    } else {
        throw std::invalid_argument("unknown config key: " + key);
    }
}

void load_toml_subset(Config& config, const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot open config file: " + path.string());
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        line = trim(strip_toml_comment(line));
        if (line.empty() || (line.front() == '[' && line.back() == ']')) continue;
        const auto equal = line.find('=');
        if (equal == std::string::npos) {
            throw std::runtime_error("expected key = value at " + path.string() + ":" + std::to_string(line_number));
        }
        try {
            apply_value(config, trim(line.substr(0, equal)), trim(line.substr(equal + 1)));
        } catch (const std::exception& error) {
            throw std::runtime_error(path.string() + ":" + std::to_string(line_number) + ": " + error.what());
        }
    }
}

} // namespace

HotkeySpec parse_hotkey(const std::string& text) {
    HotkeySpec spec{};
    spec.modifiers = 0;
    spec.vk = 0;
    spec.label = trim(text);
    if (spec.label.empty()) throw std::invalid_argument("hotkey must not be empty");

    std::size_t pos = 0;
    std::string key_token;
    while (pos <= spec.label.size()) {
        const auto plus = spec.label.find('+', pos);
        const auto raw_part = (plus == std::string::npos)
            ? spec.label.substr(pos)
            : spec.label.substr(pos, plus - pos);
        const std::string part = to_lower(trim(raw_part));
        if (part.empty()) throw std::invalid_argument("invalid hotkey syntax: " + spec.label);
        if (part == "ctrl" || part == "control") spec.modifiers |= kModControl;
        else if (part == "shift") spec.modifiers |= kModShift;
        else if (part == "alt") spec.modifiers |= kModAlt;
        else if (part == "win" || part == "super" || part == "meta") spec.modifiers |= kModWin;
        else {
            if (!key_token.empty()) throw std::invalid_argument("hotkey has multiple main keys: " + spec.label);
            key_token = part;
        }
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }

    if (key_token.empty()) throw std::invalid_argument("hotkey missing main key: " + spec.label);
    if (key_token.size() >= 2 && key_token[0] == 'f') {
        std::uint32_t fnum = 0;
        const auto* begin = key_token.data() + 1;
        const auto* end = key_token.data() + key_token.size();
        const auto res = std::from_chars(begin, end, fnum);
        if (res.ec == std::errc{} && res.ptr == end && fnum >= 1 && fnum <= 24) {
            spec.vk = 0x70u + (fnum - 1u); // VK_F1 .. VK_F24
            return spec;
        }
    }
    if (key_token.size() == 1 && std::isalnum(static_cast<unsigned char>(key_token[0]))) {
        spec.vk = static_cast<std::uint32_t>(std::toupper(static_cast<unsigned char>(key_token[0])));
        return spec;
    }
    if (key_token == "printscreen" || key_token == "prtsc") { spec.vk = 0x2Cu; return spec; }
    if (key_token == "pause") { spec.vk = 0x13u; return spec; }
    if (key_token == "insert" || key_token == "ins") { spec.vk = 0x2Du; return spec; }
    if (key_token == "home") { spec.vk = 0x24u; return spec; }
    if (key_token == "end") { spec.vk = 0x23u; return spec; }
    throw std::invalid_argument("unsupported hotkey key: " + key_token);
}

Config parse_config(int argc, char** argv) {
    Config config;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config") {
            if (++i >= argc) throw std::invalid_argument("--config requires a path");
            config.config_file = argv[i];
        }
    }
    if (config.config_file) load_toml_subset(config, *config.config_file);
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto require_value = [&](const char* option) -> std::string {
            if (++i >= argc) throw std::invalid_argument(std::string(option) + " requires a value");
            return argv[i];
        };
        if (arg == "--config") { ++i; }
        else if (arg == "--dump-now") config.dump_now = true;
        else if (arg == "--status") config.query_status = true;
        else if (arg == "--list-monitors") config.list_monitors = true;
        else if (arg == "--self-test") config.self_test = true;
        else if (arg == "--no-audio") config.audio_loopback = false;
        else if (arg == "--mic") config.audio_mic = true;
        else if (arg == "--output-dir") config.output_dir = require_value("--output-dir");
        else if (arg == "--ring-seconds") apply_value(config, "ring_seconds", require_value("--ring-seconds"));
        else if (arg == "--fps") apply_value(config, "target_fps", require_value("--fps"));
        else if (arg == "--width") apply_value(config, "width", require_value("--width"));
        else if (arg == "--height") apply_value(config, "height", require_value("--height"));
        else if (arg == "--gop-seconds") apply_value(config, "gop_seconds", require_value("--gop-seconds"));
        else if (arg == "--monitor") apply_value(config, "monitor_index", require_value("--monitor"));
        else if (arg == "--codec") apply_value(config, "codec", require_value("--codec"));
        else if (arg == "--rate-mode") apply_value(config, "rate_mode", require_value("--rate-mode"));
        else if (arg == "--pace-mode") apply_value(config, "pace_mode", require_value("--pace-mode"));
        else if (arg == "--quality") apply_value(config, "quality", require_value("--quality"));
        else if (arg == "--hotkey") apply_value(config, "hotkey", require_value("--hotkey"));
        else if (arg == "--help" || arg == "-h") throw std::runtime_error(usage_text());
        else throw std::invalid_argument("unknown option: " + arg);
    }
    if (config.ring_seconds == 0 || config.gop_seconds == 0)
        throw std::invalid_argument("ring_seconds and gop_seconds must be nonzero");
    if (config.target_fps > 240)
        throw std::invalid_argument("target_fps must be <= 240 (0 = auto)");
    if ((config.width == 0) != (config.height == 0))
        throw std::invalid_argument("width and height must both be zero (native output) or both be specified");
    if (config.width != 0 && (config.width % 2 != 0 || config.height % 2 != 0))
        throw std::invalid_argument("width and height must be even for NV12 video");
    if (config.quality > 51) throw std::invalid_argument("quality must be in the range 0..51");
    return config;
}

std::string usage_text() {
    return "shadowintel [OPTIONS]\n"
           "  --config FILE       Load TOML scalar config\n"
           "  --output-dir DIR    Replay output directory (default: ./replays)\n"
           "  --ring-seconds N    Replay buffer retention in seconds (default: 30)\n"
           "  --fps N             Target frame rate (0 = auto from display, default: 0)\n"
           "  --width N           Output width (0 = native display)\n"
           "  --height N          Output height (0 = native display)\n"
           "  --gop-seconds N     IDR keyframe interval in seconds (default: 1)\n"
           "  --monitor N         Target Intel-attached monitor index (default: 0)\n"
           "  --codec NAME        h264 | hevc | av1 (default: h264)\n"
           "  --rate-mode MODE    cqp | crf (default: cqp)\n"
           "  --pace-mode MODE    cfr | vfr (default: cfr)\n"
           "  --quality N         0..51, lower is higher quality (default: 23)\n"
           "  --hotkey COMBO      Export hotkey, e.g. F10 or Ctrl+Shift+F9\n"
           "  --no-audio          Disable WASAPI desktop loopback audio capture\n"
           "  --mic               Enable WASAPI microphone capture mixed into replay\n"
           "  --dump-now          Trigger export on running session daemon\n"
           "  --status            Print telemetry counters from running session daemon\n"
           "  --list-monitors     List Intel DXGI adapters and attached outputs\n"
           "  --self-test         Identify portable test target\n"
           "  --help              Show this message\n";
}

} // namespace shadowintel
