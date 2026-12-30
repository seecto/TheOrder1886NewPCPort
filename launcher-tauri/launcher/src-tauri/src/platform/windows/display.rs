use windows::Win32::Devices::Display::{
    DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO,
    DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, DISPLAYCONFIG_DEVICE_INFO_HEADER,
    DISPLAYCONFIG_MODE_INFO, DISPLAYCONFIG_PATH_INFO, DISPLAYCONFIG_SOURCE_DEVICE_NAME,
    DisplayConfigGetDeviceInfo,
    GetDisplayConfigBufferSizes, QDC_ONLY_ACTIVE_PATHS, QueryDisplayConfig,
};
use windows::Win32::Foundation::ERROR_INSUFFICIENT_BUFFER;
use windows::Win32::Graphics::Gdi::{
    DEVMODEW, DISPLAY_DEVICE_PRIMARY_DEVICE, DISPLAY_DEVICEW,
    ENUM_CURRENT_SETTINGS, EnumDisplayDevicesW, EnumDisplaySettingsW,
};
use windows::core::{HSTRING, PCWSTR};

/// The current mode of a display (its GDI name), or of the primary one.
fn physical_size(device: Option<&str>) -> Option<(u32, u32)> {
    let device = device.map(HSTRING::from);
    let name = device
        .as_ref()
        .map_or(PCWSTR::null(), |d| PCWSTR(d.as_ptr()));
    let mut mode = DEVMODEW {
        dmSize: std::mem::size_of::<DEVMODEW>() as u16,
        ..Default::default()
    };
    // SAFETY: the display writes its physical pixels to the sized structure.
    let ok = unsafe { EnumDisplaySettingsW(name, ENUM_CURRENT_SETTINGS, &mut mode) };
    (ok.as_bool() && mode.dmPelsWidth > 0 && mode.dmPelsHeight > 0)
        .then_some((mode.dmPelsWidth, mode.dmPelsHeight))
}

pub(crate) fn primary_display() -> Option<(u32, u32)> {
    physical_size(None)
}

/// The primary display's refresh rate in Hz; `None` where Windows does not tell it.
pub(crate) fn primary_refresh() -> Option<u32> {
    let mut mode = DEVMODEW {
        dmSize: std::mem::size_of::<DEVMODEW>() as u16,
        ..Default::default()
    };
    // SAFETY: the display writes its current mode to the sized structure.
    let ok = unsafe { EnumDisplaySettingsW(PCWSTR::null(), ENUM_CURRENT_SETTINGS, &mut mode) };
    // 0 and 1 stand for the hardware's default rate.
    (ok.as_bool() && mode.dmDisplayFrequency > 1).then_some(mode.dmDisplayFrequency)
}

/// Whether the primary display can show HDR and whether Windows has it on.
pub(super) fn primary_hdr() -> Option<(bool, bool)> {
    let primary = primary_device()?;
    active_paths().iter().find_map(|path| {
        let mut source = DISPLAYCONFIG_SOURCE_DEVICE_NAME {
            header: DISPLAYCONFIG_DEVICE_INFO_HEADER {
                r#type: DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
                size: std::mem::size_of::<DISPLAYCONFIG_SOURCE_DEVICE_NAME>() as u32,
                adapterId: path.sourceInfo.adapterId,
                id: path.sourceInfo.id,
            },
            ..Default::default()
        };
        let mut color = DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO {
            header: DISPLAYCONFIG_DEVICE_INFO_HEADER {
                r#type: DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO,
                size: std::mem::size_of::<DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO>() as u32,
                adapterId: path.targetInfo.adapterId,
                id: path.targetInfo.id,
            },
            ..Default::default()
        };
        // SAFETY: each header holds the size of its whole request; bit 0 of the answer says
        // supported and bit 1 enabled.
        unsafe {
            let known = DisplayConfigGetDeviceInfo((&raw mut source).cast()) == 0
                && text(&source.viewGdiDeviceName).eq_ignore_ascii_case(&primary)
                && DisplayConfigGetDeviceInfo((&raw mut color).cast()) == 0;
            known.then_some((color.Anonymous.value & 1 != 0, color.Anonymous.value & 2 != 0))
        }
    })
}

/// The GDI name of the primary display.
fn primary_device() -> Option<String> {
    (0..)
        .map_while(|index| {
            let mut found = DISPLAY_DEVICEW {
                cb: std::mem::size_of::<DISPLAY_DEVICEW>() as u32,
                ..Default::default()
            };
            // SAFETY: Windows fills the sized structure.
            unsafe { EnumDisplayDevicesW(PCWSTR::null(), index, &mut found, 0) }
                .as_bool()
                .then_some(found)
        })
        .find(|found| found.StateFlags.0 & DISPLAY_DEVICE_PRIMARY_DEVICE.0 != 0)
        .map(|found| text(&found.DeviceName))
}

fn active_paths() -> Vec<DISPLAYCONFIG_PATH_INFO> {
    // The displays can change between asking for the sizes and the list.
    for _ in 0..3 {
        let (mut paths_len, mut modes_len) = (0, 0);
        // SAFETY: both arrays have the lengths Windows gave for the same flags.
        let status = unsafe {
            if GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &mut paths_len, &mut modes_len)
                .is_err()
            {
                break;
            }
            let mut paths = vec![DISPLAYCONFIG_PATH_INFO::default(); paths_len as usize];
            let mut modes = vec![DISPLAYCONFIG_MODE_INFO::default(); modes_len as usize];
            let status = QueryDisplayConfig(
                QDC_ONLY_ACTIVE_PATHS,
                &mut paths_len,
                paths.as_mut_ptr(),
                &mut modes_len,
                modes.as_mut_ptr(),
                None,
            );
            if status.is_ok() {
                paths.truncate(paths_len as usize);
                return paths;
            }
            status
        };
        if status != ERROR_INSUFFICIENT_BUFFER {
            break;
        }
    }
    Vec::new()
}

fn text(name: &[u16]) -> String {
    let end = name.iter().position(|&c| c == 0).unwrap_or(name.len());
    String::from_utf16_lossy(&name[..end])
}
