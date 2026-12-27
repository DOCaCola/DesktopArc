// SPDX-License-Identifier: MPL-2.0
#include "priority.hpp"
#include <dxgi1_6.h>
#include <mmsystem.h>
#include <system_error>
#include <winternl.h>
#include <wrl/client.h>

// From d3dkmthk.h of the Windows SDK. gdi32.dll exports the functions.
extern "C" {
struct KmtOpenAdapter {
    LUID luid;
    UINT adapter;
};
struct KmtQueryAdapter {
    UINT adapter;
    int type;
    void *data;
    UINT size;
};
struct KmtCloseAdapter {
    UINT adapter;
};
NTSTATUS WINAPI D3DKMTOpenAdapterFromLuid(KmtOpenAdapter *);
NTSTATUS WINAPI D3DKMTQueryAdapterInfo(const KmtQueryAdapter *);
NTSTATUS WINAPI D3DKMTCloseAdapter(const KmtCloseAdapter *);
NTSTATUS WINAPI D3DKMTSetProcessSchedulingPriorityClass(HANDLE process, int priority);
}

namespace arc::console {
namespace {
using Microsoft::WRL::ComPtr;
// KMTQAITYPE_WDDM_2_7_CAPS and its bit for enabled hardware scheduling
constexpr int wddm_2_7_caps = 70;
constexpr UINT hardware_scheduling = 1 << 1;
// The most that SetGPUThreadPriority takes
constexpr int gpu_thread_priority = 7;

void check(BOOL result, const char *operation) {
    if (!result)
        throw std::system_error(GetLastError(), std::system_category(), operation);
}
void check_result(HRESULT result, const char *operation) {
    if (FAILED(result))
        throw std::system_error(result, std::system_category(), operation);
}
bool schedules_in_hardware(LUID luid) {
    KmtOpenAdapter opened{luid, 0};
    if (!NT_SUCCESS(D3DKMTOpenAdapterFromLuid(&opened)))
        return false;
    UINT caps = 0;
    const KmtQueryAdapter query{opened.adapter, wddm_2_7_caps, &caps, sizeof(caps)};
    // Drivers before WDDM 2.7 refuse the question and have no such scheduling.
    const bool known = NT_SUCCESS(D3DKMTQueryAdapterInfo(&query));
    const KmtCloseAdapter close{opened.adapter};
    D3DKMTCloseAdapter(&close);
    return known && caps & hardware_scheduling;
}
} // namespace

void raise_process() {
    check(SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS), "raise the priority of the process");
}
void keep_timer_resolution() {
    PROCESS_POWER_THROTTLING_STATE state{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                         PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    check(SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)),
          "keep the timer resolution");
}
GpuClass choose_gpu_class() {
    ComPtr<IDXGIFactory1> factory;
    check_result(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "list the GPUs");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT n = 0; SUCCEEDED(factory->EnumAdapters1(n, &adapter)); ++n) {
        DXGI_ADAPTER_DESC1 about;
        check_result(adapter->GetDesc1(&about), "describe a GPU");
        if (schedules_in_hardware(about.AdapterLuid))
            return GpuClass::High;
    }
    return GpuClass::Realtime;
}
void raise_gpu_process(GpuClass priority) {
    auto status = D3DKMTSetProcessSchedulingPriorityClass(GetCurrentProcess(), int(priority));
    if (!NT_SUCCESS(status))
        throw std::system_error(int(RtlNtStatusToDosError(status)), std::system_category(),
                                "raise the GPU priority of the process");
}
void raise_thread(int priority) {
    check(SetThreadPriority(GetCurrentThread(), priority), "raise the priority of a thread");
}
void raise_gpu_thread(ID3D11Device &device) {
    ComPtr<IDXGIDevice> gpu;
    check_result(device.QueryInterface(IID_PPV_ARGS(&gpu)), "find the GPU of a device");
    check_result(gpu->SetGPUThreadPriority(gpu_thread_priority), "raise the GPU priority of a thread");
}
TimerResolution::TimerResolution() {
    if (timeBeginPeriod(1) != TIMERR_NOERROR)
        throw std::runtime_error("the timer resolution of 1 ms is unavailable");
}
TimerResolution::~TimerResolution() {
    timeEndPeriod(1);
}
} // namespace arc::console
