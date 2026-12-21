#include "shadowintel/audio_capture.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#include <atomic>
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <thread>

using Microsoft::WRL::ComPtr;
#endif

namespace shadowintel {

std::vector<std::int16_t> mix_audio_window(
    const std::vector<AudioChunk>& loopback,
    const std::vector<AudioChunk>& mic,
    std::int64_t start_pts_100ns,
    std::int64_t end_pts_100ns,
    std::uint32_t target_rate) {
    if (end_pts_100ns <= start_pts_100ns || target_rate == 0) return {};
    if (loopback.empty() && mic.empty()) return {};

    const std::int64_t span_100ns = end_pts_100ns - start_pts_100ns;
    const std::size_t total_frames = static_cast<std::size_t>(
        (span_100ns * static_cast<std::int64_t>(target_rate)) / 10'000'000LL);
    if (total_frames == 0) return {};

    std::vector<float> mixed(total_frames * 2, 0.0f);
    const auto accumulate = [&](const std::vector<AudioChunk>& chunks) {
        for (const auto& chunk : chunks) {
            if (chunk.channels != 2 || chunk.sample_rate != target_rate || chunk.samples.empty()) continue;
            const std::size_t chunk_frames = chunk.samples.size() / 2;
            const std::int64_t offset_frames =
                ((chunk.pts_100ns - start_pts_100ns) * static_cast<std::int64_t>(target_rate)) / 10'000'000LL;
            for (std::size_t f = 0; f < chunk_frames; ++f) {
                const std::int64_t dst = offset_frames + static_cast<std::int64_t>(f);
                if (dst < 0 || static_cast<std::size_t>(dst) >= total_frames) continue;
                const std::size_t di = static_cast<std::size_t>(dst) * 2;
                const std::size_t si = f * 2;
                mixed[di] += chunk.samples[si];
                mixed[di + 1] += chunk.samples[si + 1];
            }
        }
    };

    accumulate(loopback);
    accumulate(mic);

    std::vector<std::int16_t> out(mixed.size());
    for (std::size_t i = 0; i < mixed.size(); ++i) {
        const float clamped = std::clamp(mixed[i], -1.0f, 1.0f);
        out[i] = static_cast<std::int16_t>(std::lrintf(clamped * 32767.0f));
    }
    return out;
}

#ifdef _WIN32
namespace {

enum class SampleFormat { unknown, float32, pcm16, pcm24, pcm32 };

SampleFormat detect_format(const WAVEFORMATEX* wf) {
    if (!wf) return SampleFormat::unknown;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return SampleFormat::float32;
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        if (wf->wBitsPerSample == 16) return SampleFormat::pcm16;
        if (wf->wBitsPerSample == 24) return SampleFormat::pcm24;
        if (wf->wBitsPerSample == 32) return SampleFormat::pcm32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT && wf->wBitsPerSample == 32) return SampleFormat::float32;
        if (ext->SubFormat == KSDATAFORMAT_SUBTYPE_PCM) {
            if (wf->wBitsPerSample == 16) return SampleFormat::pcm16;
            if (wf->wBitsPerSample == 24) return SampleFormat::pcm24;
            if (wf->wBitsPerSample == 32) return SampleFormat::pcm32;
        }
    }
    return SampleFormat::unknown;
}

float read_sample(const BYTE* ptr, SampleFormat fmt) {
    switch (fmt) {
        case SampleFormat::float32: {
            float v = 0.0f;
            std::memcpy(&v, ptr, sizeof(v));
            return v;
        }
        case SampleFormat::pcm16: {
            std::int16_t v = 0;
            std::memcpy(&v, ptr, sizeof(v));
            return static_cast<float>(v) / 32768.0f;
        }
        case SampleFormat::pcm24: {
            std::int32_t v = (static_cast<std::int32_t>(ptr[0])) |
                             (static_cast<std::int32_t>(ptr[1]) << 8) |
                             (static_cast<std::int32_t>(static_cast<std::int8_t>(ptr[2])) << 16);
            return static_cast<float>(v) / 8388608.0f;
        }
        case SampleFormat::pcm32: {
            std::int32_t v = 0;
            std::memcpy(&v, ptr, sizeof(v));
            return static_cast<float>(v) / 2147483648.0f;
        }
        default:
            return 0.0f;
    }
}

std::vector<float> convert_to_stereo_48k(const BYTE* data, UINT32 frames,
                                         const WAVEFORMATEX* wf, SampleFormat fmt,
                                         bool silent) {
    constexpr std::uint32_t kTargetRate = 48000;
    if (frames == 0 || !wf || wf->nChannels == 0 || wf->nSamplesPerSec == 0) return {};
    const std::size_t out_frames = (wf->nSamplesPerSec == kTargetRate)
        ? static_cast<std::size_t>(frames)
        : static_cast<std::size_t>((static_cast<std::uint64_t>(frames) * kTargetRate) / wf->nSamplesPerSec);
    if (out_frames == 0) return {};
    if (silent || !data) return std::vector<float>(out_frames * 2, 0.0f);

    const std::uint32_t ch = wf->nChannels;
    const std::size_t bps = wf->wBitsPerSample / 8;
    const std::size_t frame_bytes = wf->nBlockAlign;

    std::vector<float> stereo_src(static_cast<std::size_t>(frames) * 2, 0.0f);
    for (UINT32 f = 0; f < frames; ++f) {
        const BYTE* row = data + static_cast<std::size_t>(f) * frame_bytes;
        float left = read_sample(row, fmt);
        float right = (ch >= 2) ? read_sample(row + bps, fmt) : left;
        stereo_src[static_cast<std::size_t>(f) * 2] = left;
        stereo_src[static_cast<std::size_t>(f) * 2 + 1] = right;
    }
    if (wf->nSamplesPerSec == kTargetRate) return stereo_src;

    // Linear resample to 48 kHz.
    std::vector<float> out(out_frames * 2, 0.0f);
    const double ratio = static_cast<double>(wf->nSamplesPerSec) / static_cast<double>(kTargetRate);
    for (std::size_t f = 0; f < out_frames; ++f) {
        const double pos = static_cast<double>(f) * ratio;
        const std::size_t i0 = std::min<std::size_t>(static_cast<std::size_t>(pos), frames - 1);
        const std::size_t i1 = std::min<std::size_t>(i0 + 1, frames - 1);
        const float t = static_cast<float>(pos - static_cast<double>(i0));
        out[f * 2] = stereo_src[i0 * 2] * (1.0f - t) + stereo_src[i1 * 2] * t;
        out[f * 2 + 1] = stereo_src[i0 * 2 + 1] * (1.0f - t) + stereo_src[i1 * 2 + 1] * t;
    }
    return out;
}

} // namespace

struct WasapiCapture::Impl {
    Source source;
    const QpcClock& clock;
    AudioRing& ring;
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> active{false};
    std::atomic<std::uint64_t> packets_captured{0};
    std::atomic<std::uint64_t> packets_dropped{0};
    std::atomic<std::uint32_t> sample_rate{48000};
    std::atomic<std::uint32_t> channels{2};
    std::thread worker;

    Impl(Source src, const QpcClock& clk, AudioRing& r)
        : source(src), clock(clk), ring(r) {}

    void run(ComPtr<IAudioClient> client, ComPtr<IAudioCaptureClient> capture,
             std::vector<std::uint8_t> format_bytes, SampleFormat fmt) {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task_index = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
        const auto* wf = reinterpret_cast<const WAVEFORMATEX*>(format_bytes.data());

        if (FAILED(client->Start())) {
            active.store(false, std::memory_order_release);
            if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
            if (SUCCEEDED(com_hr)) CoUninitialize();
            return;
        }
        active.store(true, std::memory_order_release);

        while (!stop_flag.load(std::memory_order_acquire)) {
            UINT32 packet_length = 0;
            HRESULT hr = capture->GetNextPacketSize(&packet_length);
            if (FAILED(hr)) break;
            if (packet_length == 0) {
                Sleep(5);
                continue;
            }
            while (packet_length > 0 && !stop_flag.load(std::memory_order_acquire)) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 qpc_pos = 0;
                hr = capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc_pos);
                if (FAILED(hr)) break;

                if (frames > 0) {
                    const std::int64_t duration_100ns =
                        (static_cast<std::int64_t>(frames) * 10'000'000LL) / wf->nSamplesPerSec;
                    std::int64_t pts_100ns = 0;
                    if (qpc_pos != 0) {
                        // WASAPI pu64QPCPosition is already expressed in 100-nanosecond units.
                        pts_100ns = clock.qpc_100ns_to_relative(static_cast<std::int64_t>(qpc_pos));
                    } else {
                        pts_100ns = clock.now_100ns() - duration_100ns;
                    }
                    if (pts_100ns < 0) pts_100ns = 0;

                    AudioChunk chunk;
                    chunk.pts_100ns = pts_100ns;
                    chunk.duration_100ns = duration_100ns;
                    chunk.sample_rate = 48000;
                    chunk.channels = 2;
                    chunk.samples = convert_to_stereo_48k(
                        data, frames, wf, fmt, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
                    if (!chunk.samples.empty()) {
                        if (ring.push(std::move(chunk))) packets_captured.fetch_add(1, std::memory_order_relaxed);
                        else packets_dropped.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                capture->ReleaseBuffer(frames);
                hr = capture->GetNextPacketSize(&packet_length);
                if (FAILED(hr)) break;
            }
        }

        client->Stop();
        active.store(false, std::memory_order_release);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (SUCCEEDED(com_hr)) CoUninitialize();
    }
};

WasapiCapture::WasapiCapture(Source source, const QpcClock& clock, AudioRing& ring)
    : impl_(std::make_unique<Impl>(source, clock, ring)) {}

WasapiCapture::~WasapiCapture() { stop(); }

bool WasapiCapture::start(std::string& diagnostic) {
    stop();
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        diagnostic = "WASAPI IMMDeviceEnumerator creation failed";
        return false;
    }
    const EDataFlow flow = (impl_->source == Source::loopback) ? eRender : eCapture;
    const ERole role = (impl_->source == Source::loopback) ? eConsole : eCommunications;
    ComPtr<IMMDevice> device;
    hr = enumerator->GetDefaultAudioEndpoint(flow, role, &device);
    if (FAILED(hr)) {
        diagnostic = (impl_->source == Source::loopback)
            ? "no default audio render endpoint for WASAPI loopback"
            : "no default microphone endpoint for WASAPI capture";
        return false;
    }
    ComPtr<IAudioClient> client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(client.GetAddressOf()));
    if (FAILED(hr)) {
        diagnostic = "IAudioClient activation failed";
        return false;
    }
    WAVEFORMATEX* mix_format = nullptr;
    hr = client->GetMixFormat(&mix_format);
    if (FAILED(hr) || !mix_format) {
        diagnostic = "IAudioClient::GetMixFormat failed";
        return false;
    }
    const SampleFormat fmt = detect_format(mix_format);
    if (fmt == SampleFormat::unknown) {
        CoTaskMemFree(mix_format);
        diagnostic = "unsupported WASAPI mix format";
        return false;
    }
    const std::size_t format_size = sizeof(WAVEFORMATEX) + mix_format->cbSize;
    std::vector<std::uint8_t> format_bytes(format_size);
    std::memcpy(format_bytes.data(), mix_format, format_size);
    impl_->sample_rate.store(mix_format->nSamplesPerSec, std::memory_order_relaxed);
    impl_->channels.store(mix_format->nChannels, std::memory_order_relaxed);

    const DWORD stream_flags = (impl_->source == Source::loopback) ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    constexpr REFERENCE_TIME kBufferDuration = 2'000'000; // 200 ms
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags, kBufferDuration, 0, mix_format, nullptr);
    CoTaskMemFree(mix_format);
    if (FAILED(hr)) {
        diagnostic = "IAudioClient::Initialize failed";
        return false;
    }
    ComPtr<IAudioCaptureClient> capture;
    hr = client->GetService(IID_PPV_ARGS(&capture));
    if (FAILED(hr)) {
        diagnostic = "IAudioClient::GetService(IAudioCaptureClient) failed";
        return false;
    }

    impl_->stop_flag.store(false, std::memory_order_release);
    impl_->worker = std::thread([impl = impl_.get(), client, capture,
                                 format_bytes = std::move(format_bytes), fmt]() mutable {
        impl->run(std::move(client), std::move(capture), std::move(format_bytes), fmt);
    });
    diagnostic = (impl_->source == Source::loopback)
        ? "WASAPI loopback audio capture active (" + std::to_string(impl_->sample_rate.load()) + " Hz)"
        : "WASAPI microphone capture active (" + std::to_string(impl_->sample_rate.load()) + " Hz)";
    return true;
}

void WasapiCapture::stop() {
    impl_->stop_flag.store(true, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();
}

AudioCaptureStats WasapiCapture::stats() const {
    return {
        impl_->packets_captured.load(std::memory_order_relaxed),
        impl_->packets_dropped.load(std::memory_order_relaxed),
        impl_->sample_rate.load(std::memory_order_relaxed),
        impl_->channels.load(std::memory_order_relaxed),
        impl_->active.load(std::memory_order_relaxed)
    };
}

#else
struct WasapiCapture::Impl {};
WasapiCapture::WasapiCapture(Source, const QpcClock&, AudioRing&) : impl_(std::make_unique<Impl>()) {}
WasapiCapture::~WasapiCapture() = default;
bool WasapiCapture::start(std::string& diagnostic) {
    diagnostic = "WASAPI audio capture requires Windows";
    return false;
}
void WasapiCapture::stop() {}
AudioCaptureStats WasapiCapture::stats() const { return {}; }
#endif

} // namespace shadowintel
