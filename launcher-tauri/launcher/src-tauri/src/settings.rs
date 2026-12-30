//! The rows of the settings pages that come from the launcher, and safe file replacement.
use std::{collections::BTreeMap, fs, path::Path, sync::LazyLock};

use anyhow::{Context, Result};
#[cfg(test)]
use anyhow::ensure;
use serde::{Deserialize, Serialize};

pub type Values = BTreeMap<String, String>;
pub const DEFAULT: &str = "default";

/// One row of a settings page: its values, its words and when a change applies.
#[derive(Clone, Deserialize, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Definition {
    pub key: String,
    pub label: String,
    pub description: String,
    pub choices: Vec<String>,
    pub default_detail: Option<String>,
    pub launch_only: bool,
    pub in_profiles: bool,
}

pub fn definitions() -> &'static [Definition] {
    static DEFINITIONS: LazyLock<Vec<Definition>> = LazyLock::new(|| {
        serde_json::from_str(include_str!("setting-definitions.json")).expect("setting-definitions.json")
    });
    &DEFINITIONS
}

pub fn atomic_write(path: &Path, data: &[u8]) -> Result<()> {
    persist_staged(stage_write(path, data)?, path, || Ok(()))
}

// Adapted from readmet3xt-lab/Beer-by-Foxhound 7cfbd14 (GPL-3.0-or-later).
// A scanner can briefly hold the destination open after a read. Keep the
// synced file and recheck any concurrent edits before each replacement.
pub(crate) fn persist_staged(
    file: tempfile::NamedTempFile,
    path: &Path,
    mut check: impl FnMut() -> Result<()>,
) -> Result<()> {
    retry_persist(
        file,
        path,
        |_| check(),
        |file| file.persist(path),
        std::thread::sleep,
    )
}

fn retry_persist(
    mut file: tempfile::NamedTempFile,
    path: &Path,
    mut check: impl FnMut(&mut tempfile::NamedTempFile) -> Result<()>,
    mut persist: impl FnMut(tempfile::NamedTempFile) -> Result<fs::File, tempfile::PersistError>,
    mut sleep: impl FnMut(std::time::Duration),
) -> Result<()> {
    let mut retries = 20;
    loop {
        check(&mut file)?;
        match persist(file) {
            Ok(_) => return Ok(()),
            Err(e) if e.error.kind() == std::io::ErrorKind::PermissionDenied && retries > 0 => {
                file = e.file;
                retries -= 1;
                sleep(std::time::Duration::from_millis(25));
            }
            Err(e) => return Err(e.error).with_context(|| format!("Replacing {}", path.display())),
        }
    }
}

pub fn stage_write(path: &Path, data: &[u8]) -> Result<tempfile::NamedTempFile> {
    use std::io::Write;
    let parent = path
        .parent()
        .context("Destination has no parent directory")?;
    fs::create_dir_all(parent).with_context(|| format!("Creating {}", parent.display()))?;
    let mut file = tempfile::NamedTempFile::new_in(parent)?;
    file.write_all(data)?;
    file.as_file().sync_all()?;
    Ok(file)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn every_setting_row_is_one_the_order_takes() {
        let list: serde_json::Value =
            serde_json::from_str(include_str!("../../../order-supported.json")).unwrap();
        for definition in definitions() {
            assert!(list["settings"].get(&definition.key).is_some(), "{}", definition.key);
        }
    }

    #[test]
    fn persist_retries_only_permission_denied_and_keeps_the_staged_file() {
        use std::io::ErrorKind;
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("settings.ini");
        for (kind, failures, retries) in [
            (ErrorKind::PermissionDenied, 20, 20),
            (ErrorKind::PermissionDenied, 21, 20),
            (ErrorKind::InvalidInput, 1, 0),
        ] {
            let (mut checks, mut attempts, mut waits) = (0, 0, 0);
            let result = retry_persist(
                stage_write(&path, b"saved").unwrap(),
                &path,
                |_| {
                    checks += 1;
                    Ok(())
                },
                |file| {
                    attempts += 1;
                    if attempts <= failures {
                        Err(tempfile::PersistError { file, error: kind.into() })
                    } else {
                        file.persist(&path)
                    }
                },
                |delay| {
                    assert_eq!(delay, std::time::Duration::from_millis(25));
                    waits += 1;
                },
            );
            assert_eq!((checks, attempts, waits), (retries + 1, retries + 1, retries));
            if failures == retries {
                result.unwrap();
                assert_eq!(fs::read(&path).unwrap(), b"saved");
            } else {
                assert_eq!(result.unwrap_err().downcast::<std::io::Error>().unwrap().kind(), kind);
            }
        }
    }

    #[test]
    fn concurrent_edit_stops_a_pending_persist_retry() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("bindings.ini");
        fs::write(&path, b"original").unwrap();
        let result = retry_persist(
            stage_write(&path, b"staged").unwrap(),
            &path,
            |_| {
                ensure!(fs::read(&path)? == b"original", "bindings-changed");
                Ok(())
            },
            |file| Err(tempfile::PersistError { file, error: std::io::ErrorKind::PermissionDenied.into() }),
            |_| fs::write(&path, b"edited").unwrap(),
        );
        assert_eq!(result.unwrap_err().to_string(), "bindings-changed");
        assert_eq!(fs::read(&path).unwrap(), b"edited");
    }
}
