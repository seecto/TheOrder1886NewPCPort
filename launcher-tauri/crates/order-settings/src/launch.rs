//! What the launcher decides when it starts a release, apart from the reading of Windows and of
//! files, so that it is tested against the reference PC.

use std::{
    collections::BTreeMap,
    ffi::OsString,
    path::{Path, PathBuf},
};

use crate::{HardwareProfile, Install, Managed, Map, engine_rate, patched_script, start_arguments};

/// The standalone bundle has one release. The launcher and F10 must agree on its
/// defaults even when a preset changes what is sent to Python for this session.
pub const PORTABLE_RELEASE: &str = "R04.0-multi-hardware";
pub const PORTABLE_DEFAULTS: &str = "--render-width 3840 --output-resolution 3840x2160 \
    --presentation-filter linear --display-mode borderless --frame-rate 60 --vsync 1 \
    --anisotropy 16 --async-shaders 0 --shadow-quality high --ambient-occlusion 1 \
    --reflections 1 --level-recipes 1 --reflection-coverage 1 --temporal dlss \
    --menu-preload 1 --pad-snapshot 1 --mailbox-pacing 1 --menu-read-ahead 1 \
    --keep-menu-caches 1 --device-staging-prewarm 1 --successor-drain 1 \
    --ray-traced-ambient 1 --ray-tracing-switch 1 --live-controls 1 --motion-blur auto";

/// One start of a release.
pub struct Launch<'a> {
    pub release: &'a str,
    /// The text of the release's `Play-*.cmd`.
    pub text: &'a str,
    pub folder: &'a Path,
    pub script: &'a Path,
    /// Where a changed copy of the script goes.
    pub patched: &'a Path,
    pub changed: &'a Map,
    pub install: &'a Install,
    pub prepare: bool,
}

#[derive(Debug)]
pub struct Plan {
    /// The script to run.
    pub run: PathBuf,
    /// What to write to `run` first; `None` runs the release's own script.
    pub content: Option<String>,
    /// The settings the game gets (`rules::start_arguments`).
    pub sent: Map,
    pub extra: Vec<String>,
    pub engine: u32,
}

/// Apply the same compatibility rules and shader preparation to direct and scripted starts.
pub fn launch_options(
    release: &str, text: &str, changed: &Map, install: &Install, prepare: bool,
) -> Result<(Map, Vec<String>, u32), String> {
    if install.python.is_empty() {
        return Err(format!("{release} has no order1886.py to start."));
    }
    let (sent, mut extra) = start_arguments(text, changed, install);
    if prepare {
        if !install.python.contains("--prepare-shaders") {
            return Err(format!("{release} cannot prepare shaders; choose a newer release."));
        }
        extra.extend(["--prepare-shaders", "1"].map(String::from));
    }
    let engine = engine_rate(text, &extra);
    Ok((sent, extra, engine))
}

/// The script and arguments of a start. Only a combination the game accepts leaves the launcher;
/// the stored choices stay.
pub fn launch_plan(start: &Launch) -> Result<Plan, String> {
    let (sent, extra, engine) = launch_options(start.release, start.text, start.changed, start.install, start.prepare)?;
    let (run, content) = if extra.is_empty() {
        (start.script.to_owned(), None)
    } else {
        (start.patched.to_owned(), Some(patched_script(start.text, start.folder, &extra)?))
    };
    Ok(Plan { run, content, sent, extra, engine })
}

/// A release whose script names its own neural rendering folder would override the chosen one:
/// the temporary copy names the chosen folder instead. Without a choice the plan is unchanged.
pub fn use_managed(mut plan: Plan, start: &Launch, managed: &Managed) -> Result<Plan, String> {
    const SET: &str = "set \"ORDER1886_NR_DIR=";
    let Some(folder) = &managed.neural else { return Ok(plan) };
    if !start.text.lines().any(|line| line.trim_start().starts_with(SET)) {
        return Ok(plan);
    }
    let content = match plan.content.take() {
        Some(content) => content,
        None => patched_script(start.text, start.folder, &[])?,
    };
    // `%` starts a variable in a batch file.
    let line = format!("{SET}{}\"", folder.display().to_string().replace('%', "%%"));
    let lines: Vec<&str> = content
        .lines()
        .map(|old| if old.trim_start().starts_with(SET) { line.as_str() } else { old })
        .collect();
    plan.content = Some(lines.join("\r\n") + "\r\n");
    plan.run = start.patched.to_owned();
    Ok(plan)
}

/// The card a start names to the port: only where there is more than one discrete card, and only
/// for a release whose `order1886.py` declares that it takes it. Otherwise the port chooses as
/// before.
pub fn pinned_adapter<'a>(profile: &'a HardwareProfile, install: &Install) -> Option<&'a str> {
    let declared = install.python.contains("ORDER1886_GPU_UUID");
    profile.selection.pin_uuid.as_deref().filter(|_| declared)
}

/// The variables a start adds to the launcher's own environment: the player's folders, the live
/// files of a release that has them (`live_files`), the in-game menu, which reads and writes the
/// launcher's store, and the card to render on (`pinned_adapter`).
pub fn start_environment(
    folders: &BTreeMap<String, PathBuf>,
    live: Option<[PathBuf; 2]>,
    menu: Option<[PathBuf; 3]>,
    adapter: Option<&str>,
) -> Vec<(&'static str, OsString)> {
    let mut found: Vec<(&'static str, OsString)> = Vec::new();
    for (key, name) in [
        ("gameDir", "ORDER1886_GAME_DIR"),
        ("dataDir", "ORDER1886_STATE_DIR"),
        ("saveDir", "ORDER1886_SAVE_DIR"),
        ("cacheDir", "ORDER1886_SHADER_DIR"),
        ("bindings", "ORDER1886_KEY_BINDINGS_FILE"),
    ] {
        if let Some(path) = folders.get(key) {
            found.push((name, path.into()));
        }
    }
    if let Some([tuning, settings]) = live {
        found.extend([("ORDER1886_RT_TUNING", tuning.into()), ("ORDER1886_LIVE_SETTINGS", settings.into())]);
    }
    if let Some([library, store, script]) = menu {
        found.extend([
            ("ORDER1886_MENU_DLL", library.into()),
            ("ORDER1886_MENU_STORE", store.into()),
            ("ORDER1886_MENU_SCRIPT", script.into()),
        ]);
    }
    if let Some(uuid) = adapter {
        found.push(("ORDER1886_GPU_UUID", uuid.into()));
    }
    found
}
