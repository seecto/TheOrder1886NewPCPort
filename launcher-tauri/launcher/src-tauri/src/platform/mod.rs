//! Compile-time host boundary. Keep IPC and title policy in shared code.
#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub(crate) use windows::*;
#[cfg(not(windows))]
compile_error!("The launcher supports Windows only.");
