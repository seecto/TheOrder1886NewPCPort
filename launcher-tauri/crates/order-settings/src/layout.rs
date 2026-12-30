//! Where the standalone package keeps its files. Every place is relative to the package root.
use std::path::{Path, PathBuf};

pub const MANIFEST: &str = "package-manifest.json";

/// The runtime version a package ships when its manifest names none. Later releases count up
/// (v0.4.1, v0.5.0, ...); `package-manifest.json`'s "version" is what the screens show.
pub const VERSION: &str = "v0.4.0";

/// The launcher's and the in-game menu's own files.
pub fn launcher_state(root: &Path) -> PathBuf {
    root.join("settings").join("launcher")
}

/// The game's own data: saves, trophies and the prepared game files.
pub fn gamedata(root: &Path) -> PathBuf {
    root.join("gamedata")
}

/// The port's working files: its settings file, logs and live controls.
pub fn port_state(root: &Path) -> PathBuf {
    root.join("settings").join("port")
}

pub fn shaders(root: &Path) -> PathBuf {
    root.join("shaders")
}

pub fn configs(root: &Path) -> PathBuf {
    root.join("configs")
}

/// Older runtimes a package also keeps, each in `versions/<vX.Y.Z>`; their DLLs stay in `bin`.
pub fn versions(root: &Path) -> PathBuf {
    root.join("versions")
}

/// "v0.4.0" as (0, 4, 0); `None` for any other spelling, so a name is safe as a folder name.
pub fn version_number(name: &str) -> Option<(u32, u32, u32)> {
    let mut parts = name.strip_prefix('v')?.split('.');
    let mut next = || {
        let part = parts.next()?;
        (!part.is_empty() && part.bytes().all(|b| b.is_ascii_digit())).then(|| part.parse().ok())?
    };
    let number = (next()?, next()?, next()?);
    parts.next().is_none().then_some(number)
}

/// A package keeps the engine in `bin`; a project release keeps it in `out`.
pub fn engine_dir(release: &Path) -> PathBuf {
    let bin = release.join("bin");
    if bin.join("order1886-runtime.exe").is_file() { bin } else { release.join("out") }
}

/// A package keeps the start script in `scripts`; a project release keeps it at its top.
pub fn port_script(release: &Path) -> PathBuf {
    let packaged = release.join("scripts").join("order1886.py");
    if packaged.is_file() { packaged } else { release.join("order1886.py") }
}

/// The runtime downloads that belong to the settings file `store`.
pub fn runtimes_for(store: &Path) -> PathBuf {
    match store.parent().filter(|dir| dir.ends_with("settings/launcher")) {
        Some(dir) => dir.ancestors().nth(2).unwrap_or(dir).join("runtimes"),
        None => store.with_file_name("runtimes"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_plain_version_names_are_versions() {
        assert_eq!(version_number("v0.4.0"), Some((0, 4, 0)));
        assert!(version_number("v0.10.0") > version_number("v0.9.9"));
        for bad in ["0.4.0", "v0.4", "v0.4.0.1", "v0..1", "v0.4.x", "v-1.0.0", "..", "v0.4.0 "] {
            assert_eq!(version_number(bad), None, "{bad}");
        }
    }
}
