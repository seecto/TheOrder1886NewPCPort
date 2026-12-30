use std::path::{Path, PathBuf};

/// Use the Windows display language, which may differ from the regional format.
pub fn system_language() -> Option<String> {
    {
        use windows::Win32::Globalization::{GetUserDefaultUILanguage, LCIDToLocaleName};
        let mut name = [0u16; 85];
        // SAFETY: the default sort ID is zero. The binding supplies the buffer length.
        let n =
            unsafe { LCIDToLocaleName(u32::from(GetUserDefaultUILanguage()), Some(&mut name), 0) };
        if n > 1 {
            return String::from_utf16(&name[..n as usize - 1]).ok();
        }
    }
    None
}

/// The package keeps its configuration in `configs` beside the program.
pub(crate) fn base_dir(
    launcher: &Path,
    fallback: impl FnOnce() -> anyhow::Result<PathBuf>,
) -> anyhow::Result<PathBuf> {
    if cfg!(feature = "order-portable") {
        return launcher.parent().map(order_settings::layout::configs)
            .and_then(|dir| std::fs::create_dir_all(&dir).ok().map(|()| dir))
            .ok_or_else(|| anyhow::anyhow!("The launcher needs its own folder."));
    }
    let portable = launcher.parent().map(Path::to_owned)
        .filter(|dir| crate::portable_directory(dir));
    match portable {
        Some(dir) => Ok(dir),
        None => fallback(),
    }
}
