// SPDX-License-Identifier: MPL-2.0

//! CPU and GPU scheduling priority of the agent, design document 04.
//!
//! A game or a renderer that saturates the CPU or the GPU would otherwise
//! delay capture, encoding, and input injection, which the client sees as
//! stalled frames and lagging keys.

use std::ffi::c_void;

use windows::Wdk::Graphics::Direct3D::{
    D3DKMT_CLOSEADAPTER, D3DKMT_OPENADAPTERFROMLUID, D3DKMT_QUERYADAPTERINFO, D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH,
    D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME, D3DKMT_WDDM_2_7_CAPS, D3DKMTCloseAdapter, D3DKMTOpenAdapterFromLuid,
    D3DKMTQueryAdapterInfo, D3DKMTSetProcessSchedulingPriorityClass, KMTQAITYPE_WDDM_2_7_CAPS,
};
use windows::Win32::Foundation::LUID;
use windows::Win32::Graphics::Direct3D11::ID3D11Device;
use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIDevice, IDXGIFactory1};
use windows::Win32::Media::{timeBeginPeriod, timeEndPeriod};
use windows::Win32::System::Threading::{
    ABOVE_NORMAL_PRIORITY_CLASS, GetCurrentProcess, GetCurrentThread, PROCESS_POWER_THROTTLING_CURRENT_VERSION,
    PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, PROCESS_POWER_THROTTLING_STATE, ProcessPowerThrottling,
    SetPriorityClass, SetProcessInformation, SetThreadPriority, THREAD_PRIORITY,
};
use windows::core::Interface;

/// `HwSchEnabled` in `D3DKMT_WDDM_2_7_CAPS`, set while hardware-accelerated
/// GPU scheduling is on for the adapter.
const HARDWARE_SCHEDULING_ENABLED: u32 = 1 << 1;

/// The highest GPU thread priority, which needs the privilege to raise
/// scheduling priority that the agent's SYSTEM token holds.
const GPU_THREAD_PRIORITY: i32 = 7;

/// Raises the agent process above normal on the CPU and to a high GPU
/// scheduling class, and keeps Windows honoring its timer resolution while
/// its window stays hidden.
pub fn raise_process() {
    let process = unsafe { GetCurrentProcess() };
    if let Err(error) = unsafe { SetPriorityClass(process, ABOVE_NORMAL_PRIORITY_CLASS) } {
        tracing::warn!(%error, "raising the CPU priority class failed");
    }

    let throttling = PROCESS_POWER_THROTTLING_STATE {
        Version: PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        ControlMask: PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
        StateMask: 0,
    };
    let throttling_set = unsafe {
        SetProcessInformation(
            process,
            ProcessPowerThrottling,
            &throttling as *const PROCESS_POWER_THROTTLING_STATE as *const c_void,
            size_of::<PROCESS_POWER_THROTTLING_STATE>() as u32,
        )
    };
    if let Err(error) = throttling_set {
        tracing::warn!(%error, "keeping the timer resolution while hidden failed");
    }

    // The realtime class lets the agent's GPU work preempt everything else.
    // With hardware-accelerated GPU scheduling, the realtime class has frozen
    // the desktop with some drivers, so the agent uses the high class there.
    let hardware_scheduling = match hardware_scheduling_enabled() {
        Ok(enabled) => enabled,
        Err(error) => {
            tracing::warn!(%error, "listing GPUs for the GPU scheduling class failed");
            return;
        }
    };
    let gpu_class =
        if hardware_scheduling { D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH } else { D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME };
    match unsafe { D3DKMTSetProcessSchedulingPriorityClass(process, gpu_class) }.ok() {
        Ok(()) => tracing::info!(hardware_scheduling, gpu_class = gpu_class.0, "agent priority raised"),
        Err(error) => tracing::warn!(%error, gpu_class = gpu_class.0, "raising the GPU scheduling class failed"),
    }
}

/// Sets the calling thread's priority within the agent's priority class.
pub fn raise_thread(priority: THREAD_PRIORITY) {
    if let Err(error) = unsafe { SetThreadPriority(GetCurrentThread(), priority) } {
        let thread = std::thread::current().name().unwrap_or("unnamed").to_owned();
        tracing::warn!(%error, thread, "raising the thread priority failed");
    }
}

/// Gives the GPU work of a capture device the highest thread priority.
pub fn raise_gpu_thread(device: &ID3D11Device) {
    let raised =
        device.cast::<IDXGIDevice>().and_then(|device| unsafe { device.SetGPUThreadPriority(GPU_THREAD_PRIORITY) });
    if let Err(error) = raised {
        tracing::warn!(%error, "raising the GPU thread priority failed");
    }
}

/// Requests 1 ms timer resolution while it lives, so timed waits for frames
/// under a frame rate limit end on time.
pub struct TimerResolution;

impl TimerResolution {
    pub fn one_millisecond() -> TimerResolution {
        unsafe { timeBeginPeriod(1) };
        TimerResolution
    }
}

impl Drop for TimerResolution {
    fn drop(&mut self) {
        unsafe { timeEndPeriod(1) };
    }
}

/// Whether any GPU runs with hardware-accelerated GPU scheduling.
fn hardware_scheduling_enabled() -> windows::core::Result<bool> {
    let factory: IDXGIFactory1 = unsafe { CreateDXGIFactory1()? };
    let mut index = 0;
    while let Ok(adapter) = unsafe { factory.EnumAdapters1(index) } {
        if schedules_in_hardware(unsafe { adapter.GetDesc1()? }.AdapterLuid) {
            return Ok(true);
        }
        index += 1;
    }
    Ok(false)
}

/// Adapters older than WDDM 2.7 reject the capability query and have no
/// hardware scheduling.
fn schedules_in_hardware(luid: LUID) -> bool {
    let mut open = D3DKMT_OPENADAPTERFROMLUID { AdapterLuid: luid, hAdapter: 0 };
    if unsafe { D3DKMTOpenAdapterFromLuid(&mut open) }.is_err() {
        return false;
    }
    let mut caps = D3DKMT_WDDM_2_7_CAPS::default();
    let mut query = D3DKMT_QUERYADAPTERINFO {
        hAdapter: open.hAdapter,
        Type: KMTQAITYPE_WDDM_2_7_CAPS,
        pPrivateDriverData: &mut caps as *mut D3DKMT_WDDM_2_7_CAPS as *mut c_void,
        PrivateDriverDataSize: size_of::<D3DKMT_WDDM_2_7_CAPS>() as u32,
    };
    let queried = unsafe { D3DKMTQueryAdapterInfo(&mut query) }.is_ok();
    let _ = unsafe { D3DKMTCloseAdapter(&D3DKMT_CLOSEADAPTER { hAdapter: open.hAdapter }) };
    queried && unsafe { caps.Anonymous.Value } & HARDWARE_SCHEDULING_ENABLED != 0
}
