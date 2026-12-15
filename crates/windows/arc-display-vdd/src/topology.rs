// SPDX-License-Identifier: MPL-2.0

//! Display topology through the display configuration calls. These act on
//! the caller's session, so only the agent calls them.

use std::path::Path;
use std::time::{Duration, Instant};

use data_encoding::BASE64;
use serde::{Deserialize, Serialize};
use windows::Win32::Devices::Display::{
    DISPLAYCONFIG_ADAPTER_NAME, DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
    DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, DISPLAYCONFIG_DEVICE_INFO_HEADER, DISPLAYCONFIG_DEVICE_INFO_TYPE,
    DISPLAYCONFIG_MODE_INFO, DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE, DISPLAYCONFIG_PATH_INFO, DISPLAYCONFIG_RATIONAL,
    DISPLAYCONFIG_SOURCE_DEVICE_NAME, DISPLAYCONFIG_TARGET_DEVICE_NAME, DISPLAYCONFIG_TOPOLOGY_ID,
    DisplayConfigGetDeviceInfo, DisplayConfigSetDeviceInfo, GetDisplayConfigBufferSizes, QDC_ALL_PATHS,
    QDC_DATABASE_CURRENT, QDC_ONLY_ACTIVE_PATHS, QDC_VIRTUAL_MODE_AWARE, QUERY_DISPLAY_CONFIG_FLAGS,
    QueryDisplayConfig, SDC_ALLOW_CHANGES, SDC_APPLY, SDC_SAVE_TO_DATABASE, SDC_USE_DATABASE_CURRENT,
    SDC_USE_SUPPLIED_DISPLAY_CONFIG, SDC_VIRTUAL_MODE_AWARE, SET_DISPLAY_CONFIG_FLAGS, SetDisplayConfig,
};
use windows::Win32::Foundation::{LUID, POINTL, WIN32_ERROR};
use windows::Win32::Graphics::Gdi::{
    DISPLAYCONFIG_PATH_ACTIVE, DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID,
    DISPLAYCONFIG_PATH_SOURCE_MODE_IDX_INVALID, DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID,
};
use windows::Win32::System::Registry::{HKEY_LOCAL_MACHINE, RRF_RT_REG_DWORD, RegGetValueW};
use windows::core::HSTRING;

use crate::{DisplayError, Monitor};

/// Windows scale factors in the order of the display configuration's relative scale steps.
const SCALE_STEPS: [u32; 12] = [100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500];

/// Undocumented request types for a source's scale factor. Design document 03
/// lists them as a risk that every Windows release has to be tested against.
const GET_DPI_SCALE: DISPLAYCONFIG_DEVICE_INFO_TYPE = DISPLAYCONFIG_DEVICE_INFO_TYPE(-3);
const SET_DPI_SCALE: DISPLAYCONFIG_DEVICE_INFO_TYPE = DISPLAYCONFIG_DEVICE_INFO_TYPE(-4);

#[repr(C)]
struct DpiScaleGet {
    header: DISPLAYCONFIG_DEVICE_INFO_HEADER,
    min_scale_rel: i32,
    cur_scale_rel: i32,
    max_scale_rel: i32,
}

#[repr(C)]
struct DpiScaleSet {
    header: DISPLAYCONFIG_DEVICE_INFO_HEADER,
    scale_rel: i32,
}

/// A virtual display the session asked for, in the layout of the client.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VirtualLayout {
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
    pub scale_percent: u32,
    pub x: i32,
    pub y: i32,
}

struct Configuration {
    paths: Vec<DISPLAYCONFIG_PATH_INFO>,
    modes: Vec<DISPLAYCONFIG_MODE_INFO>,
}

fn query(flags: QUERY_DISPLAY_CONFIG_FLAGS) -> Result<Configuration, DisplayError> {
    loop {
        let mut path_count = 0u32;
        let mut mode_count = 0u32;
        unsafe { GetDisplayConfigBufferSizes(flags, &mut path_count, &mut mode_count).ok()? };
        let mut paths = vec![DISPLAYCONFIG_PATH_INFO::default(); path_count as usize];
        let mut modes = vec![DISPLAYCONFIG_MODE_INFO::default(); mode_count as usize];
        // Windows reports the topology of the database configuration and
        // refuses the argument for the other queries.
        let mut topology = DISPLAYCONFIG_TOPOLOGY_ID::default();
        let topology = (flags == QDC_DATABASE_CURRENT).then_some(&mut topology as *mut DISPLAYCONFIG_TOPOLOGY_ID);
        let result = unsafe {
            QueryDisplayConfig(
                flags,
                &mut path_count,
                paths.as_mut_ptr(),
                &mut mode_count,
                modes.as_mut_ptr(),
                topology,
            )
        };
        // The topology can change between the two calls, which asks for a retry.
        if result == windows::Win32::Foundation::ERROR_INSUFFICIENT_BUFFER {
            continue;
        }
        result.ok()?;
        paths.truncate(path_count as usize);
        modes.truncate(mode_count as usize);
        return Ok(Configuration { paths, modes });
    }
}

fn set_config(
    paths: Option<&[DISPLAYCONFIG_PATH_INFO]>,
    modes: Option<&[DISPLAYCONFIG_MODE_INFO]>,
    flags: SET_DISPLAY_CONFIG_FLAGS,
) -> Result<(), DisplayError> {
    let result = unsafe { SetDisplayConfig(paths, modes, flags) };
    WIN32_ERROR(result as u32).ok()?;
    Ok(())
}

fn header(
    kind: DISPLAYCONFIG_DEVICE_INFO_TYPE,
    size: usize,
    adapter: LUID,
    id: u32,
) -> DISPLAYCONFIG_DEVICE_INFO_HEADER {
    DISPLAYCONFIG_DEVICE_INFO_HEADER { r#type: kind, size: size as u32, adapterId: adapter, id }
}

fn wide(text: &[u16]) -> String {
    let end = text.iter().position(|&unit| unit == 0).unwrap_or(text.len());
    String::from_utf16_lossy(&text[..end])
}

fn source_name(adapter: LUID, source: u32) -> Result<String, DisplayError> {
    let mut request = DISPLAYCONFIG_SOURCE_DEVICE_NAME {
        header: header(
            DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
            std::mem::size_of::<DISPLAYCONFIG_SOURCE_DEVICE_NAME>(),
            adapter,
            source,
        ),
        ..Default::default()
    };
    WIN32_ERROR(unsafe { DisplayConfigGetDeviceInfo(&mut request.header) } as u32).ok()?;
    Ok(wide(&request.viewGdiDeviceName))
}

fn target_name(adapter: LUID, target: u32) -> Result<String, DisplayError> {
    let mut request = DISPLAYCONFIG_TARGET_DEVICE_NAME {
        header: header(
            DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME,
            std::mem::size_of::<DISPLAYCONFIG_TARGET_DEVICE_NAME>(),
            adapter,
            target,
        ),
        ..Default::default()
    };
    WIN32_ERROR(unsafe { DisplayConfigGetDeviceInfo(&mut request.header) } as u32).ok()?;
    Ok(wide(&request.monitorFriendlyDeviceName))
}

fn adapter_path(adapter: LUID) -> Result<String, DisplayError> {
    let mut request = DISPLAYCONFIG_ADAPTER_NAME {
        header: header(
            DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME,
            std::mem::size_of::<DISPLAYCONFIG_ADAPTER_NAME>(),
            adapter,
            0,
        ),
        ..Default::default()
    };
    WIN32_ERROR(unsafe { DisplayConfigGetDeviceInfo(&mut request.header) } as u32).ok()?;
    Ok(wide(&request.adapterDevicePath).to_ascii_uppercase())
}

fn is_vdd_adapter(adapter: LUID, vdd_fragment: Option<&str>) -> bool {
    vdd_fragment.is_some_and(|fragment| adapter_path(adapter).is_ok_and(|path| path.contains(fragment)))
}

/// Returns the scale factor of a source in percent.
fn scale_percent(adapter: LUID, source: u32) -> Option<u32> {
    let mut request = DpiScaleGet {
        header: header(GET_DPI_SCALE, std::mem::size_of::<DpiScaleGet>(), adapter, source),
        min_scale_rel: 0,
        cur_scale_rel: 0,
        max_scale_rel: 0,
    };
    let result = unsafe { DisplayConfigGetDeviceInfo(&mut request.header) };
    if result != 0 {
        return None;
    }
    let recommended = request.min_scale_rel.unsigned_abs() as i32;
    let index = (recommended + request.cur_scale_rel).clamp(0, SCALE_STEPS.len() as i32 - 1);
    Some(SCALE_STEPS[index as usize])
}

/// Sets the scale factor of a source to the largest step at or below `percent`.
fn set_scale_percent(adapter: LUID, source: u32, percent: u32) -> Result<(), DisplayError> {
    let mut current = DpiScaleGet {
        header: header(GET_DPI_SCALE, std::mem::size_of::<DpiScaleGet>(), adapter, source),
        min_scale_rel: 0,
        cur_scale_rel: 0,
        max_scale_rel: 0,
    };
    WIN32_ERROR(unsafe { DisplayConfigGetDeviceInfo(&mut current.header) } as u32).ok()?;
    let recommended = current.min_scale_rel.unsigned_abs() as i32;
    let wanted = SCALE_STEPS.iter().rposition(|&step| step <= percent).unwrap_or(0) as i32;
    let scale_rel = (wanted - recommended).clamp(current.min_scale_rel, current.max_scale_rel);
    let request =
        DpiScaleSet { header: header(SET_DPI_SCALE, std::mem::size_of::<DpiScaleSet>(), adapter, source), scale_rel };
    WIN32_ERROR(unsafe { DisplayConfigSetDeviceInfo(&request.header) } as u32).ok()?;
    Ok(())
}

/// Active monitors. `vdd_fragment` is the VDD adapter's path fragment from
/// [`crate::device::VddDevice::adapter_path_fragment`], which marks its monitors as virtual.
/// Monitors that clone one desktop share its source and count once, under
/// the name of the first one, since they show the same picture.
pub fn monitors(vdd_fragment: Option<&str>) -> Result<Vec<Monitor>, DisplayError> {
    let configuration = query(QDC_ONLY_ACTIVE_PATHS)?;
    let mut monitors = Vec::new();
    let mut sources = Vec::new();
    for path in &configuration.paths {
        let source = &path.sourceInfo;
        let target = &path.targetInfo;
        let mode_index = unsafe { source.Anonymous.modeInfoIdx } as usize;
        let Some(mode) = configuration.modes.get(mode_index) else {
            continue;
        };
        if mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || sources.contains(&(source.adapterId, source.id)) {
            continue;
        }
        sources.push((source.adapterId, source.id));
        let source_mode = unsafe { mode.Anonymous.sourceMode };
        let refresh = target.refreshRate;
        let refresh_mhz = if refresh.Denominator == 0 {
            0
        } else {
            (refresh.Numerator as u64 * 1000 / refresh.Denominator as u64) as u32
        };
        monitors.push(Monitor {
            device_name: source_name(source.adapterId, source.id)?,
            friendly_name: target_name(target.adapterId, target.id).unwrap_or_default(),
            width: source_mode.width,
            height: source_mode.height,
            refresh_mhz,
            scale_percent: scale_percent(source.adapterId, source.id).unwrap_or(100),
            x: source_mode.position.x,
            y: source_mode.position.y,
            primary: source_mode.position.x == 0 && source_mode.position.y == 0,
            is_virtual: is_vdd_adapter(target.adapterId, vdd_fragment),
        });
    }
    Ok(monitors)
}

/// The topology saved before a session changed it, with the boot it belongs to.
#[derive(Debug, Serialize, Deserialize)]
struct RestoreFile {
    boot_id: u32,
    paths: String,
    modes: String,
}

fn as_bytes<T>(items: &[T]) -> &[u8] {
    unsafe { std::slice::from_raw_parts(items.as_ptr() as *const u8, std::mem::size_of_val(items)) }
}

fn from_bytes<T: Copy + Default>(bytes: &[u8]) -> Result<Vec<T>, DisplayError> {
    let size = std::mem::size_of::<T>();
    if bytes.len() % size != 0 {
        return Err(DisplayError::RestoreFile("array length".into()));
    }
    Ok(bytes.chunks_exact(size).map(|chunk| unsafe { std::ptr::read_unaligned(chunk.as_ptr() as *const T) }).collect())
}

/// The boot counter Windows keeps in the registry. Adapter LUIDs in a saved
/// configuration only hold within one boot.
fn boot_id() -> Result<u32, DisplayError> {
    let mut value = 0u32;
    let mut size = std::mem::size_of::<u32>() as u32;
    let result = unsafe {
        RegGetValueW(
            HKEY_LOCAL_MACHINE,
            &HSTRING::from(r"SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management\PrefetchParameters"),
            &HSTRING::from("BootId"),
            RRF_RT_REG_DWORD,
            None,
            Some(&mut value as *mut u32 as *mut _),
            Some(&mut size),
        )
    };
    result.ok()?;
    Ok(value)
}

/// Saves the topology to the restore file, design document 03. The display
/// database's configuration for the connected monitors leaves out modes that
/// an app set for a while, such as a game in exclusive full screen, which
/// the restore would otherwise make permanent.
pub fn save(path: &Path) -> Result<(), DisplayError> {
    let configuration = query(QDC_DATABASE_CURRENT)?;
    let file = RestoreFile {
        boot_id: boot_id()?,
        paths: BASE64.encode(as_bytes(&configuration.paths)),
        modes: BASE64.encode(as_bytes(&configuration.modes)),
    };
    if let Some(directory) = path.parent() {
        std::fs::create_dir_all(directory)?;
    }
    let temporary = path.with_extension("json.tmp");
    std::fs::write(
        &temporary,
        serde_json::to_vec(&file).map_err(|error| DisplayError::RestoreFile(error.to_string()))?,
    )?;
    std::fs::rename(&temporary, path)?;
    Ok(())
}

/// Restores the saved topology and deletes the restore file. A file from an
/// earlier boot holds stale adapter LUIDs, so Windows' own database
/// configuration for the connected monitors takes its place, and so it does
/// when the saved configuration no longer applies.
pub fn restore(path: &Path) -> Result<(), DisplayError> {
    let text = std::fs::read_to_string(path)?;
    let file: RestoreFile =
        serde_json::from_str(&text).map_err(|error| DisplayError::RestoreFile(error.to_string()))?;
    let same_boot = boot_id().is_ok_and(|current| current == file.boot_id);
    let applied = same_boot && {
        let decode =
            |text: &str| BASE64.decode(text.as_bytes()).map_err(|error| DisplayError::RestoreFile(error.to_string()));
        let paths: Vec<DISPLAYCONFIG_PATH_INFO> = from_bytes(&decode(&file.paths)?)?;
        let modes: Vec<DISPLAYCONFIG_MODE_INFO> = from_bytes(&decode(&file.modes)?)?;
        let flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE | SDC_ALLOW_CHANGES;
        match set_config(Some(&paths), Some(&modes), flags) {
            Ok(()) => true,
            Err(error) => {
                tracing::warn!(%error, "saved topology no longer applies, using the database configuration");
                false
            }
        }
    };
    if !applied {
        set_config(None, None, SDC_APPLY | SDC_USE_DATABASE_CURRENT)?;
    }
    std::fs::remove_file(path)?;
    Ok(())
}

/// Waits until VDD's adapter offers at least `count` targets after the
/// service enabled the device.
pub fn wait_for_virtual_targets(vdd_fragment: &str, count: usize, timeout: Duration) -> Result<(), DisplayError> {
    let deadline = Instant::now() + timeout;
    loop {
        let available = virtual_targets(&query(QDC_ALL_PATHS)?, vdd_fragment).len();
        if available >= count {
            return Ok(());
        }
        if Instant::now() >= deadline {
            return Err(DisplayError::MonitorsMissing(count - available));
        }
        std::thread::sleep(Duration::from_millis(200));
    }
}

/// Distinct VDD targets that a monitor is connected to.
fn virtual_targets(configuration: &Configuration, vdd_fragment: &str) -> Vec<(LUID, u32)> {
    let mut targets: Vec<(LUID, u32)> = Vec::new();
    for path in &configuration.paths {
        let target = &path.targetInfo;
        let key = (target.adapterId, target.id);
        if target.targetAvailable.as_bool()
            && !targets.contains(&key)
            && is_vdd_adapter(target.adapterId, Some(vdd_fragment))
        {
            targets.push(key);
        }
    }
    targets
}

/// Virtual displays only mode. Only VDD monitors stay active, the first one
/// becomes primary, and the physical monitors lose their signal. Each virtual
/// monitor gets its mode, position, and scale.
pub fn apply_virtual_only(vdd_fragment: &str, layouts: &[VirtualLayout]) -> Result<Vec<Monitor>, DisplayError> {
    let configuration = query(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE)?;
    let targets = virtual_targets(&configuration, vdd_fragment);
    if targets.len() < layouts.len() {
        return Err(DisplayError::MonitorsMissing(layouts.len() - targets.len()));
    }
    let mut chosen: Vec<DISPLAYCONFIG_PATH_INFO> = Vec::new();
    for (clone_group, &(adapter, target)) in targets.iter().take(layouts.len()).enumerate() {
        let source_taken = |path: &DISPLAYCONFIG_PATH_INFO| {
            chosen.iter().any(|other| {
                other.sourceInfo.adapterId == path.sourceInfo.adapterId && other.sourceInfo.id == path.sourceInfo.id
            })
        };
        let path = configuration
            .paths
            .iter()
            .find(|path| path.targetInfo.adapterId == adapter && path.targetInfo.id == target && !source_taken(path))
            .copied();
        let Some(mut path) = path else {
            return Err(DisplayError::MonitorsMissing(layouts.len() - chosen.len()));
        };
        path.flags |= DISPLAYCONFIG_PATH_ACTIVE;
        // In the virtual mode aware layout the source field holds the clone
        // group in its low 16 bits and the source mode index in its high 16
        // bits. The target field holds the desktop image index low and the
        // target mode index high. Each display gets its own clone group and
        // no modes, so Windows picks them.
        path.sourceInfo.Anonymous.modeInfoIdx = (DISPLAYCONFIG_PATH_SOURCE_MODE_IDX_INVALID << 16) | clone_group as u32;
        path.targetInfo.Anonymous.modeInfoIdx =
            (DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID << 16) | DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID;
        chosen.push(path);
    }
    // Supplying only the topology makes Windows take the modes from its
    // display database, and that fails with ERROR_GEN_FAILURE for a topology
    // the database never saw, which a virtual only topology is on first use.
    // The supplied paths with SDC_ALLOW_CHANGES work on first use too.
    set_config(
        Some(&chosen),
        None,
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_VIRTUAL_MODE_AWARE,
    )?;
    let targets: Vec<(LUID, u32)> = chosen.iter().map(|path| (path.targetInfo.adapterId, path.targetInfo.id)).collect();
    set_virtual_modes(vdd_fragment, &targets, layouts)
}

/// Changes the modes of the active virtual monitors, in the order of the
/// active VDD paths, while the adapter keeps running. Only the active paths
/// go to Windows, so the physical monitors stay dark.
pub fn resize_virtual(vdd_fragment: &str, layouts: &[VirtualLayout]) -> Result<Vec<Monitor>, DisplayError> {
    let active = query(QDC_ONLY_ACTIVE_PATHS)?;
    let targets: Vec<(LUID, u32)> = active
        .paths
        .iter()
        .filter(|path| is_vdd_adapter(path.targetInfo.adapterId, Some(vdd_fragment)))
        .map(|path| (path.targetInfo.adapterId, path.targetInfo.id))
        .take(layouts.len())
        .collect();
    if targets.len() < layouts.len() {
        return Err(DisplayError::MonitorsMissing(layouts.len() - targets.len()));
    }
    set_virtual_modes(vdd_fragment, &targets, layouts)
}

/// Gives the active virtual monitor on each target its layout. Sizes,
/// positions, and refresh rates go through the display configuration calls,
/// since the GDI mode calls would bring back the monitors that the GDI
/// settings still list as attached. Each source gets its size and position,
/// the one at the origin becomes primary, and Windows picks the target
/// timing for the size at the requested refresh rate from VDD's mode list.
fn set_virtual_modes(
    vdd_fragment: &str,
    targets: &[(LUID, u32)],
    layouts: &[VirtualLayout],
) -> Result<Vec<Monitor>, DisplayError> {
    let mut active = query(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE)?;
    let origin = layouts.first().map_or((0, 0), |first| (first.x, first.y));
    for (&(adapter, target), layout) in targets.iter().zip(layouts) {
        let Some(path) =
            active.paths.iter_mut().find(|path| path.targetInfo.adapterId == adapter && path.targetInfo.id == target)
        else {
            return Err(DisplayError::TopologyReverted(layouts.len()));
        };
        let source_mode = (unsafe { path.sourceInfo.Anonymous.modeInfoIdx } >> 16) as usize;
        let mode = unsafe { &mut active.modes[source_mode].Anonymous.sourceMode };
        mode.width = layout.width;
        mode.height = layout.height;
        mode.position = POINTL { x: layout.x - origin.0, y: layout.y - origin.1 };
        path.targetInfo.Anonymous.modeInfoIdx =
            (DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID << 16) | DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID;
        path.targetInfo.refreshRate =
            DISPLAYCONFIG_RATIONAL { Numerator: (layout.refresh_mhz + 500) / 1000, Denominator: 1 };
    }
    set_config(
        Some(&active.paths),
        Some(&active.modes),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE | SDC_VIRTUAL_MODE_AWARE,
    )?;

    let configuration = query(QDC_ONLY_ACTIVE_PATHS)?;
    for (path, layout) in configuration
        .paths
        .iter()
        .filter(|path| is_vdd_adapter(path.targetInfo.adapterId, Some(vdd_fragment)))
        .zip(layouts)
    {
        if let Err(error) = set_scale_percent(path.sourceInfo.adapterId, path.sourceInfo.id, layout.scale_percent) {
            tracing::warn!(%error, scale = layout.scale_percent, "scale factor not applied");
        }
    }
    // Another display program, such as a remote desktop host with its own
    // virtual monitor, can put its topology back right away.
    let monitors = monitors(Some(vdd_fragment))?;
    let virtual_count = monitors.iter().filter(|monitor| monitor.is_virtual).count();
    if virtual_count < layouts.len() {
        return Err(DisplayError::TopologyReverted(layouts.len() - virtual_count));
    }
    Ok(monitors)
}
