#include "shadowintel/video_backend.hpp"

#ifdef _WIN32
#include <windows.h>
#include <codecapi.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace shadowintel {
namespace {

constexpr std::size_t kMaxPendingInputs = 8;

std::string format_hr(HRESULT hr) {
    std::ostringstream stream;
    stream << "HRESULT 0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
           << static_cast<unsigned long>(hr);
    return stream.str();
}

bool is_device_lost_hr(HRESULT hr) {
    return hr == MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED ||
           hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_ACCESS_LOST;
}

GUID codec_to_mf_subtype(Codec codec) {
    switch (codec) {
        case Codec::h264: return MFVideoFormat_H264;
        case Codec::hevc: return MFVideoFormat_HEVC;
        case Codec::av1:  return MFVideoFormat_AV1;
    }
    return MFVideoFormat_H264;
}

const char* codec_name(Codec codec) {
    switch (codec) {
        case Codec::h264: return "H.264";
        case Codec::hevc: return "HEVC";
        case Codec::av1:  return "AV1";
    }
    return "H.264";
}

bool matches_intel_name(const std::wstring& name) {
    return name.find(L"Intel") != std::wstring::npos ||
           name.find(L"Quick Sync") != std::wstring::npos;
}

ComPtr<IMFMediaType> make_video_type(const GUID& subtype, std::uint32_t width,
                                     std::uint32_t height, std::uint32_t fps) {
    ComPtr<IMFMediaType> type;
    if (FAILED(MFCreateMediaType(&type))) return {};
    if (FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(type->SetGUID(MF_MT_SUBTYPE, subtype)) ||
        FAILED(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height)) ||
        FAILED(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1)) ||
        FAILED(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) ||
        FAILED(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) {
        return {};
    }
    return type;
}

ComPtr<IMFMediaType> clone_media_type(IMFMediaType* source) {
    if (!source) return {};
    ComPtr<IMFMediaType> copy;
    if (FAILED(MFCreateMediaType(&copy))) return {};
    if (FAILED(source->CopyAllItems(copy.Get()))) return {};
    return copy;
}

bool copy_sample_bytes(IMFSample* sample, std::vector<std::uint8_t>& bytes) {
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
    BYTE* data = nullptr;
    DWORD max_length = 0;
    DWORD current_length = 0;
    if (FAILED(buffer->Lock(&data, &max_length, &current_length))) return false;
    bytes.assign(data, data + current_length);
    buffer->Unlock();
    return true;
}

std::wstring format_wall_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm local_tm{};
    localtime_s(&local_tm, &tt);
    std::wostringstream out;
    out << std::put_time(&local_tm, L"%Y-%m-%d_%H-%M-%S");
    return out.str();
}

std::filesystem::path make_unique_final_path(const std::filesystem::path& directory) {
    const std::wstring stamp = format_wall_timestamp();
    std::filesystem::path candidate = directory / (L"replay_" + stamp + L".mp4");
    std::error_code ec;
    for (int suffix = 1; std::filesystem::exists(candidate, ec) && suffix < 1000; ++suffix) {
        candidate = directory / (L"replay_" + stamp + L"_" + std::to_wstring(suffix) + L".mp4");
    }
    return candidate;
}

std::filesystem::path make_temp_part_path(const std::filesystem::path& directory) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    static std::atomic<std::uint64_t> seq{0};
    const auto id = seq.fetch_add(1, std::memory_order_relaxed);
    return directory / (L".tmp_replay_" + std::to_wstring(ms) + L"_" + std::to_wstring(id) + L".mp4.part");
}

class TransformEventCallback final : public IMFAsyncCallback {
public:
    struct EventItem {
        MediaEventType type{};
        HRESULT status{S_OK};
    };

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFAsyncCallback)) {
            *object = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEventGenerator> gen;
        {
            std::lock_guard lock(mutex_);
            gen = generator_;
        }
        if (!gen) return S_OK;
        ComPtr<IMFMediaEvent> event;
        HRESULT hr = gen->EndGetEvent(result, &event);
        if (SUCCEEDED(hr) && event) {
            EventItem item{};
            if (SUCCEEDED(event->GetType(&item.type))) {
                event->GetStatus(&item.status);
                {
                    std::lock_guard lock(mutex_);
                    events_.push_back(item);
                }
                cv_.notify_one();
            }
        }
        if (!stopped_.load(std::memory_order_acquire)) {
            const HRESULT begin_hr = gen->BeginGetEvent(this, nullptr);
            if (FAILED(begin_hr)) return begin_hr;
        }
        return hr;
    }

    HRESULT begin(IMFMediaEventGenerator* generator) {
        {
            std::lock_guard lock(mutex_);
            generator_ = generator;
        }
        stopped_.store(false, std::memory_order_release);
        return generator->BeginGetEvent(this, nullptr);
    }

    void stop() {
        stopped_.store(true, std::memory_order_release);
        {
            std::lock_guard lock(mutex_);
            generator_.Reset();
        }
        cv_.notify_all();
    }

    bool pop(EventItem& item) {
        std::lock_guard lock(mutex_);
        if (events_.empty()) return false;
        item = events_.front();
        events_.pop_front();
        return true;
    }

    bool wait_for_event(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock(mutex_);
        return cv_.wait_until(lock, deadline, [this] {
            return !events_.empty() || stopped_.load(std::memory_order_acquire);
        });
    }

private:
    std::atomic<ULONG> references_{1};
    std::atomic<bool> stopped_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    ComPtr<IMFMediaEventGenerator> generator_;
    std::deque<EventItem> events_;
};

} // namespace

struct VideoBackend::Impl {
    Codec codec{Codec::h264};
    ComPtr<IMFTransform> transform;
    ComPtr<ICodecAPI> codec_api;
    ComPtr<IMFMediaEventGenerator> event_generator;
    ComPtr<TransformEventCallback> event_callback;
    ComPtr<ID3D11Device> d3d_device;

    mutable std::mutex type_mutex;
    ComPtr<IMFMediaType> output_type;
    std::vector<std::uint8_t> cached_headers; // Annex-B SPS/PPS (H.264) or VPS/SPS/PPS (HEVC)

    struct QueuedInput {
        ComPtr<IMFSample> sample;
        std::uint64_t frame_index{};
        bool force_keyframe{false};
    };
    std::deque<QueuedInput> pending_inputs;

    DWORD input_credits{};
    DWORD output_flags{};
    DWORD output_buffer_size{};
    DWORD input_stream_id{};
    DWORD output_stream_id{};
    DWORD input_stream_count{};
    DWORD output_stream_count{};
    std::uint32_t gop_frames{120};
    std::uint64_t queued_frame_index{};
    bool drain_complete{false};
    bool draining{false};
    std::atomic<bool> device_invalidated{false};
    std::uint64_t inputs_queued{};
    std::uint64_t inputs_submitted{};
    std::uint64_t need_input_events{};
    std::uint64_t have_output_events{};
    std::uint64_t output_calls{};
    std::uint64_t output_samples{};
    std::uint64_t encode_drops{};
    HRESULT last_output_error{S_OK};
    HRESULT last_input_error{S_OK};
    std::uint32_t fps{};
    bool started{false};
    bool asynchronous{false};
    bool mft_provides_output_samples{false};

    void update_output_stream_info() {
        if (!transform) return;
        MFT_OUTPUT_STREAM_INFO stream_info{};
        if (SUCCEEDED(transform->GetOutputStreamInfo(output_stream_id, &stream_info))) {
            output_flags = stream_info.dwFlags;
            output_buffer_size = stream_info.cbSize;
            mft_provides_output_samples =
                (stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                        MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        }
    }

    void handle_stream_change() {
        ComPtr<IMFMediaType> available;
        if (SUCCEEDED(transform->GetOutputAvailableType(output_stream_id, 0, &available)) && available) {
            if (SUCCEEDED(transform->SetOutputType(output_stream_id, available.Get(), 0))) {
                std::lock_guard lock(type_mutex);
                output_type = clone_media_type(available.Get());
            }
        } else {
            ComPtr<IMFMediaType> current;
            if (SUCCEEDED(transform->GetOutputCurrentType(output_stream_id, &current)) && current) {
                std::lock_guard lock(type_mutex);
                output_type = clone_media_type(current.Get());
            }
        }
        update_output_stream_info();
    }

    bool submit_sample(const QueuedInput& item) {
        if (codec_api && (item.force_keyframe || (item.frame_index % gop_frames == 0))) {
            VARIANT force_kf;
            VariantInit(&force_kf);
            force_kf.vt = VT_UI4;
            force_kf.ulVal = 1;
            codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &force_kf);
            VariantClear(&force_kf);
        }
        const HRESULT hr = transform->ProcessInput(input_stream_id, item.sample.Get(), 0);
        if (SUCCEEDED(hr)) {
            ++inputs_submitted;
            return true;
        }
        last_input_error = hr;
        if (is_device_lost_hr(hr)) device_invalidated.store(true, std::memory_order_release);
        return false;
    }

    std::vector<EncodedPacket> process_one_output(std::int64_t fallback_pts,
                                                   std::int64_t fallback_duration) {
        std::vector<EncodedPacket> packets;
        if (!transform) return packets;

        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = output_stream_id;
        ComPtr<IMFSample> caller_sample;

        if (!mft_provides_output_samples) {
            if (FAILED(MFCreateSample(&caller_sample))) return packets;
            ComPtr<IMFMediaBuffer> buffer;
            const DWORD size = std::max<DWORD>(output_buffer_size, 1024 * 1024);
            if (FAILED(MFCreateMemoryBuffer(size, &buffer))) return packets;
            if (FAILED(caller_sample->AddBuffer(buffer.Get()))) return packets;
            output.pSample = caller_sample.Get();
        } else {
            // Intel QSV sets MFT_OUTPUT_STREAM_PROVIDES_SAMPLES (0x100): caller MUST pass nullptr.
            output.pSample = nullptr;
        }

        DWORD status = 0;
        const HRESULT hr = transform->ProcessOutput(0, 1, &output, &status);
        ++output_calls;
        if (output.pEvents) {
            output.pEvents->Release();
            output.pEvents = nullptr;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return packets;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            handle_stream_change();
            return packets;
        }
        if (FAILED(hr)) {
            last_output_error = hr;
            if (is_device_lost_hr(hr)) device_invalidated.store(true, std::memory_order_release);
            return packets;
        }

        ComPtr<IMFSample> encoded;
        if (mft_provides_output_samples) {
            encoded.Attach(output.pSample);
        } else if (output.pSample == caller_sample.Get()) {
            encoded = caller_sample;
        } else {
            encoded.Attach(output.pSample);
        }
        if (!encoded) return packets;

        EncodedPacket packet;
        packet.codec = codec;
        if (FAILED(encoded->GetSampleTime(&packet.pts_100ns))) packet.pts_100ns = fallback_pts;
        if (FAILED(encoded->GetSampleDuration(&packet.duration_100ns))) packet.duration_100ns = fallback_duration;
        packet.dts_100ns = packet.pts_100ns;
        UINT32 clean = FALSE;
        packet.idr = SUCCEEDED(encoded->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean != FALSE;
        if (!copy_sample_bytes(encoded.Get(), packet.bytes)) {
            last_output_error = E_FAIL;
            return packets;
        }
        if (packet.bytes.empty()) return packets;

        if (!packet.idr && has_annexb_idr(packet.bytes, codec)) packet.idr = true;
        if (packet.idr) {
            auto hdrs = extract_annexb_headers(packet.bytes, codec);
            if (!hdrs.empty()) {
                std::lock_guard lock(type_mutex);
                cached_headers = std::move(hdrs);
            }
        }
        packets.push_back(std::move(packet));
        ++output_samples;
        return packets;
    }

    std::vector<EncodedPacket> collect_sync_output(std::int64_t fallback_pts,
                                                   std::int64_t fallback_duration) {
        std::vector<EncodedPacket> packets;
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            auto one = process_one_output(fallback_pts, fallback_duration);
            if (one.empty()) {
                if (last_output_error != S_OK || attempt > 0) break;
                // Retry once after stream change.
                continue;
            }
            packets.insert(packets.end(), std::make_move_iterator(one.begin()), std::make_move_iterator(one.end()));
        }
        return packets;
    }

    std::vector<EncodedPacket> pump_async_events() {
        std::vector<EncodedPacket> packets;
        if (!asynchronous || !event_callback) return packets;
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            if (!draining && input_credits != 0 && !pending_inputs.empty()) {
                auto item = std::move(pending_inputs.front());
                pending_inputs.pop_front();
                --input_credits;
                submit_sample(item);
                continue;
            }
            TransformEventCallback::EventItem ev{};
            if (!event_callback->pop(ev)) break;
            if (FAILED(ev.status)) {
                last_output_error = ev.status;
                if (is_device_lost_hr(ev.status)) device_invalidated.store(true, std::memory_order_release);
            }
            if (ev.type == METransformNeedInput) {
                ++input_credits;
                ++need_input_events;
            } else if (ev.type == METransformHaveOutput) {
                ++have_output_events;
                // Async MFT contract: call ProcessOutput ONCE per METransformHaveOutput event.
                auto one = process_one_output(0, 0);
                packets.insert(packets.end(), std::make_move_iterator(one.begin()), std::make_move_iterator(one.end()));
            } else if (ev.type == METransformDrainComplete) {
                drain_complete = true;
            } else if (ev.type == MEError) {
                last_output_error = FAILED(ev.status) ? ev.status : E_FAIL;
                if (is_device_lost_hr(last_output_error)) device_invalidated.store(true, std::memory_order_release);
            }
        }
        return packets;
    }

    void reset_all() {
        if (event_callback) {
            event_callback->stop();
            event_callback.Reset();
        }
        pending_inputs.clear();
        event_generator.Reset();
        codec_api.Reset();
        if (transform) {
            if (started) {
                transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
                started = false;
            }
            ComPtr<IMFShutdown> shutdown_iface;
            if (SUCCEEDED(transform.As(&shutdown_iface))) {
                shutdown_iface->Shutdown();
            }
            transform.Reset();
        }
        d3d_device.Reset();
        input_credits = 0;
        drain_complete = false;
        draining = false;
    }
};

VideoBackend::VideoBackend() : impl_(std::make_unique<Impl>()) {}
VideoBackend::~VideoBackend() { shutdown(); }

bool VideoBackend::initialize(const Config& config, std::uint32_t width, std::uint32_t height,
                              void* dxgi_device_manager, std::string& diagnostic) {
    shutdown();
    impl_->codec = config.codec;
    impl_->fps = config.target_fps;
    impl_->device_invalidated.store(false, std::memory_order_release);
    impl_->last_input_error = S_OK;
    impl_->last_output_error = S_OK;
    impl_->queued_frame_index = 0;
    impl_->gop_frames = std::max<std::uint32_t>(1, config.target_fps * config.gop_seconds);

    const GUID out_subtype = codec_to_mf_subtype(config.codec);
    ComPtr<IMFMediaType> input_type = make_video_type(MFVideoFormat_NV12, width, height, config.target_fps);
    if (!input_type) {
        diagnostic = "failed to create the NV12 encoder input media type";
        return false;
    }
    ComPtr<IMFMediaType> requested_output = make_video_type(out_subtype, width, height, config.target_fps);
    if (!requested_output) {
        diagnostic = std::string("failed to create the ") + codec_name(config.codec) + " output media type";
        return false;
    }
    const std::uint64_t bitrate = std::clamp<std::uint64_t>(
        static_cast<std::uint64_t>(width) * height * config.target_fps / 8,
        500'000ULL, 80'000'000ULL);
    requested_output->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate));

    IMFActivate** activations = nullptr;
    UINT32 activation_count = 0;
    MFT_REGISTER_TYPE_INFO input_info{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO output_info{MFMediaType_Video, out_subtype};
    const HRESULT enum_hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &input_info, &output_info, &activations, &activation_count);
    if (FAILED(enum_hr) || activation_count == 0) {
        CoTaskMemFree(activations);
        diagnostic = std::string("no Intel hardware ") + codec_name(config.codec) +
                     " encoder MFT accepting NV12 is available on this system";
        return false;
    }

    HRESULT last_error = MF_E_TOPO_CODEC_NOT_FOUND;
    std::string last_stage = "find Intel hardware encoder";
    std::wstring chosen_name;

    for (UINT32 index = 0; index < activation_count; ++index) {
        WCHAR* friendly_name = nullptr;
        UINT32 name_length = 0;
        std::wstring name;
        if (SUCCEEDED(activations[index]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly_name, &name_length))) {
            name.assign(friendly_name, name_length);
            CoTaskMemFree(friendly_name);
        }
        if (!matches_intel_name(name)) {
            continue;
        }
        ComPtr<IMFTransform> candidate;
        HRESULT hr = activations[index]->ActivateObject(IID_PPV_ARGS(&candidate));
        if (FAILED(hr)) { last_error = hr; last_stage = "activate MFT"; continue; }

        ComPtr<IMFAttributes> transform_attributes;
        hr = candidate->GetAttributes(&transform_attributes);
        UINT32 async_value = FALSE;
        if (SUCCEEDED(hr)) transform_attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async_value);
        const bool asynchronous = async_value != FALSE;
        if (SUCCEEDED(hr) && asynchronous) {
            hr = transform_attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        }
        if (FAILED(hr)) { last_error = hr; last_stage = "unlock async MFT"; continue; }

        DWORD input_stream_count = 0;
        DWORD output_stream_count = 0;
        hr = candidate->GetStreamCount(&input_stream_count, &output_stream_count);
        if (FAILED(hr)) { last_error = hr; last_stage = "query MFT stream count"; continue; }
        std::vector<DWORD> input_ids(input_stream_count, 0);
        std::vector<DWORD> output_ids(output_stream_count, 0);
        hr = candidate->GetStreamIDs(input_stream_count, input_ids.data(),
                                     output_stream_count, output_ids.data());
        if (FAILED(hr) && hr != E_NOTIMPL) { last_error = hr; last_stage = "query MFT stream IDs"; continue; }
        const DWORD input_stream_id = (SUCCEEDED(hr) && !input_ids.empty()) ? input_ids[0] : 0;
        const DWORD output_stream_id = (SUCCEEDED(hr) && !output_ids.empty()) ? output_ids[0] : 0;

        if (dxgi_device_manager) {
            auto* device_manager = static_cast<IMFDXGIDeviceManager*>(dxgi_device_manager);
            hr = candidate->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                reinterpret_cast<ULONG_PTR>(static_cast<IUnknown*>(device_manager)));
            if (FAILED(hr) && hr != E_NOTIMPL) {
                last_error = hr;
                last_stage = "set DXGI device manager";
                continue;
            }
            HANDLE device_handle = INVALID_HANDLE_VALUE;
            if (SUCCEEDED(device_manager->OpenDeviceHandle(&device_handle))) {
                if (SUCCEEDED(device_manager->LockDevice(device_handle, IID_PPV_ARGS(&impl_->d3d_device), TRUE))) {
                    device_manager->UnlockDevice(device_handle, FALSE);
                }
                device_manager->CloseDeviceHandle(device_handle);
            }
        }

        hr = candidate->SetOutputType(output_stream_id, requested_output.Get(), 0);
        if (FAILED(hr)) {
            hr = MF_E_TOPO_CODEC_NOT_FOUND;
            for (DWORD type_index = 0;; ++type_index) {
                ComPtr<IMFMediaType> available;
                const HRESULT av_hr = candidate->GetOutputAvailableType(output_stream_id, type_index, &available);
                if (av_hr == MF_E_NO_MORE_TYPES) break;
                if (FAILED(av_hr)) continue;
                GUID subtype{};
                if (FAILED(available->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != out_subtype) continue;
                MFSetAttributeSize(available.Get(), MF_MT_FRAME_SIZE, width, height);
                MFSetAttributeRatio(available.Get(), MF_MT_FRAME_RATE, config.target_fps, 1);
                available->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate));
                available->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                hr = candidate->SetOutputType(output_stream_id, available.Get(), 0);
                if (SUCCEEDED(hr)) { requested_output = available; break; }
            }
        }
        if (FAILED(hr)) { last_error = hr; last_stage = "set output media type"; continue; }

        hr = candidate->SetInputType(input_stream_id, input_type.Get(), 0);
        if (FAILED(hr)) { last_error = hr; last_stage = "set NV12 input media type"; continue; }

        ComPtr<ICodecAPI> codec_api;
        if (SUCCEEDED(candidate.As(&codec_api))) {
            VARIANT value;
            VariantInit(&value);
            value.vt = VT_UI4;
            // Both CQP and CRF map cleanly to quality-based rate control on MF; set QP value if supported.
            value.ulVal = eAVEncCommonRateControlMode_Quality;
            codec_api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &value);
            value.ulVal = 100U - (std::min<std::uint32_t>(config.quality, 51U) * 100U / 51U);
            codec_api->SetValue(&CODECAPI_AVEncCommonQuality, &value);
            if (config.rate_mode == RateMode::cqp) {
                VARIANT qp_val;
                VariantInit(&qp_val);
                qp_val.vt = VT_UI8;
                const std::uint64_t q = config.quality;
                qp_val.ullVal = q | (q << 16) | (q << 32); // I/P/B QP
                codec_api->SetValue(&CODECAPI_AVEncVideoEncodeQP, &qp_val);
                VariantClear(&qp_val);
            }
            value.ulVal = 0;
            codec_api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &value);
            value.ulVal = impl_->gop_frames;
            codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &value);
            value.vt = VT_BOOL;
            value.boolVal = VARIANT_TRUE;
            codec_api->SetValue(&CODECAPI_AVEncCommonLowLatency, &value);
            VariantClear(&value);
            impl_->codec_api = codec_api;
        }

        ComPtr<IMFMediaType> current_output;
        hr = candidate->GetOutputCurrentType(output_stream_id, &current_output);
        if (FAILED(hr)) { last_error = hr; last_stage = "get current output type"; continue; }

        if (asynchronous) {
            hr = candidate.As(&impl_->event_generator);
            if (FAILED(hr)) { last_error = hr; last_stage = "query IMFMediaEventGenerator"; continue; }
        }

        {
            std::lock_guard lock(impl_->type_mutex);
            impl_->output_type = clone_media_type(current_output.Get());
            impl_->cached_headers.clear();
        }
        impl_->transform = candidate;
        impl_->input_stream_id = input_stream_id;
        impl_->output_stream_id = output_stream_id;
        impl_->input_stream_count = input_stream_count;
        impl_->output_stream_count = output_stream_count;
        impl_->asynchronous = asynchronous;
        impl_->update_output_stream_info();
        chosen_name = name;
        break;
    }

    for (UINT32 index = 0; index < activation_count; ++index) activations[index]->Release();
    CoTaskMemFree(activations);

    if (!impl_->transform) {
        diagnostic = std::string("Intel hardware ") + codec_name(config.codec) +
                     " encoder failed to " + last_stage + ": " + format_hr(last_error);
        return false;
    }

    impl_->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (impl_->asynchronous) {
        impl_->event_callback.Attach(new TransformEventCallback());
        const HRESULT cb_hr = impl_->event_callback->begin(impl_->event_generator.Get());
        if (FAILED(cb_hr)) {
            diagnostic = "could not start asynchronous encoder event delivery: " + format_hr(cb_hr);
            impl_->reset_all();
            return false;
        }
    }
    impl_->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    impl_->started = true;

    std::string utf8_name;
    if (!chosen_name.empty()) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, chosen_name.data(), static_cast<int>(chosen_name.size()),
                                            nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            utf8_name.resize(static_cast<std::size_t>(len));
            WideCharToMultiByte(CP_UTF8, 0, chosen_name.data(), static_cast<int>(chosen_name.size()),
                                utf8_name.data(), len, nullptr, nullptr);
        }
    }
    diagnostic = "using hardware encoder: " + (utf8_name.empty() ? std::string(codec_name(config.codec)) : utf8_name) +
                 " (async=" + (impl_->asynchronous ? "yes" : "no") +
                 ", mft_alloc=" + (impl_->mft_provides_output_samples ? "yes" : "no") +
                 ", " + std::to_string(width) + "x" + std::to_string(height) + ")";
    return true;
}

std::vector<EncodedPacket> VideoBackend::encode(void* nv12_texture,
                                                std::int64_t pts_100ns,
                                                std::int64_t duration_100ns,
                                                bool force_keyframe) {
    std::vector<EncodedPacket> packets;
    if (!impl_->transform || !nv12_texture) return packets;

    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateSample(&sample)) ||
        FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),
                                         static_cast<ID3D11Texture2D*>(nv12_texture),
                                         0, FALSE, &buffer))) {
        return packets;
    }
    ComPtr<IMF2DBuffer> buf2d;
    DWORD contig_len = 0;
    if (SUCCEEDED(buffer.As(&buf2d)) && SUCCEEDED(buf2d->GetContiguousLength(&contig_len))) {
        buffer->SetCurrentLength(contig_len);
    }
    if (FAILED(sample->AddBuffer(buffer.Get())) ||
        FAILED(sample->SetSampleTime(pts_100ns)) ||
        FAILED(sample->SetSampleDuration(duration_100ns))) {
        return packets;
    }

    Impl::QueuedInput item{std::move(sample), impl_->queued_frame_index++, force_keyframe};

    if (impl_->asynchronous) {
        // First drain any ready events/credits without blocking.
        packets = impl_->pump_async_events();
        // Wait briefly (up to ~1 frame budget) if the encoder has not yet freed an input slot.
        // This prevents overwriting textures in the NV12 pool and lets Intel QSV run at full cadence.
        const auto budget = std::chrono::milliseconds(std::clamp<std::uint32_t>(1000 / std::max(1u, impl_->fps), 8, 50));
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (impl_->pending_inputs.size() >= 1 && impl_->input_credits == 0 &&
               std::chrono::steady_clock::now() < deadline &&
               !impl_->device_invalidated.load(std::memory_order_relaxed)) {
            impl_->event_callback->wait_for_event(deadline);
            auto more = impl_->pump_async_events();
            packets.insert(packets.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
        }
        if (impl_->pending_inputs.size() >= kMaxPendingInputs) {
            impl_->pending_inputs.pop_front();
            ++impl_->encode_drops;
        }
        impl_->pending_inputs.push_back(std::move(item));
        ++impl_->inputs_queued;
        auto more = impl_->pump_async_events();
        packets.insert(packets.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
        // Give the hardware encoder a brief opportunity to finish this frame & emit output immediately.
        const auto out_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
        while (!impl_->pending_inputs.empty() && std::chrono::steady_clock::now() < out_deadline &&
               !impl_->device_invalidated.load(std::memory_order_relaxed)) {
            impl_->event_callback->wait_for_event(out_deadline);
            auto out = impl_->pump_async_events();
            packets.insert(packets.end(), std::make_move_iterator(out.begin()), std::make_move_iterator(out.end()));
        }
        return packets;
    }

    if (!impl_->submit_sample(item)) return packets;
    return impl_->collect_sync_output(pts_100ns, duration_100ns);
}

std::vector<EncodedPacket> VideoBackend::drain() {
    if (!impl_->transform || !impl_->started) return {};
    std::vector<EncodedPacket> packets;
    if (impl_->asynchronous) {
        // Wait briefly for already-queued inputs to submit before issuing drain.
        const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!impl_->pending_inputs.empty() && std::chrono::steady_clock::now() < flush_deadline) {
            auto out = impl_->pump_async_events();
            packets.insert(packets.end(), std::make_move_iterator(out.begin()), std::make_move_iterator(out.end()));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        impl_->draining = true;
        impl_->transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!impl_->drain_complete && std::chrono::steady_clock::now() < deadline) {
            auto out = impl_->pump_async_events();
            packets.insert(packets.end(), std::make_move_iterator(out.begin()), std::make_move_iterator(out.end()));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    } else {
        impl_->transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        packets = impl_->collect_sync_output(0, 0);
    }
    impl_->reset_all();
    return packets;
}

void VideoBackend::shutdown() {
    impl_->reset_all();
}

std::string VideoBackend::status() const {
    std::ostringstream stream;
    stream << "encoder_inputs_queued=" << impl_->inputs_queued
           << " encoder_inputs_submitted=" << impl_->inputs_submitted
           << " encoder_need_input_events=" << impl_->need_input_events
           << " encoder_have_output_events=" << impl_->have_output_events
           << " encoder_pending_inputs=" << impl_->pending_inputs.size()
           << " encoder_output_flags=0x" << std::hex << impl_->output_flags
           << " encoder_output_buffer_size=" << std::dec << impl_->output_buffer_size
           << " encoder_streams=" << impl_->input_stream_count << '/' << impl_->output_stream_count
           << " encoder_stream_ids=" << impl_->input_stream_id << '/' << impl_->output_stream_id
           << " encoder_output_calls=" << impl_->output_calls
           << " encoder_output_samples=" << impl_->output_samples
           << " encoder_drops=" << impl_->encode_drops;
    if (impl_->device_invalidated.load(std::memory_order_relaxed)) stream << " encoder_device_invalidated=1";
    if (FAILED(impl_->last_input_error)) stream << " encoder_last_input_error=" << format_hr(impl_->last_input_error);
    if (FAILED(impl_->last_output_error)) stream << " encoder_last_output_error=" << format_hr(impl_->last_output_error);
    return stream.str();
}

EncoderStats VideoBackend::stats() const {
    return {
        impl_->inputs_queued,
        impl_->inputs_submitted,
        impl_->need_input_events,
        impl_->have_output_events,
        impl_->output_calls,
        impl_->output_samples,
        impl_->encode_drops,
        impl_->pending_inputs.size(),
        impl_->device_invalidated.load(std::memory_order_relaxed)
    };
}

bool VideoBackend::device_invalidated() const {
    return impl_->device_invalidated.load(std::memory_order_acquire);
}

bool VideoBackend::export_mp4(const Config& config,
                              const std::vector<EncodedPacket>& packets,
                              const std::vector<std::int16_t>& audio_pcm16_stereo_48k,
                              std::string& diagnostic) {
    ComPtr<IMFMediaType> video_type;
    std::vector<std::uint8_t> headers;
    Codec codec = config.codec;
    {
        std::lock_guard lock(impl_->type_mutex);
        video_type = clone_media_type(impl_->output_type.Get());
        headers = impl_->cached_headers;
        codec = impl_->codec;
    }
    if (!video_type || packets.empty()) {
        diagnostic = "no encoded video samples are available";
        return false;
    }

    // Ensure the first video sample includes SPS/PPS (H.264) or VPS/SPS/PPS (HEVC).
    std::vector<std::uint8_t> first_headers = extract_annexb_headers(packets.front().bytes, codec);
    const std::vector<std::uint8_t>& active_headers = first_headers.empty() ? headers : first_headers;
    if (!active_headers.empty()) {
        UINT32 existing_len = 0;
        if (FAILED(video_type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &existing_len)) || existing_len == 0) {
            video_type->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, active_headers.data(),
                                static_cast<UINT32>(active_headers.size()));
        }
    }

    std::error_code error;
    std::filesystem::create_directories(config.output_dir, error);
    if (error) {
        diagnostic = "cannot create output directory: " + error.message();
        return false;
    }

    const auto temp_path = make_temp_part_path(config.output_dir);
    const auto final_path = make_unique_final_path(config.output_dir);

    ComPtr<IMFAttributes> sink_attrs;
    MFCreateAttributes(&sink_attrs, 2);
    if (sink_attrs) {
        sink_attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        sink_attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    }

    ComPtr<IMFSinkWriter> writer;
    HRESULT hr = MFCreateSinkWriterFromURL(temp_path.c_str(), nullptr, sink_attrs.Get(), &writer);
    if (FAILED(hr)) {
        diagnostic = "MFCreateSinkWriterFromURL failed: " + format_hr(hr);
        return false;
    }

    DWORD video_stream = 0;
    hr = writer->AddStream(video_type.Get(), &video_stream);
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(video_stream, video_type.Get(), nullptr);
    if (FAILED(hr)) {
        diagnostic = "could not configure MP4 video stream: " + format_hr(hr);
        std::filesystem::remove(temp_path, error);
        return false;
    }

    // Optional AAC stereo 48 kHz audio track.
    bool has_audio = false;
    DWORD audio_stream = 0;
    if (!audio_pcm16_stereo_48k.empty()) {
        ComPtr<IMFMediaType> aac_out;
        ComPtr<IMFMediaType> pcm_in;
        if (SUCCEEDED(MFCreateMediaType(&aac_out)) &&
            SUCCEEDED(MFCreateMediaType(&pcm_in))) {
            aac_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aac_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            aac_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aac_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            aac_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            aac_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000); // 128 kbps

            pcm_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            pcm_in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            pcm_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            pcm_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            pcm_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            pcm_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            pcm_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);

            const HRESULT add_a = writer->AddStream(aac_out.Get(), &audio_stream);
            const HRESULT set_a = SUCCEEDED(add_a)
                ? writer->SetInputMediaType(audio_stream, pcm_in.Get(), nullptr) : add_a;
            if (SUCCEEDED(add_a) && SUCCEEDED(set_a)) {
                has_audio = true;
            }
        }
    }

    hr = writer->BeginWriting();
    if (FAILED(hr)) {
        diagnostic = "IMFSinkWriter::BeginWriting failed: " + format_hr(hr);
        std::filesystem::remove(temp_path, error);
        return false;
    }

    const std::int64_t first_pts = packets.front().pts_100ns;
    std::int64_t last_rel_pts = -1;
    std::size_t written_video = 0;

    for (std::size_t idx = 0; idx < packets.size(); ++idx) {
        const auto& packet = packets[idx];
        if (packet.codec_config || packet.bytes.empty()) continue;

        const bool prepend_headers = (written_video == 0) && first_headers.empty() && !headers.empty();
        const std::size_t payload_size = packet.bytes.size() + (prepend_headers ? headers.size() : 0);

        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(static_cast<DWORD>(payload_size), &buffer);
        BYTE* destination = nullptr;
        DWORD capacity = 0;
        DWORD current = 0;
        if (SUCCEEDED(hr)) hr = buffer->Lock(&destination, &capacity, &current);
        if (SUCCEEDED(hr) && capacity >= payload_size) {
            std::size_t offset = 0;
            if (prepend_headers) {
                std::memcpy(destination, headers.data(), headers.size());
                offset += headers.size();
            }
            std::memcpy(destination + offset, packet.bytes.data(), packet.bytes.size());
            buffer->Unlock();
            hr = buffer->SetCurrentLength(static_cast<DWORD>(payload_size));
        } else if (SUCCEEDED(hr)) {
            buffer->Unlock();
            hr = E_OUTOFMEMORY;
        }
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());

        std::int64_t rel_pts = std::max<std::int64_t>(0, packet.pts_100ns - first_pts);
        if (rel_pts <= last_rel_pts) rel_pts = last_rel_pts + 1;
        last_rel_pts = rel_pts;

        std::int64_t dur = packet.duration_100ns > 0
            ? packet.duration_100ns
            : (10'000'000LL / std::max(1u, config.target_fps));
        // Derive frame duration from the next packet's PTS when available so real-time speed stays 1.00x.
        if (idx + 1 < packets.size()) {
            const std::int64_t next_rel = std::max<std::int64_t>(0, packets[idx + 1].pts_100ns - first_pts);
            if (next_rel > rel_pts) dur = next_rel - rel_pts;
        }
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(rel_pts);
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(dur);
        if (packet.idr && SUCCEEDED(hr)) sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
        if (SUCCEEDED(hr)) hr = writer->WriteSample(video_stream, sample.Get());
        if (FAILED(hr)) {
            writer->Finalize();
            writer.Reset();
            std::filesystem::remove(temp_path, error);
            diagnostic = "MP4 video sample write failed: " + format_hr(hr);
            return false;
        }
        ++written_video;
    }

    if (has_audio) {
        constexpr std::size_t kChunkFrames = 1024;
        const std::size_t total_frames = audio_pcm16_stereo_48k.size() / 2;
        std::size_t frame_pos = 0;
        while (frame_pos < total_frames) {
            const std::size_t frames = std::min(kChunkFrames, total_frames - frame_pos);
            const DWORD byte_count = static_cast<DWORD>(frames * 2 * sizeof(std::int16_t));
            ComPtr<IMFSample> sample;
            ComPtr<IMFMediaBuffer> buffer;
            hr = MFCreateSample(&sample);
            if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(byte_count, &buffer);
            BYTE* dst = nullptr;
            DWORD cap = 0, cur = 0;
            if (SUCCEEDED(hr)) hr = buffer->Lock(&dst, &cap, &cur);
            if (SUCCEEDED(hr) && cap >= byte_count) {
                std::memcpy(dst, audio_pcm16_stereo_48k.data() + frame_pos * 2, byte_count);
                buffer->Unlock();
                hr = buffer->SetCurrentLength(byte_count);
            } else if (SUCCEEDED(hr)) {
                buffer->Unlock();
                hr = E_OUTOFMEMORY;
            }
            const std::int64_t a_pts = (static_cast<std::int64_t>(frame_pos) * 10'000'000LL) / 48000LL;
            const std::int64_t a_dur = (static_cast<std::int64_t>(frames) * 10'000'000LL) / 48000LL;
            if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
            if (SUCCEEDED(hr)) hr = sample->SetSampleTime(a_pts);
            if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(a_dur);
            if (SUCCEEDED(hr)) hr = writer->WriteSample(audio_stream, sample.Get());
            if (FAILED(hr)) break;
            frame_pos += frames;
        }
    }

    hr = writer->Finalize();
    writer.Reset();
    if (FAILED(hr)) {
        std::filesystem::remove(temp_path, error);
        diagnostic = "MP4 finalization failed: " + format_hr(hr);
        return false;
    }
    if (!MoveFileExW(temp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        std::filesystem::remove(temp_path, error);
        diagnostic = "atomic replay rename failed (Win32 error " + std::to_string(err) + ")";
        return false;
    }
    diagnostic = "saved " + final_path.string() +
                 " (video_frames=" + std::to_string(written_video) +
                 ", audio=" + (has_audio ? "aac" : "none") + ")";
    return true;
}

} // namespace shadowintel
#else
namespace shadowintel {
struct VideoBackend::Impl {};
VideoBackend::VideoBackend() : impl_(std::make_unique<Impl>()) {}
VideoBackend::~VideoBackend() = default;
bool VideoBackend::initialize(const Config&, std::uint32_t, std::uint32_t, void*, std::string& diagnostic) {
    diagnostic = "hardware Media Foundation encoding requires Windows";
    return false;
}
std::vector<EncodedPacket> VideoBackend::encode(void*, std::int64_t, std::int64_t, bool) { return {}; }
std::vector<EncodedPacket> VideoBackend::drain() { return {}; }
void VideoBackend::shutdown() {}
std::string VideoBackend::status() const { return "encoder unavailable"; }
EncoderStats VideoBackend::stats() const { return {}; }
bool VideoBackend::device_invalidated() const { return false; }
bool VideoBackend::export_mp4(const Config&, const std::vector<EncodedPacket>&,
                              const std::vector<std::int16_t>&, std::string& diagnostic) {
    diagnostic = "Media Foundation MP4 export requires Windows";
    return false;
}
} // namespace shadowintel
#endif
