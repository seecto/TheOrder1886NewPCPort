//! One launcher per installation. The plugin forwards a second start to the first window; a file
//! lock also enforces ownership when forwarding is unavailable.
use std::{
    fs::{self, File, TryLockError},
    io,
    os::windows::fs::OpenOptionsExt,
    path::Path,
    time::{Duration, Instant},
};

use anyhow::{Context, Result, bail, ensure};
use tauri::{AppHandle, Manager};

mod startup;

const BUSY: &str = "This The Order installation is already in use. Close the other game or wait for the update to finish.";
const INSTALL_LOCK: &str = ".order-install.lock";
const TIMEOUT: Duration = Duration::from_secs(30);

/// Someone else holds a lock. Kept apart from permission and I/O errors, which are not transient.
#[derive(Debug)]
pub struct InstallBusy(pub String);

impl std::fmt::Display for InstallBusy {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for InstallBusy {}

/// A lock held until dropped.
#[derive(Debug)]
pub(crate) struct Held {
    file: File,
}

impl Drop for Held {
    fn drop(&mut self) {
        let _ = self.file.unlock();
    }
}

struct Owner {
    _lock: Held,
}

fn sharing_violation(error: &io::Error) -> bool {
    error.raw_os_error() == Some(32) // ERROR_SHARING_VIOLATION
}

// Even existing files are first opened read-write; a read-only folder may allow a read-only lock.
fn open_with(mut open: impl FnMut(bool) -> io::Result<File>) -> io::Result<File> {
    match open(true) {
        Ok(file) => Ok(file),
        Err(error) if sharing_violation(&error) => Err(error),
        Err(_) => open(false),
    }
}

fn acquire(path: &Path) -> Result<Held> {
    let file = open_with(|write| {
        File::options()
            .share_mode(0)
            .read(true)
            .write(write)
            .create(write)
            .truncate(false)
            .open(path)
    });
    let file = match file {
        Err(error) if sharing_violation(&error) => bail!(InstallBusy(BUSY.into())),
        other => other.with_context(|| format!(
            "Cannot open the installation lock at {}. Use a writable folder or have its owner create a readable lock file.", path.display()
        ))?,
    };
    match file.try_lock() {
        Ok(()) => Ok(Held { file }),
        Err(TryLockError::WouldBlock) => bail!(InstallBusy(BUSY.into())),
        Err(TryLockError::Error(error)) => Err(error).context("Cannot lock the The Order installation. Network shares may require write access to the lock file."),
    }
}

// Never unlink a lock file. Another process may already have it open.
pub(crate) fn lock_install(root: &Path) -> Result<Held> {
    acquire(&root.join(INSTALL_LOCK))
}

fn lock_file(path: &Path) -> Result<File> {
    Ok(File::options()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(path)?)
}

fn wait_for(lock: &File) -> Result<()> {
    let start = Instant::now();
    loop {
        match lock.try_lock() {
            Ok(()) => return Ok(()),
            Err(TryLockError::WouldBlock) if start.elapsed() < TIMEOUT => {
                std::thread::sleep(Duration::from_millis(25));
            }
            Err(TryLockError::WouldBlock) => {
                bail!("The Order did not finish starting or restarting. Try again.")
            }
            Err(TryLockError::Error(error)) => return Err(error.into()),
        }
    }
}

fn register(dir: &Path, plugin: impl FnOnce() -> Result<()>) -> Result<Owner> {
    fs::create_dir_all(dir)?;
    // Serialize registration, including simultaneous first launches.
    let gate = lock_file(&dir.join("registration.lock"))?;
    wait_for(&gate)?;
    let lock = lock_file(&dir.join("owner.lock"))?;
    let owner = match lock.try_lock() {
        Ok(()) => true,
        Err(TryLockError::WouldBlock) => false,
        Err(TryLockError::Error(error)) => return Err(error.into()),
    };
    // An orphaned child can still own this user's session after the launcher has crashed. Check
    // only on election so a live owner can still receive the forwarded start.
    if owner {
        let start = Instant::now();
        startup::wait_for_session(
            || acquire(&dir.join("running.lock")).map(drop),
            || start.elapsed(),
            std::thread::sleep,
        )?;
    }
    // A secondary exits inside the plugin after forwarding. If transport is unavailable it can
    // return instead, but may never become a second owner.
    plugin()?;
    ensure!(owner, "The Order is already running. Open its existing window to continue.");
    Ok(Owner { _lock: Held { file: lock } })
}

pub fn enter(app: &AppHandle) -> Result<()> {
    // The standalone Order build keeps coordination with its own installation.
    let dir = if cfg!(feature = "order-portable") {
        crate::state_dir(&app.state::<crate::Launcher>().base).join("tmp").join("instance")
    } else {
        app.path().app_local_data_dir()?.join("instance")
    };
    let owner = register(&dir, || {
        app.plugin(tauri_plugin_single_instance::init(|app, _args, _cwd| {
            if let Some(window) = app.get_webview_window("main") {
                let _ = window.unminimize();
                let _ = window.set_focus();
            }
        }))?;
        Ok(())
    })
    .map_err(|error| {
        if error.is::<InstallBusy>() {
            // Registration precedes the web interface. Read only.
            let base = &app.state::<crate::Launcher>().base;
            let language = crate::Config::read_saved(base).ok().flatten().map(|c| c.language);
            let language = language.filter(|s| s != "auto").or_else(crate::platform::system_language);
            anyhow::anyhow!("{}", startup::busy_message(language.as_deref().unwrap_or("en")))
        } else {
            error
        }
    })?;
    app.manage(owner);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn one_installation_lock_at_a_time() {
        let temp = tempfile::tempdir().unwrap();
        let held = lock_install(temp.path()).unwrap();
        assert!(lock_install(temp.path()).unwrap_err().is::<InstallBusy>());
        drop(held);
        lock_install(temp.path()).unwrap();
    }

    #[test]
    fn a_second_launcher_is_forwarded_and_never_owns() {
        let temp = tempfile::tempdir().unwrap();
        let _first = register(temp.path(), || Ok(())).unwrap();
        let mut forwarded = false;
        let second = register(temp.path(), || {
            forwarded = true;
            Ok(())
        });
        assert!(forwarded && second.is_err());
    }
}
