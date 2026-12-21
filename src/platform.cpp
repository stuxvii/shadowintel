#include "shadowintel/platform.hpp"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <wrl/client.h>

#include <sstream>

using Microsoft::WRL::ComPtr;

namespace shadowintel {
namespace {
HANDLE g_instance_mutex = nullptr;

struct MfGuard {
    bool started{false};
    ~MfGuard() { if (started) MFShutdown(); }
};
}

PlatformResult initialize_platform() {
    DWORD session_id = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id))
        return {false, "ProcessIdToSessionId failed"};
    const std::wstring mutex_name = L"Global\\shadowintel_" + std::to_wstring(session_id);
    g_instance_mutex = CreateMutexW(nullptr, TRUE, mutex_name.c_str());
    if (!g_instance_mutex) return {false, "CreateMutexW failed: " + std::to_string(GetLastError())};
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_instance_mutex);
        g_instance_mutex = nullptr;
        return {false, "another shadowintel instance is already running"};
    }

    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return {false, "CreateDXGIFactory2 failed: " + std::to_string(static_cast<unsigned long>(hr))};

    ComPtr<IDXGIAdapter1> intel_adapter;
    bool intel_has_output = false;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> candidate;
        hr = factory->EnumAdapters1(index, &candidate);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) continue;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(candidate->GetDesc1(&desc)) || desc.VendorId != 0x8086 || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        bool has_output = false;
        for (UINT output_index = 0;; ++output_index) {
            ComPtr<IDXGIOutput> output;
            const HRESULT output_hr = candidate->EnumOutputs(output_index, &output);
            if (output_hr == DXGI_ERROR_NOT_FOUND) break;
            if (SUCCEEDED(output_hr)) has_output = true;
        }
        if (!intel_adapter || has_output) {
            intel_adapter = candidate;
            intel_has_output = has_output;
        }
        if (has_output) break;
    }
    if (!intel_adapter) return {false, "no Intel (0x8086) DXGI adapter found"};

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL feature_level{};
    constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    hr = D3D11CreateDevice(intel_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
                           D3D11_SDK_VERSION, &device, &feature_level, &context);
    if (hr == E_INVALIDARG) {
        hr = D3D11CreateDevice(intel_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels + 1, 1,
                               D3D11_SDK_VERSION, &device, &feature_level, &context);
    }
    if (FAILED(hr)) return {false, "Intel D3D11 device creation failed: " + std::to_string(static_cast<unsigned long>(hr))};
    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&multithread)))) multithread->SetMultithreadProtected(TRUE);

    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return {false, "Media Foundation startup failed: " + std::to_string(static_cast<unsigned long>(hr))};
    MfGuard mf_guard;
    mf_guard.started = true;

    UINT reset_token = 0;
    ComPtr<IMFDXGIDeviceManager> manager;
    hr = MFCreateDXGIDeviceManager(&reset_token, &manager);
    if (FAILED(hr)) return {false, "MFCreateDXGIDeviceManager failed: " + std::to_string(static_cast<unsigned long>(hr))};
    hr = manager->ResetDevice(device.Get(), reset_token);
    if (FAILED(hr)) return {false, "IMFDXGIDeviceManager::ResetDevice failed: " + std::to_string(static_cast<unsigned long>(hr))};

    std::ostringstream message;
    message << "Intel DXGI/D3D11 and Media Foundation device manager initialized; "
            << (intel_has_output ? "Intel adapter drives a display" : "Intel adapter has no attached output")
            << ". Capture, encoder session, and muxer are not implemented yet.";
    return {true, message.str()};
}

void release_platform() noexcept {
    if (g_instance_mutex) {
        ReleaseMutex(g_instance_mutex);
        CloseHandle(g_instance_mutex);
        g_instance_mutex = nullptr;
    }
}

} // namespace shadowintel
#else
namespace shadowintel {
PlatformResult initialize_platform() { return {false, "shadowintel requires Windows 10 or later"}; }
void release_platform() noexcept {}
} // namespace shadowintel
#endif
