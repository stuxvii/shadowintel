#include "shadowintel/recorder.hpp"
#include "shadowintel/audio_capture.hpp"
#include "shadowintel/clock.hpp"
#include "shadowintel/packet_ring.hpp"
#include "shadowintel/video_backend.hpp"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace shadowintel {
namespace {

constexpr std::size_t kCapturePoolSize = 3;
constexpr std::size_t kNv12PoolSize = 6;
constexpr std::size_t kVideoRingByteCap = 512ULL * 1024 * 1024;
constexpr std::size_t kAudioRingByteCap = 64ULL * 1024 * 1024;
constexpr UINT_PTR kHotkeyId = 1;
constexpr int kMaxRecoveries = 5;

std::string hr_message(const char* operation, HRESULT hr) {
    return std::string(operation) + " failed (HRESULT 0x" + [](unsigned long value) {
        constexpr char hex[] = "0123456789ABCDEF";
        std::string out(8, '0');
        for (int i = 7; i >= 0; --i) { out[static_cast<std::size_t>(i)] = hex[value & 0xF]; value >>= 4; }
        return out;
    }(static_cast<unsigned long>(hr)) + ")";
}

bool is_device_lost(HRESULT hr) {
    return hr == DXGI_ERROR_ACCESS_LOST ||
           hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED;
}

std::wstring control_pipe_name() {
    DWORD session_id = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) return {};
    return L"\\\\.\\pipe\\shadowintel_" + std::to_wstring(session_id);
}

bool send_ipc_command(const char* cmd, std::string& response_out) {
    const auto name = control_pipe_name();
    if (name.empty()) {
        response_out = "could not determine the current Windows session";
        return false;
    }
    if (!WaitNamedPipeW(name.c_str(), 1500)) {
        response_out = "no running shadowintel daemon is listening in this session";
        return false;
    }
    HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        response_out = "could not connect to shadowintel control pipe: " + std::to_string(GetLastError());
        return false;
    }
    DWORD written = 0;
    const DWORD cmd_len = static_cast<DWORD>(std::strlen(cmd));
    const BOOL sent = WriteFile(pipe, cmd, cmd_len, &written, nullptr) && written == cmd_len;
    char buf[1024]{};
    DWORD received = 0;
    const BOOL ok = sent && ReadFile(pipe, buf, sizeof(buf) - 1, &received, nullptr) && received > 0;
    CloseHandle(pipe);
    if (!ok) {
        response_out = "shadowintel control pipe did not respond";
        return false;
    }
    response_out.assign(buf, received);
    return true;
}

struct IntelOutputInfo {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_ADAPTER_DESC1 adapter_desc{};
    DXGI_OUTPUT_DESC output_desc{};
    std::uint32_t width{};
    std::uint32_t height{};
};

std::vector<IntelOutputInfo> enumerate_intel_outputs(IDXGIFactory2* factory) {
    std::vector<IntelOutputInfo> list;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 adesc{};
        if (FAILED(adapter->GetDesc1(&adesc))) continue;
        if (adesc.VendorId != 0x8086 || (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC odesc{};
            if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.AttachedToDesktop) {
                IntelOutputInfo info;
                info.adapter = adapter;
                info.output = output;
                info.adapter_desc = adesc;
                info.output_desc = odesc;
                info.width = static_cast<std::uint32_t>(odesc.DesktopCoordinates.right - odesc.DesktopCoordinates.left);
                info.height = static_cast<std::uint32_t>(odesc.DesktopCoordinates.bottom - odesc.DesktopCoordinates.top);
                list.push_back(std::move(info));
            }
        }
    }
    return list;
}

std::string wide_to_utf8(const wchar_t* text) {
    if (!text) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<std::size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), len - 1, nullptr, nullptr);
    return out;
}

int list_monitors_cli() {
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        std::cerr << "shadowintel: " << hr_message("CreateDXGIFactory2", hr) << '\n';
        return 2;
    }
    auto outputs = enumerate_intel_outputs(factory.Get());
    if (outputs.empty()) {
        std::cout << "No attached desktop outputs driven by an Intel (0x8086) adapter.\n";
        return 0;
    }
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        const auto& info = outputs[i];
        std::cout << "[" << i << "] " << wide_to_utf8(info.output_desc.DeviceName)
                  << " " << info.width << "x" << info.height
                  << " adapter=\"" << wide_to_utf8(info.adapter_desc.Description) << "\"\n";
    }
    return 0;
}

struct Telemetry {
    std::atomic<std::uint64_t> frames_captured{0};
    std::atomic<std::uint64_t> timeout_repeats{0};
    std::atomic<std::uint64_t> capture_errors{0};
    std::atomic<std::uint64_t> recoveries{0};
    std::atomic<std::uint64_t> hotkey_events{0};
    std::atomic<std::uint64_t> frames_encoded{0};
    std::atomic<std::uint64_t> idr_count{0};
    std::atomic<std::uint64_t> encode_drops{0};
    std::atomic<std::uint64_t> exports_completed{0};
    std::atomic<std::uint64_t> exports_dropped{0};
    std::atomic<std::uint64_t> export_ms{0};
    std::atomic<std::uint64_t> ring_bytes{0};
    std::atomic<std::uint64_t> audio_packets{0};
    std::atomic<std::uint64_t> audio_drops{0};

    std::string format() const {
        std::ostringstream s;
        s << "frames_captured=" << frames_captured.load()
          << " timeout_repeats=" << timeout_repeats.load()
          << " capture_errors=" << capture_errors.load()
          << " recoveries=" << recoveries.load()
          << " hotkey_events=" << hotkey_events.load()
          << " frames_encoded=" << frames_encoded.load()
          << " idr_count=" << idr_count.load()
          << " encode_drops=" << encode_drops.load()
          << " ring_bytes=" << ring_bytes.load()
          << " audio_packets=" << audio_packets.load()
          << " audio_drops=" << audio_drops.load()
          << " exports_completed=" << exports_completed.load()
          << " exports_dropped=" << exports_dropped.load()
          << " export_ms=" << export_ms.load();
        return s.str();
    }
};

struct Runtime {
    HANDLE instance_mutex{};
    bool mf_started{false};
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<IMFDXGIDeviceManager> mf_device_manager;
    std::uint32_t source_width{};
    std::uint32_t source_height{};
    std::uint32_t refresh_num{60};
    std::uint32_t refresh_den{1};

    void release_gpu() {
        duplication.Reset();
        mf_device_manager.Reset();
        context.Reset();
        device.Reset();
        adapter.Reset();
        factory.Reset();
    }

    ~Runtime() {
        release_gpu();
        if (mf_started) MFShutdown();
        if (instance_mutex) {
            ReleaseMutex(instance_mutex);
            CloseHandle(instance_mutex);
        }
    }
};

bool init_gpu_pipeline(Runtime& runtime, const Config& config, std::string& diagnostic) {
    runtime.release_gpu();
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&runtime.factory));
    if (FAILED(hr)) { diagnostic = hr_message("CreateDXGIFactory2", hr); return false; }

    auto outputs = enumerate_intel_outputs(runtime.factory.Get());
    if (outputs.empty()) {
        diagnostic = "no Intel (0x8086) adapter currently drives an attached desktop output";
        return false;
    }
    const std::size_t idx = (config.monitor_index < outputs.size()) ? config.monitor_index : 0;
    if (config.monitor_index >= outputs.size()) {
        std::cerr << "shadowintel: warning: monitor_index " << config.monitor_index
                  << " out of range; using monitor 0\n";
    }
    auto selected = outputs[idx];
    runtime.adapter = selected.adapter;

    D3D_FEATURE_LEVEL feature_level{};
    constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    hr = D3D11CreateDevice(runtime.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                           D3D11_SDK_VERSION, &runtime.device, &feature_level, &runtime.context);
    if (hr == E_INVALIDARG) {
        hr = D3D11CreateDevice(runtime.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels + 1, 1,
                               D3D11_SDK_VERSION, &runtime.device, &feature_level, &runtime.context);
    }
    if (FAILED(hr)) { diagnostic = hr_message("D3D11CreateDevice", hr); return false; }

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(runtime.device.As(&multithread))) multithread->SetMultithreadProtected(TRUE);

    UINT reset_token = 0;
    hr = MFCreateDXGIDeviceManager(&reset_token, &runtime.mf_device_manager);
    if (FAILED(hr)) { diagnostic = hr_message("MFCreateDXGIDeviceManager", hr); return false; }
    hr = runtime.mf_device_manager->ResetDevice(runtime.device.Get(), reset_token);
    if (FAILED(hr)) { diagnostic = hr_message("IMFDXGIDeviceManager::ResetDevice", hr); return false; }

    ComPtr<IDXGIOutput1> output1;
    hr = selected.output.As(&output1);
    if (FAILED(hr)) { diagnostic = hr_message("QueryInterface(IDXGIOutput1)", hr); return false; }
    hr = output1->DuplicateOutput(runtime.device.Get(), &runtime.duplication);
    if (FAILED(hr)) {
        diagnostic = hr_message("IDXGIOutput1::DuplicateOutput", hr);
        if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
            diagnostic += " (desktop duplication already in use or limit reached)";
        }
        return false;
    }

    DXGI_OUTDUPL_DESC dup_desc{};
    runtime.duplication->GetDesc(&dup_desc);
    runtime.source_width = dup_desc.ModeDesc.Width;
    runtime.source_height = dup_desc.ModeDesc.Height;
    if (dup_desc.ModeDesc.RefreshRate.Numerator > 0 && dup_desc.ModeDesc.RefreshRate.Denominator > 0) {
        runtime.refresh_num = dup_desc.ModeDesc.RefreshRate.Numerator;
        runtime.refresh_den = dup_desc.ModeDesc.RefreshRate.Denominator;
    } else {
        runtime.refresh_num = 60;
        runtime.refresh_den = 1;
    }
    if (runtime.source_width == 0 || runtime.source_height == 0) {
        diagnostic = "duplicated display reported invalid dimensions";
        return false;
    }
    const double hz = static_cast<double>(runtime.refresh_num) / static_cast<double>(runtime.refresh_den);
    diagnostic = "capturing Intel output [" + std::to_string(idx) + "] " +
                 wide_to_utf8(selected.output_desc.DeviceName) + " " +
                 std::to_string(runtime.source_width) + "x" + std::to_string(runtime.source_height) +
                 " @ " + std::to_string(static_cast<int>(std::lround(hz))) + " Hz" +
                 " (" + wide_to_utf8(selected.adapter_desc.Description) + ")";
    return true;
}

class GpuVideoProcessor {
public:
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                    std::uint32_t source_width, std::uint32_t source_height,
                    std::uint32_t width, std::uint32_t height, std::uint32_t fps,
                    std::string& diagnostic) {
        device_ = device;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&video_device_));
        if (FAILED(hr)) { diagnostic = hr_message("QueryInterface(ID3D11VideoDevice)", hr); return false; }
        hr = context->QueryInterface(IID_PPV_ARGS(&video_context_));
        if (FAILED(hr)) { diagnostic = hr_message("QueryInterface(ID3D11VideoContext)", hr); return false; }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {fps, 1};
        content.InputWidth = source_width;
        content.InputHeight = source_height;
        content.OutputFrameRate = {fps, 1};
        content.OutputWidth = width;
        content.OutputHeight = height;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        hr = video_device_->CreateVideoProcessorEnumerator(&content, &enumerator_);
        if (FAILED(hr)) { diagnostic = hr_message("CreateVideoProcessorEnumerator", hr); return false; }
        hr = video_device_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_);
        if (FAILED(hr)) { diagnostic = hr_message("CreateVideoProcessor", hr); return false; }

        D3D11_TEXTURE2D_DESC input_desc{};
        input_desc.Width = source_width;
        input_desc.Height = source_height;
        input_desc.MipLevels = 1;
        input_desc.ArraySize = 1;
        input_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        input_desc.SampleDesc.Count = 1;
        input_desc.Usage = D3D11_USAGE_DEFAULT;
        hr = device->CreateTexture2D(&input_desc, nullptr, &input_texture_);
        if (FAILED(hr)) { diagnostic = hr_message("CreateTexture2D(VP input)", hr); return false; }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_view_desc{};
        input_view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        hr = video_device_->CreateVideoProcessorInputView(input_texture_.Get(), enumerator_.Get(),
                                                          &input_view_desc, &input_view_);
        if (FAILED(hr)) { diagnostic = hr_message("CreateVideoProcessorInputView", hr); return false; }

        source_rect_ = {0, 0, static_cast<LONG>(source_width), static_cast<LONG>(source_height)};
        target_rect_ = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &source_rect_);
        video_context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &target_rect_);

        // Preallocate NV12 output texture pool (avoids per-frame CreateTexture2D overhead).
        D3D11_TEXTURE2D_DESC output_desc{};
        output_desc.Width = width;
        output_desc.Height = height;
        output_desc.MipLevels = 1;
        output_desc.ArraySize = 1;
        output_desc.Format = DXGI_FORMAT_NV12;
        output_desc.SampleDesc.Count = 1;
        output_desc.Usage = D3D11_USAGE_DEFAULT;
        output_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_view_desc{};
        out_view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

        for (std::size_t i = 0; i < kNv12PoolSize; ++i) {
            hr = device->CreateTexture2D(&output_desc, nullptr, &nv12_pool_[i].texture);
            if (FAILED(hr)) { diagnostic = hr_message("CreateTexture2D(NV12 pool)", hr); return false; }
            hr = video_device_->CreateVideoProcessorOutputView(
                nv12_pool_[i].texture.Get(), enumerator_.Get(), &out_view_desc, &nv12_pool_[i].view);
            if (FAILED(hr)) { diagnostic = hr_message("CreateVideoProcessorOutputView", hr); return false; }
        }
        next_slot_ = 0;
        diagnostic = "D3D11 video processor ready (" + std::to_string(source_width) + "x" +
                     std::to_string(source_height) + " BGRA -> " + std::to_string(width) + "x" +
                     std::to_string(height) + " NV12, " + std::to_string(kNv12PoolSize) + "-slot pool)";
        return true;
    }

    ComPtr<ID3D11Texture2D> convert(ID3D11DeviceContext* context, ID3D11Texture2D* source, HRESULT& out_hr) {
        if (!source || !input_texture_) { out_hr = E_POINTER; return {}; }
        context->CopyResource(input_texture_.Get(), source);
        auto& slot = nv12_pool_[next_slot_];
        next_slot_ = (next_slot_ + 1) % kNv12PoolSize;
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input_view_.Get();
        out_hr = video_context_->VideoProcessorBlt(processor_.Get(), slot.view.Get(), frame_number_++, 1, &stream);
        if (FAILED(out_hr)) return {};
        return slot.texture;
    }

private:
    struct Nv12Slot {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
    };
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11VideoDevice> video_device_;
    ComPtr<ID3D11VideoContext> video_context_;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    ComPtr<ID3D11Texture2D> input_texture_;
    ComPtr<ID3D11VideoProcessorInputView> input_view_;
    std::array<Nv12Slot, kNv12PoolSize> nv12_pool_{};
    std::size_t next_slot_{0};
    RECT source_rect_{};
    RECT target_rect_{};
    UINT frame_number_{};
};

// Shared handoff slot between capture thread and pacer/encode thread.
struct LatestSurfaceSlot {
    std::mutex mutex;
    ComPtr<ID3D11Texture2D> texture;
    std::uint64_t seq_id{0};
    std::int64_t capture_pts_100ns{0};
};

std::atomic<bool> g_stop_requested{false};

BOOL WINAPI console_control_handler(DWORD control_type) {
    if (control_type == CTRL_C_EVENT || control_type == CTRL_BREAK_EVENT ||
        control_type == CTRL_CLOSE_EVENT || control_type == CTRL_SHUTDOWN_EVENT) {
        g_stop_requested.store(true, std::memory_order_relaxed);
        return TRUE;
    }
    return FALSE;
}

HWND create_message_window() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ShadowIntelMsgWnd";
    RegisterClassW(&wc);
    return CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                           HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
}

void wake_control_pipe() {
    const auto name = control_pipe_name();
    if (name.empty()) return;
    HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(pipe, "STOP", 4, &written, nullptr);
        CloseHandle(pipe);
    }
}

int run_session(Runtime& runtime, const Config& config, Telemetry& telemetry, bool& needs_recovery) {
    needs_recovery = false;
    Config active_config = config;
    if (active_config.target_fps == 0) {
        const double hz = static_cast<double>(runtime.refresh_num) /
                          static_cast<double>(std::max(1u, runtime.refresh_den));
        active_config.target_fps = std::clamp<std::uint32_t>(
            static_cast<std::uint32_t>(std::lround(hz)), 24u, 60u);
        std::cout << "shadowintel: auto-selected target_fps=" << active_config.target_fps
                  << " (display refresh ~" << std::lround(hz) << " Hz)" << std::endl;
    }
    if (active_config.width == 0 && active_config.height == 0) {
        active_config.width = runtime.source_width;
        active_config.height = runtime.source_height;
        std::cout << "shadowintel: using native display resolution "
                  << active_config.width << 'x' << active_config.height << '\n';
    } else if (active_config.width > runtime.source_width || active_config.height > runtime.source_height) {
        std::cerr << "shadowintel: warning: requested output "
                  << active_config.width << 'x' << active_config.height
                  << " exceeds source display " << runtime.source_width << 'x' << runtime.source_height
                  << " and will be upscaled\n";
    }

    VideoBackend backend;
    std::string diagnostic;
    if (!backend.initialize(active_config, active_config.width, active_config.height,
                            runtime.mf_device_manager.Get(), diagnostic)) {
        std::cerr << "shadowintel: " << diagnostic << std::endl;
        return 3;
    }
    std::cout << "shadowintel: " << diagnostic << std::endl;

    GpuVideoProcessor video_processor;
    if (!video_processor.initialize(runtime.device.Get(), runtime.context.Get(),
                                    runtime.source_width, runtime.source_height,
                                    active_config.width, active_config.height,
                                    active_config.target_fps, diagnostic)) {
        std::cerr << "shadowintel: " << diagnostic << std::endl;
        return 3;
    }
    std::cout << "shadowintel: " << diagnostic << std::endl;

    QpcClock clock;
    const std::int64_t retention_100ns = static_cast<std::int64_t>(active_config.ring_seconds) * 10'000'000LL;
    PacketRing video_ring(retention_100ns, kVideoRingByteCap);
    AudioRing loopback_ring(retention_100ns, kAudioRingByteCap);
    AudioRing mic_ring(retention_100ns, kAudioRingByteCap / 2);

    std::unique_ptr<WasapiCapture> loopback_cap;
    if (active_config.audio_loopback) {
        loopback_cap = std::make_unique<WasapiCapture>(WasapiCapture::Source::loopback, clock, loopback_ring);
        std::string audio_diag;
        if (loopback_cap->start(audio_diag)) std::cout << "shadowintel: " << audio_diag << std::endl;
        else std::cerr << "shadowintel: warning: " << audio_diag << " (continuing video-only)" << std::endl;
    }
    std::unique_ptr<WasapiCapture> mic_cap;
    if (active_config.audio_mic) {
        mic_cap = std::make_unique<WasapiCapture>(WasapiCapture::Source::microphone, clock, mic_ring);
        std::string mic_diag;
        if (mic_cap->start(mic_diag)) std::cout << "shadowintel: " << mic_diag << '\n';
        else std::cerr << "shadowintel: warning: " << mic_diag << '\n';
    }

    std::atomic<bool> session_stop{false};
    std::atomic<bool> device_lost_flag{false};
    std::atomic<std::int64_t> latest_encoded_pts{-1};
    std::atomic<bool> export_requested{false};

    std::mutex export_mutex;
    std::condition_variable export_condition;
    std::deque<std::int64_t> export_requests;
    bool export_shutdown = false;

    // 1. Export worker thread (detached disk I/O + muxing).
    std::thread export_worker([&] {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            std::int64_t requested_pts = 0;
            {
                std::unique_lock lock(export_mutex);
                export_condition.wait(lock, [&] { return export_shutdown || !export_requests.empty(); });
                if (export_shutdown && export_requests.empty()) break;
                requested_pts = export_requests.front();
                export_requests.pop_front();
            }
            const std::int64_t start_query = std::max<std::int64_t>(0, requested_pts - retention_100ns);
            auto snapshot = video_ring.snapshot_window(start_query, requested_pts);
            if (snapshot.empty()) {
                std::cerr << "replay request ignored: no IDR-aligned encoded frames are buffered yet\n";
                continue;
            }
            const std::int64_t aligned_start = snapshot.front().pts_100ns;
            const std::int64_t end_pts = snapshot.back().pts_100ns +
                std::max<std::int64_t>(snapshot.back().duration_100ns, 10'000'000LL / active_config.target_fps);

            std::vector<std::int16_t> mixed_audio;
            if (active_config.audio_loopback || active_config.audio_mic) {
                auto lb_chunks = active_config.audio_loopback
                    ? loopback_ring.snapshot_range(aligned_start, end_pts) : std::vector<AudioChunk>{};
                auto mc_chunks = active_config.audio_mic
                    ? mic_ring.snapshot_range(aligned_start, end_pts) : std::vector<AudioChunk>{};
                mixed_audio = mix_audio_window(lb_chunks, mc_chunks, aligned_start, end_pts, 48000);
            }

            const auto t_start = std::chrono::steady_clock::now();
            std::string export_msg;
            if (backend.export_mp4(active_config, snapshot, mixed_audio, export_msg)) {
                telemetry.exports_completed.fetch_add(1, std::memory_order_relaxed);
                std::cout << "shadowintel: " << export_msg << std::endl;
            } else {
                std::cerr << "replay export failed: " << export_msg << std::endl;
            }
            telemetry.export_ms.fetch_add(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t_start).count()),
                std::memory_order_relaxed);
        }
        if (SUCCEEDED(com_hr)) CoUninitialize();
    });

    // 2. IPC control pipe thread (DUMP / STATUS).
    std::atomic<bool> control_shutdown{false};
    std::thread control_worker([&] {
        const auto pipe_name = control_pipe_name();
        while (!control_shutdown.load(std::memory_order_acquire)) {
            HANDLE pipe = CreateNamedPipeW(
                pipe_name.c_str(), PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1, 1024, 64, 0, nullptr);
            if (pipe == INVALID_HANDLE_VALUE) break;
            BOOL connected = ConnectNamedPipe(pipe, nullptr);
            if (!connected && GetLastError() == ERROR_PIPE_CONNECTED) connected = TRUE;
            if (connected && !control_shutdown.load(std::memory_order_acquire)) {
                char request[32]{};
                DWORD received = 0;
                if (ReadFile(pipe, request, sizeof(request), &received, nullptr) && received > 0) {
                    DWORD written = 0;
                    if (received >= 4 && std::memcmp(request, "DUMP", 4) == 0) {
                        export_requested.store(true, std::memory_order_release);
                        WriteFile(pipe, "OK", 2, &written, nullptr);
                    } else if (received >= 6 && std::memcmp(request, "STATUS", 6) == 0) {
                        const std::string reply = telemetry.format() + " " + backend.status();
                        WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()), &written, nullptr);
                    } else if (received >= 4 && std::memcmp(request, "QUIT", 4) == 0) {
                        g_stop_requested.store(true, std::memory_order_release);
                        WriteFile(pipe, "OK", 2, &written, nullptr);
                    }
                }
            }
            FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
    });

    // 3. Unified GPU pipeline thread (DXGI capture -> D3D11 Video Processor -> Intel QSV encode).
    // Keeping all D3D11 immediate-context operations on one thread eliminates cross-thread
    // ID3D10Multithread contention (measured ~2.2 ms/frame vs ~100 ms/frame when split).
    std::thread pipeline_worker([&] {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const std::int64_t tick_100ns = 10'000'000LL / active_config.target_fps;
        const auto tick_ns = std::chrono::nanoseconds(1'000'000'000LL / active_config.target_fps);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

        std::array<ComPtr<ID3D11Texture2D>, kCapturePoolSize> cap_pool;
        D3D11_TEXTURE2D_DESC pool_desc{};
        std::size_t cap_slot = 0;
        ComPtr<ID3D11Texture2D> latest_bgra;
        std::uint64_t seq = 0;
        std::uint64_t last_converted_seq = 0;
        std::uint64_t last_vfr_seq = 0;
        ComPtr<ID3D11Texture2D> cached_nv12;
        std::int64_t cfr_origin_100ns = -1;
        std::int64_t last_slot_index = -1;
        std::int64_t last_vfr_pts = 0;
        auto next_deadline = std::chrono::steady_clock::now();

        auto push_encoded = [&](std::vector<EncodedPacket>& packets) {
            for (auto& packet : packets) {
                if (packet.duration_100ns <= 0) packet.duration_100ns = tick_100ns;
                const bool idr = packet.idr;
                const std::int64_t pkt_pts = packet.pts_100ns;
                if (video_ring.push(std::move(packet))) {
                    telemetry.frames_encoded.fetch_add(1, std::memory_order_relaxed);
                    if (idr) telemetry.idr_count.fetch_add(1, std::memory_order_relaxed);
                    latest_encoded_pts.store(pkt_pts, std::memory_order_release);
                } else {
                    telemetry.encode_drops.fetch_add(1, std::memory_order_relaxed);
                }
            }
            telemetry.ring_bytes.store(video_ring.stats().bytes, std::memory_order_relaxed);
        };

        while (!session_stop.load(std::memory_order_acquire)) {
            const auto now = std::chrono::steady_clock::now();
            if (now < next_deadline) {
                const auto wait_100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(next_deadline - now).count() / 100;
                if (timer && wait_100ns > 0) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -wait_100ns;
                    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer, 100);
                } else {
                    std::this_thread::sleep_until(next_deadline);
                }
            }
            if (session_stop.load(std::memory_order_acquire)) break;

            next_deadline += tick_ns;
            const auto after_wait = std::chrono::steady_clock::now();
            if (after_wait - next_deadline > tick_ns * 2) next_deadline = after_wait + tick_ns;

            // Non-blocking acquire so DWM is never stalled and static screens reuse cached NV12.
            DXGI_OUTDUPL_FRAME_INFO frame_info{};
            ComPtr<IDXGIResource> desktop_resource;
            const HRESULT acq_hr = runtime.duplication->AcquireNextFrame(0, &frame_info, &desktop_resource);
            if (acq_hr == DXGI_ERROR_WAIT_TIMEOUT) {
                telemetry.timeout_repeats.fetch_add(1, std::memory_order_relaxed);
            } else if (is_device_lost(acq_hr)) {
                telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                device_lost_flag.store(true, std::memory_order_release);
                session_stop.store(true, std::memory_order_release);
                break;
            } else if (FAILED(acq_hr)) {
                telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                std::cerr << hr_message("AcquireNextFrame", acq_hr) << '\n';
                session_stop.store(true, std::memory_order_release);
                break;
            } else {
                ComPtr<ID3D11Texture2D> acquired;
                const HRESULT q_hr = desktop_resource.As(&acquired);
                if (FAILED(q_hr)) {
                    runtime.duplication->ReleaseFrame();
                    telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                D3D11_TEXTURE2D_DESC desc{};
                acquired->GetDesc(&desc);
                if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
                    runtime.duplication->ReleaseFrame();
                    telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                    std::cerr << "unsupported desktop pixel format; BGRA8/RGBA8 required\n";
                    break;
                }
                if (!cap_pool[0] || pool_desc.Width != desc.Width || pool_desc.Height != desc.Height ||
                    pool_desc.Format != desc.Format) {
                    pool_desc = desc;
                    pool_desc.BindFlags = 0;
                    pool_desc.MiscFlags = 0;
                    pool_desc.Usage = D3D11_USAGE_DEFAULT;
                    pool_desc.CPUAccessFlags = 0;
                    pool_desc.MipLevels = 1;
                    pool_desc.ArraySize = 1;
                    pool_desc.SampleDesc.Count = 1;
                    pool_desc.SampleDesc.Quality = 0;
                    bool pool_ok = true;
                    for (std::size_t i = 0; i < kCapturePoolSize; ++i) {
                        if (FAILED(runtime.device->CreateTexture2D(&pool_desc, nullptr, &cap_pool[i]))) {
                            pool_ok = false;
                            break;
                        }
                    }
                    if (!pool_ok) {
                        runtime.duplication->ReleaseFrame();
                        telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                auto& dst = cap_pool[cap_slot];
                cap_slot = (cap_slot + 1) % kCapturePoolSize;
                runtime.context->CopyResource(dst.Get(), acquired.Get());
                const HRESULT rel_hr = runtime.duplication->ReleaseFrame();
                if (is_device_lost(rel_hr)) {
                    device_lost_flag.store(true, std::memory_order_release);
                    session_stop.store(true, std::memory_order_release);
                    break;
                }
                if (FAILED(rel_hr)) {
                    telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                latest_bgra = dst;
                ++seq;
                telemetry.frames_captured.fetch_add(1, std::memory_order_relaxed);
            }

            if (!latest_bgra) continue;

            const std::int64_t wall_now = clock.now_100ns();
            std::int64_t encode_pts = 0;
            std::int64_t encode_dur = tick_100ns;
            if (active_config.pace_mode == PaceMode::vfr) {
                if (seq == last_vfr_seq) continue;
                last_vfr_seq = seq;
                encode_pts = wall_now;
                encode_dur = (last_vfr_pts > 0 && wall_now > last_vfr_pts)
                    ? (wall_now - last_vfr_pts) : tick_100ns;
                last_vfr_pts = wall_now;
            } else {
                // Anchor CFR grid to the shared QPC clock so playback is ALWAYS 1.00x real-time.
                if (cfr_origin_100ns < 0) cfr_origin_100ns = wall_now;
                const std::int64_t slot_index = (wall_now - cfr_origin_100ns) / tick_100ns;
                if (slot_index <= last_slot_index) continue;
                if (last_slot_index >= 0) {
                    encode_dur = (slot_index - last_slot_index) * tick_100ns;
                }
                last_slot_index = slot_index;
                encode_pts = cfr_origin_100ns + slot_index * tick_100ns;
            }

            // Convert BGRA->NV12 only when a new desktop frame arrived.
            if (!cached_nv12 || seq != last_converted_seq) {
                HRESULT vp_hr = S_OK;
                auto nv12 = video_processor.convert(runtime.context.Get(), latest_bgra.Get(), vp_hr);
                if (!nv12) {
                    if (is_device_lost(vp_hr)) {
                        device_lost_flag.store(true, std::memory_order_release);
                        session_stop.store(true, std::memory_order_release);
                    } else {
                        telemetry.capture_errors.fetch_add(1, std::memory_order_relaxed);
                        session_stop.store(true, std::memory_order_release);
                    }
                    break;
                }
                cached_nv12 = std::move(nv12);
                last_converted_seq = seq;
            }

            auto encoded = backend.encode(cached_nv12.Get(), encode_pts, encode_dur);
            push_encoded(encoded);
            if (backend.device_invalidated()) {
                device_lost_flag.store(true, std::memory_order_release);
                session_stop.store(true, std::memory_order_release);
                break;
            }
        }

        auto drained = backend.drain();
        push_encoded(drained);
        telemetry.encode_drops.store(
            telemetry.encode_drops.load(std::memory_order_relaxed) + backend.stats().encode_drops,
            std::memory_order_relaxed);
        if (timer) CloseHandle(timer);
        if (SUCCEEDED(com_hr)) CoUninitialize();
    });

    // 5. Main / UI hotkey thread (hidden message-only window, zero disk I/O).
    HWND msg_wnd = create_message_window();
    const bool hotkey_registered = RegisterHotKey(
        msg_wnd, static_cast<int>(kHotkeyId),
        active_config.hotkey.modifiers | MOD_NOREPEAT,
        active_config.hotkey.vk) != FALSE;
    if (hotkey_registered) {
        std::cout << "Press " << active_config.hotkey.label
                  << " to export the buffered replay; Ctrl+C to stop.\n";
    } else {
        std::cerr << "warning: could not register hotkey " << active_config.hotkey.label
                  << " (may be in use or blocked by UIPI); use --dump-now or Ctrl+C to stop.\n";
    }

    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    while (!session_stop.load(std::memory_order_acquire) && !g_stop_requested.load(std::memory_order_relaxed)) {
        MSG msg{};
        while (PeekMessageW(&msg, msg_wnd, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY && msg.wParam == kHotkeyId) {
                telemetry.hotkey_events.fetch_add(1, std::memory_order_relaxed);
                export_requested.store(true, std::memory_order_release);
            }
            if (msg.message == WM_QUIT) g_stop_requested.store(true, std::memory_order_relaxed);
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (export_requested.exchange(false, std::memory_order_acq_rel)) {
            const std::int64_t latest = latest_encoded_pts.load(std::memory_order_acquire);
            if (latest >= 0) {
                std::lock_guard lock(export_mutex);
                if (export_requests.size() >= 2) {
                    export_requests.pop_front();
                    telemetry.exports_dropped.fetch_add(1, std::memory_order_relaxed);
                }
                export_requests.push_back(latest);
                export_condition.notify_one();
            } else {
                std::cerr << "replay request ignored: encoder has not produced a buffered IDR yet\n";
            }
        }
        if (loopback_cap || mic_cap) {
            std::uint64_t cap = 0, drp = 0;
            if (loopback_cap) { const auto s = loopback_cap->stats(); cap += s.packets_captured; drp += s.packets_dropped; }
            if (mic_cap) { const auto s = mic_cap->stats(); cap += s.packets_captured; drp += s.packets_dropped; }
            telemetry.audio_packets.store(cap, std::memory_order_relaxed);
            telemetry.audio_drops.store(drp, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Teardown in safe dependency order.
    session_stop.store(true, std::memory_order_release);
    if (pipeline_worker.joinable()) pipeline_worker.join();
    if (loopback_cap) loopback_cap->stop();
    if (mic_cap) mic_cap->stop();
    {
        std::lock_guard lock(export_mutex);
        export_shutdown = true;
    }
    export_condition.notify_all();
    control_shutdown.store(true, std::memory_order_release);
    wake_control_pipe();
    if (control_worker.joinable()) control_worker.join();
    if (export_worker.joinable()) export_worker.join();
    if (hotkey_registered) UnregisterHotKey(msg_wnd, static_cast<int>(kHotkeyId));
    if (msg_wnd) DestroyWindow(msg_wnd);
    SetThreadExecutionState(ES_CONTINUOUS);

    std::cout << backend.status() << '\n';
    needs_recovery = device_lost_flag.load(std::memory_order_acquire) &&
                     !g_stop_requested.load(std::memory_order_relaxed);
    return needs_recovery ? 5 : (telemetry.capture_errors.load() == 0 ? 0 : 4);
}

} // namespace

int run_recorder(const Config& config) {
    if (config.list_monitors) return list_monitors_cli();
    if (config.dump_now) {
        std::string reply;
        if (send_ipc_command("DUMP", reply) && reply == "OK") {
            std::cout << "shadowintel: replay export request queued\n";
            return 0;
        }
        std::cerr << "shadowintel: " << reply << '\n';
        return 2;
    }
    if (config.query_status) {
        std::string reply;
        if (send_ipc_command("STATUS", reply)) {
            std::cout << "shadowintel: " << reply << '\n';
            return 0;
        }
        std::cerr << "shadowintel: " << reply << '\n';
        return 2;
    }

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
        std::cerr << "shadowintel: " << hr_message("CoInitializeEx", com_hr) << '\n';
        return 2;
    }

    Runtime runtime;
    DWORD session_id = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
        std::cerr << "shadowintel: ProcessIdToSessionId failed\n";
        return 2;
    }
    const auto mutex_name = std::wstring(L"Global\\shadowintel_") + std::to_wstring(session_id);
    runtime.instance_mutex = CreateMutexW(nullptr, TRUE, mutex_name.c_str());
    if (!runtime.instance_mutex) {
        std::cerr << "shadowintel: CreateMutexW failed: " << GetLastError() << '\n';
        return 2;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        std::cerr << "shadowintel: another shadowintel instance is already running\n";
        return 2;
    }

    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(mf_hr)) {
        std::cerr << "shadowintel: " << hr_message("MFStartup", mf_hr) << '\n';
        return 2;
    }
    runtime.mf_started = true;

    g_stop_requested.store(false, std::memory_order_relaxed);
    const bool handler_registered = SetConsoleCtrlHandler(console_control_handler, TRUE) != FALSE;

    Telemetry telemetry;
    int exit_code = 0;
    for (int attempt = 0; attempt <= kMaxRecoveries; ++attempt) {
        std::string diag;
        if (!init_gpu_pipeline(runtime, config, diag)) {
            std::cerr << "shadowintel: " << diag << '\n';
            if (attempt < kMaxRecoveries && !g_stop_requested.load(std::memory_order_relaxed)) {
                telemetry.recoveries.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            exit_code = 2;
            break;
        }
        std::cout << "shadowintel: " << diag << '\n';
        bool needs_recovery = false;
        exit_code = run_session(runtime, config, telemetry, needs_recovery);
        if (!needs_recovery) break;
        telemetry.recoveries.fetch_add(1, std::memory_order_relaxed);
        std::cerr << "shadowintel: display/device reset detected; recovering (attempt "
                  << (attempt + 1) << '/' << kMaxRecoveries << ")...\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(750));
    }

    if (handler_registered) SetConsoleCtrlHandler(console_control_handler, FALSE);
    std::cout << "capture stopped: " << telemetry.format() << '\n';
    if (SUCCEEDED(com_hr)) CoUninitialize();
    return exit_code;
}

} // namespace shadowintel
#else
#include <iostream>
namespace shadowintel {
int run_recorder(const Config&) {
    std::cerr << "shadowintel recorder runtime requires Windows 10 or later\n";
    return 2;
}
} // namespace shadowintel
#endif
