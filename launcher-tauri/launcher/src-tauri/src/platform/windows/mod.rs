//! What the launcher asks Windows.
pub(crate) mod instance;
mod desktop;
pub(crate) mod dll_search;
pub(crate) use desktop::{open, startup_error};
mod paths;
mod display;
mod hardware;
mod inventory;
mod vulkan;
pub(crate) use display::{primary_display, primary_refresh};
pub(crate) use hardware::detect;
pub(crate) use inventory::{inventory, refresh};
pub(crate) use paths::*;

/// A helper program that opens no console window.
pub(crate) fn command(path: impl AsRef<std::ffi::OsStr>) -> std::process::Command {
    use std::os::windows::process::CommandExt;
    let mut command = std::process::Command::new(path);
    command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    command
}
