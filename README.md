# shadowintel

Windows replay-buffer recorder targeting **Intel iGPUs** (Quick Sync / Media Foundation). It captures an attached Intel-owned display via DXGI Desktop Duplication, converts and optionally scales desktop frames to NV12 on the D3D11 Video Processor, captures desktop loopback audio (and optional microphone audio) via WASAPI on a shared `QPC` clock domain, hardware-encodes H.264 or HEVC via Intel Quick Sync Media Foundation MFTs, buffers encoded access units in a bounded GOP-aware RAM ring, and exports atomic MP4 files (H.264/HEVC + AAC) on hotkey press or over a per-session named pipe.

## Verified hardware status

Verified end-to-end on `Intel(R) UHD Graphics` (driver `31.0.101.2127`, `1366x768` laptop panel) with zero capture errors, zero encoder drops, zero audio drops, and clean full `ffmpeg -v error -i <file> -f null -` decode (`exit=0`):

| Configuration | Hardware MFT | Output Stream | `ffprobe` / `ffmpeg` |
| --- | --- | --- | --- |
| Default args (`1366x768`, auto 60 Hz, CFR, H.264, GOP 1s, loopback audio) | `Intel® Quick Sync Video H.264 Encoder MFT` | H.264 High + AAC 48 kHz stereo (`4.42s` video / `4.44s` audio for `5.11s` wall time incl. startup, `0` drops) | `r_frame_rate=60/1`, `avg_frame_rate=60.00 fps`, `audio=aac`, `exit=0` |
| H.264 `1366x768` @ 30 fps CFR + WASAPI loopback | `Intel® Quick Sync Video H.264 Encoder MFT` | H.264 High + AAC 48 kHz stereo (`export_ms=30`) | `r_frame_rate=30/1`, `avg_frame_rate=30/1`, `audio=aac`, `exit=0` |
| H.264 `1280x720` @ 30 fps CFR | `Intel® Quick Sync Video H.264 Encoder MFT` | H.264 High (`1280x720`) | `r_frame_rate=30/1`, `avg_frame_rate=30/1`, `exit=0` |
| H.264 `1366x768` VFR | `Intel® Quick Sync Video H.264 Encoder MFT` | H.264 High (variable durations) | `exit=0` |
| HEVC `1366x768` @ 30 fps CFR | `Intel® Hardware H265 Encoder MFT` | HEVC (`1366x768`) | `r_frame_rate=30/1`, `avg_frame_rate=30/1`, `exit=0` |

AV1 hardware encoding is probed when requested via `--codec av1`; on GPUs without an Intel AV1 MFT, startup fails loudly rather than falling back to software encoding.

## Key fixes over the initial prototype

- **Async MFT output contract:** Intel QSV encoder MFTs advertise `MFT_OUTPUT_STREAM_PROVIDES_SAMPLES` (`0x100`). Passing `pSample = nullptr`, calling `ProcessOutput` once per `METransformHaveOutput` event, and handling `MF_E_TRANSFORM_STREAM_CHANGE` via `GetOutputAvailableType(0)` -> `SetOutputType` resolved the empty-ring stall.
- **Real-time unified GPU pipeline:** Keeping DXGI capture, D3D11 Video Processor conversion (cached per frame sequence so static desktops do zero redundant conversion), and Intel QSV encoding on one thread eliminated cross-thread `ID3D10Multithread` contention (~2.2 ms/frame vs ~100 ms/frame). Anchoring CFR timestamps to `QpcClock` ensures 1.00x real-time playback speed and tight A/V sync even under GPU spikes.
- **Smart defaults:** Unprovided flags default to `target_fps = 0` (auto-detected from display refresh rate, clamped to `24..60`), native display resolution (`0x0`), `h264`, `cqp` quality `23`, `gop_seconds = 1`, `cfr`, `ring_seconds = 30`, desktop loopback audio enabled, mic off, and `F10` hotkey.
- **Shared QPC clock & WASAPI audio:** Added `QpcClock` handling both raw `QueryPerformanceCounter` ticks and WASAPI `pu64QPCPosition` (already in 100 ns units), `AudioRing`, stereo 48 kHz resampling/mixing, and AAC muxing in `IMFSinkWriter`.
- **Wrap-around export safety:** Added `PacketRing::snapshot_window` so exports after exceeding `ring_seconds` start from the oldest retained IDR instead of returning empty.
- **Multi-thread topology & recovery:** Separated `HWND_MESSAGE` hotkey thread, DXGI capture thread (3-slot `D3D11_USAGE_DEFAULT` pool), WASAPI audio threads, high-res pacer/encode thread (3-slot NV12 pool), detached export worker (atomic `.mp4.part` -> `replay_YYYY-MM-DD_HH-MM-SS.mp4`), IPC pipe (`DUMP`, `STATUS`, `QUIT` with clean self-wake teardown), and bounded device-loss recovery.
- **Annex-B parameter sets:** Extracts and caches SPS/PPS (H.264) and VPS/SPS/PPS (HEVC) for `MF_MT_MPEG_SEQUENCE_HEADER` and out-of-band prepending when missing from the leading IDR.

## Build & test

Requirements: CMake 3.23+, C++20 compiler (MSVC static CRT `/MT` or MinGW static libgcc/libstdc++). Runtime requires Windows 10/11 with an Intel DXGI adapter.

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

## CLI & configuration

```powershell
shadowintel --help
shadowintel --list-monitors
shadowintel --config shadowintel.example.toml
shadowintel --codec hevc --fps 60 --width 1280 --height 720 --hotkey "Ctrl+Shift+F9"
shadowintel --status
shadowintel --dump-now
```

Supported TOML keys (see [shadowintel.example.toml](shadowintel.example.toml)): `output_dir`, `ring_seconds`, `target_fps`, `width`, `height`, `gop_seconds`, `monitor_index`, `codec` (`h264|hevc|av1`), `rate_mode` (`cqp|crf`), `pace_mode` (`cfr|vfr`), `quality` (`0..51`), `audio_loopback`, `audio_mic`, and `hotkey`.

Notes:
- Run `shadowintel` at the same integrity level as full-screen/elevated games if Windows UIPI blocks `WM_HOTKEY`; `--dump-now` provides an IPC fallback.
- `oneVPL`, HDR/`P010`, and `Windows.Graphics.Capture` fallback are not implemented in this Media Foundation build.
