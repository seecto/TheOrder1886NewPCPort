//! The Order: 1886. The launcher may only run what `order-supported.json` lists;
//! the standalone build runs bundled Python directly.

mod portable;

use std::{collections::{BTreeMap, HashSet, VecDeque}, fs, path::{Path, PathBuf}, process::{Child, Command, Stdio},
    sync::{Mutex, OnceLock}, time::{Duration, Instant}};

use order_settings::*;
use serde::Serialize;
use tauri::Emitter;

use crate::{
    order_runtimes::{Store, View},
    runtimes::InstallBatch,
};

pub(crate) use order_settings::refusal;
use order_settings::layout;

/// The launcher's own file: only what the player changed.
fn store() -> Result<PathBuf, String> {
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    if cfg!(feature = "order-portable") {
        let root = exe.parent().ok_or("The launcher needs its own folder.")?;
        let folder = layout::launcher_state(root);
        fs::create_dir_all(&folder).map_err(|e| format!("{}: {e}", folder.display()))?;
        return Ok(folder.join("order-settings.json"));
    }
    Ok(exe.with_file_name("order-settings.json"))
}

#[derive(Serialize)]
pub(crate) struct Release {
    id: String,
    detail: String,
    /// From `candidates\`: never the default, and it keeps a data folder of its own.
    candidate: bool,
}

/// Starts the game when this program is the "Play" copy of the launcher.
pub(crate) fn play_copy() -> bool {
    let play = std::env::current_exe()
        .ok()
        .and_then(|exe| exe.file_stem().and_then(|name| name.to_str()).map(|name| name.starts_with("Play ")))
        .unwrap_or(false);
    if play
        && let Err(error) = order_start(order_settings::PORTABLE_RELEASE.to_owned(), None)
        && let Ok(project) = project()
    {
        let folder = layout::launcher_state(&project);
        let _ = fs::create_dir_all(&folder);
        let _ = fs::write(folder.join("play-error.txt"), error);
    }
    play
}

/// The standalone package root, or the project containing the regular launcher.
fn project() -> Result<PathBuf, String> {
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    if cfg!(feature = "order-portable") {
        return exe.parent().filter(|root| root.join(layout::MANIFEST).is_file()).map(Path::to_owned)
            .ok_or_else(|| "Keep the launcher beside package-manifest.json in the portable game folder.".into());
    }
    exe.ancestors()
        .find(|dir| dir.join("releases").is_dir() && dir.join("engineering").is_dir())
        .map(Path::to_owned)
        .ok_or_else(|| "Keep the launcher inside The Order project folder.".into())
}

fn version(id: &str) -> Vec<u32> {
    id.split(|c: char| !c.is_ascii_digit()).filter_map(|part| part.parse().ok()).collect()
}

/// The file identifying this release to the F10 menu.
fn settings_source(project: &Path, id: &str) -> PathBuf {
    if cfg!(feature = "order-portable") {
        return project.join(layout::MANIFEST);
    }
    release_folder(project, id).join(format!("Play-{id}.cmd"))
}

/// A regular project release needs its script, runtime and receipt.
fn receipt(folder: &Path, id: &str) -> Option<serde_json::Value> {
    if !folder.join(format!("Play-{id}.cmd")).is_file() || !folder.join("out/order1886-runtime.exe").is_file() {
        return None;
    }
    serde_json::from_str(&fs::read_to_string(folder.join("release.json")).ok()?).ok()
}

/// A standalone release is the package root. A project can also have named candidates.
fn release_folder(project: &Path, id: &str) -> PathBuf {
    if cfg!(feature = "order-portable") {
        return project.to_owned();
    }
    let own = project.join("releases").join(id);
    let candidate = project.join("candidates").join(id);
    if receipt(&own, id).is_none() && receipt(&candidate, id).is_some() { candidate } else { own }
}

fn is_candidate(project: &Path, id: &str) -> bool {
    release_folder(project, id).starts_with(project.join("candidates"))
}

/// Only a launcher run from a folder of one of these names lists the candidate releases.
fn candidate_launcher(exe: &Path) -> bool {
    let folder = exe.parent().and_then(Path::file_name);
    folder.is_some_and(|name| ["dist-candidate", "launcher-update"].iter().any(|own| name.eq_ignore_ascii_case(own)))
}

/// The releases, newest first, and after all of them the candidates where asked for.
fn listed(project: &Path, candidates: bool) -> Vec<Release> {
    let mut found: Vec<Release> = Vec::new();
    for (place, candidate) in [("releases", false), ("candidates", true)] {
        if candidate && !candidates {
            continue;
        }
        let mut here: Vec<Release> = fs::read_dir(project.join(place))
            .into_iter()
            .flatten()
            .flatten()
            .filter_map(|entry| {
                let id = entry.file_name().to_str()?.to_owned();
                let receipt = receipt(&entry.path(), &id)?;
                let detail = receipt["feature"].as_str().unwrap_or_default().to_owned();
                (!found.iter().any(|release| release.id == id)).then_some(Release { id, detail, candidate })
            })
            .collect();
        here.sort_by_key(|release| std::cmp::Reverse(version(&release.id)));
        found.extend(here);
    }
    found
}

fn releases(project: &Path) -> Vec<Release> {
    if cfg!(feature = "order-portable") {
        return portable::release(project).into_iter().collect();
    }
    listed(project, std::env::current_exe().is_ok_and(|exe| candidate_launcher(&exe)))
}

/// The release the screens show; the newest until another is picked.
static SHOWN: Mutex<Option<String>> = Mutex::new(None);
/// The release the game started from here runs, and the engine rate it was started with.
static STARTED: Mutex<Option<(String, u32)>> = Mutex::new(None);

fn read(release: &str) -> Result<(PathBuf, String), String> {
    let project = project()?;
    if !releases(&project).iter().any(|r| r.id == release) {
        return Err("That release is not in the list.".into());
    }
    let text = if cfg!(feature = "order-portable") {
        PORTABLE_DEFAULTS.to_owned()
    } else {
        fs::read_to_string(settings_source(&project, release)).map_err(|e| e.to_string())?
    };
    Ok((project, text))
}

/// The shown release, its project and the defaults used by the settings screens.
fn shown() -> Result<(PathBuf, String, String), String> {
    let chosen = SHOWN.lock().unwrap().clone();
    let release = match chosen {
        Some(id) => id,
        None => releases(&project()?).into_iter().find(|r| !r.candidate).ok_or("No release found.")?.id,
    };
    let (project, script) = read(&release)?;
    Ok((project, script, release))
}

/// The chosen runtimes this release takes, by their files alone; a start also checks them.
fn chosen_runtimes(project: &Path, release: &str, script: &str) -> Managed {
    let python = fs::read_to_string(layout::port_script(&release_folder(project, release)));
    let python = python.unwrap_or_default();
    let managed = store().map(|store| Managed::beside(&store).for_release(&python)).unwrap_or_default();
    runtime_folders(project, managed.for_card(card(&machine()).as_ref()).0, script, &python)
}

fn runtime_folders(project: &Path, managed: Managed, script: &str, python: &str) -> Managed {
    if cfg!(feature = "order-portable") {
        portable::runtimes(project, managed)
    } else {
        managed.keeping_warp(script, python)
    }
}

/// What the release has installed, with the chosen runtimes and what this card can run.
fn installed(project: &Path, release: &str, script: &str, managed: &Managed) -> Install {
    let mut install = Install::read_managed(&release_folder(project, release), script, managed);
    install.card = card(&machine());
    install
}

/// Unknown hardware holds nothing back.
fn card(machine: &Machine) -> Option<GpuSupport> {
    let forced = |name: &str| std::env::var(name).is_ok_and(|value| value == "1");
    (!machine.gpu.is_empty()).then(|| gpu_support(machine).forced(forced))
}

/// This PC. The adapters and the processor are looked up once; the display and the free memory
/// can change while the launcher is open.
fn profile() -> HardwareProfile {
    static FIXED: OnceLock<HardwareProfile> = OnceLock::new();
    let mut found = FIXED.get_or_init(crate::platform::inventory).clone();
    crate::platform::refresh(&mut found);
    found
}

/// This PC, for the presets and their estimates.
fn machine() -> Machine {
    order_settings::machine(&profile(), order_running())
}

/// The rows of the System page's hardware list, for the release's runtime files.
#[tauri::command]
pub(crate) async fn order_hardware(release: String) -> Result<Vec<(&'static str, String)>, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let (project, script) = read(&release)?;
        let mut found = profile();
        let managed = chosen_runtimes(&project, &release, &script);
        let libraries = Libraries::read_managed(&release_folder(&project, &release), &script, &managed);
        let card = order_settings::machine(&found, false);
        let mut known = providers(&libraries, &card);
        crate::order_runtimes::describe(&mut known, manifest());
        found.providers = Some(known);
        Ok(hardware_rows(&found))
    })
    .await
    .map_err(|e| e.to_string())?
}

/// What System > Runtimes shows for a release.
fn runtimes_view(release: &str) -> Result<View, String> {
    let shown = shown_release(release)?;
    Ok(Store::app().map_err(|e| e.to_string())?.view(&shown))
}

fn shown_release(release: &str) -> Result<crate::order_runtimes::Release, String> {
    let (project, script) = read(release)?;
    let folder = release_folder(&project, release);
    Ok(crate::order_runtimes::Release {
        id: release.into(),
        python: fs::read_to_string(layout::port_script(&folder)).unwrap_or_default(),
        card: card(&machine()),
        files: if cfg!(feature = "order-portable") {
            Libraries::read_managed(&folder, &script, &chosen_runtimes(&project, release, &script))
        } else {
            Libraries::read(&folder, &script)
        },
        included: if cfg!(feature = "order-portable") && folder.join("bin").join("nvngx_latewarp.dll").is_file() {
            vec!["frame-warp"]
        } else {
            Vec::new()
        },
    })
}

#[tauri::command]
pub(crate) async fn order_runtimes(release: String) -> Result<View, String> {
    tauri::async_runtime::spawn_blocking(move || runtimes_view(&release)).await.map_err(|e| e.to_string())?
}

/// The download that is running.
static TRANSFER: Mutex<Option<InstallBatch>> = Mutex::new(None);

#[tauri::command]
pub(crate) fn order_runtime_cancel() {
    if let Some(batch) = TRANSFER.lock().unwrap().as_ref() {
        batch.cancel();
    }
}

#[derive(Clone, Serialize)]
struct RuntimeProgress {
    id: String,
    bytes: u64,
    total: Option<u64>,
}

/// One action of System > Runtimes. Only "download" uses the network.
#[tauri::command]
pub(crate) async fn order_runtime(
    app: tauri::AppHandle,
    release: String,
    action: String,
    id: String,
    version: Option<String>,
    files: Option<Vec<PathBuf>>,
    confirmed: Option<bool>,
) -> Result<View, String> {
    tauri::async_runtime::spawn_blocking(move || {
        // Verify and the two that only open something change nothing.
        let store = Store::app().map_err(|e| e.to_string())?;
        let version = || version.as_deref().ok_or_else(|| "No version was named.".to_owned());
        // What brings unsigned files in, or into use, is confirmed by the player.
        if ["download", "import"].contains(&action.as_str()) {
            store.consent(&id, confirmed == Some(true)).map_err(|e| e.to_string())?;
        }
        // A download or import also puts the runtime into use, where the release and card take it.
        let activate = if ["download", "import"].contains(&action.as_str()) {
            let shown = shown_release(&release)?;
            let component = manifest().components.iter().find(|c| c.id == id).ok_or("Unknown runtime")?;
            crate::order_runtimes::activates(component, &shown).then(|| component.version.clone())
        } else {
            None
        };
        // A runtime that is only fetched, for another card, changes nothing the game uses.
        let fetch_only = ["download", "import"].contains(&action.as_str()) && activate.is_none();
        if !fetch_only && !["verify", "open", "info"].contains(&action.as_str()) && (order_running() || building()) {
            return Err("Close the game first: runtimes are not changed while it or a shader build runs.".into());
        }
        let done = match action.as_str() {
            // `version` carries the mode here.
            "mode" => store.int8_mode(version()?),
            "download" => {
                let batch = InstallBatch::until_stalled();
                {
                    let mut running = TRANSFER.lock().unwrap();
                    if running.is_some() {
                        return Err("A download is already running.".into());
                    }
                    *running = Some(batch.clone());
                }
                // A component can be several files: the page is told how far the whole of it is.
                let size = manifest().components.iter().find(|c| c.id == id)
                    .map_or(0, crate::order_runtimes::download_size);
                let before = std::cell::Cell::new(0);
                let report = |bytes, total| {
                    let (bytes, total) = if size > 0 { (before.get() + bytes, Some(size)) } else { (bytes, total) };
                    let _ = app.emit("order-runtime-progress", RuntimeProgress { id: id.clone(), bytes, total });
                };
                let done = store.acquire(&id, activate.is_some(), &|url, part, limit| {
                    crate::order_runtimes::https(&batch, url, part, limit, report)?;
                    before.set(before.get() + fs::metadata(part).map_or(0, |data| data.len()));
                    Ok(())
                });
                *TRANSFER.lock().unwrap() = None;
                done
            }
            "import" => store.import(&id, files.as_deref().unwrap_or_default()).and_then(|()| {
                activate.as_deref().map_or(Ok(()), |version| store.select(&id, Some(version)))
            }),
            "verify" => store.verify(&id, version()?),
            "stop" => store.select(&id, None),
            "rollback" => store.rollback(&id),
            "remove" => store.remove(&id, version()?),
            "open" => {
                fs::create_dir_all(&store.root).map_err(|e| e.to_string())?;
                crate::platform::open(store.root.as_os_str())
            }
            "info" => {
                // Only an address from the built-in catalogue is opened.
                let url = manifest().components.iter().find(|c| c.id == id).and_then(|c| c.release_info.as_deref());
                crate::platform::open(url.ok_or("No release information is recorded.")?.as_ref())
            }
            _ => return Err("Unknown action.".into()),
        };
        done.map_err(|e| format!("{e:#}"))?;
        runtimes_view(&release)
    })
    .await
    .map_err(|e| e.to_string())?
}

/// The launcher's own controls show the shown release's values with the player's changes.
pub(crate) fn game_settings() -> Result<Map, String> {
    let (project, script, release) = shown()?;
    let changed = changed(&store()?);
    let mut rows = effective(&script, &changed).rows;
    // Every row carries a real value, so the screens also need the release's own ones to
    // tell which the player changed.
    let own = serde_json::to_string(&script_values(&script).0).map_err(|e| e.to_string())?;
    rows.insert("order.release".into(), own);
    let install = installed(&project, &release, &script, &chosen_runtimes(&project, &release, &script));
    let checked = check(&script, &changed, &install);
    let rules = serde_json::to_string(&checked.rules).map_err(|e| e.to_string())?;
    rows.insert("order.rules".into(), rules);
    let graphics = graphics(&script, &changed, &install, &machine());
    rows.insert("order.graphics".into(), serde_json::to_string(&graphics).map_err(|e| e.to_string())?);
    Ok(rows)
}

/// Where a release's live files go: the chosen data folder when there is one, the same folder the
/// game is started with, so a change made during play reaches it.
fn session_state(project: &Path, release: &str, script: &str) -> Option<PathBuf> {
    if cfg!(feature = "order-portable") {
        return Some(default_state(project, release));
    }
    live_state(project, script).map(|own| data_folder(project, release).ok().flatten().unwrap_or(own))
}

/// Keep what is on the list. A running game gets the live part.
pub(crate) fn save(changes: &Map) -> Result<Map, String> {
    let saved = order_settings::save(&store()?, &shown()?.1, changes)?;
    if order_running()
        && let Some((release, engine)) = STARTED.lock().unwrap().clone()
    {
        let (project, script) = read(&release)?;
        if let Some(state) = session_state(&project, &release, &script) {
            let managed = chosen_runtimes(&project, &release, &script);
            let sent = check(&script, &saved, &installed(&project, &release, &script, &managed)).sent;
            live_files(&script, &sent, engine, &state)?;
        }
    }
    game_settings()
}

/// The selected profile and all of them, for the launcher's own profile bar.
#[tauri::command]
pub(crate) fn order_profiles() -> Result<(String, Vec<String>), String> {
    let found = Profiles::load(&store()?);
    Ok((found.active.clone(), found.names()))
}

/// A profile as a file, to keep or to share.
#[derive(serde::Serialize, serde::Deserialize)]
struct ProfileFile {
    name: String,
    values: Map,
}

/// The launcher's profile bar. A running game gets the live part of what is now selected.
pub(crate) fn edit_profile(kind: &str, name: &str) -> Result<(), String> {
    let store = store()?;
    match kind {
        "select" => Profiles::select(&store, name)?,
        "create" => Profiles::create(&store, Some(name))?,
        "rename" => Profiles::rename(&store, name)?,
        "delete" => Profiles::delete(&store)?,
        "import" => {
            let file = fs::metadata(name)
                .ok()
                .filter(|info| info.len() <= 256 * 1024)
                .and_then(|_| fs::read_to_string(name).ok())
                .and_then(|text| serde_json::from_str::<ProfileFile>(&text).ok())
                .ok_or("invalid-profile")?;
            Profiles::import(&store, &file.name, file.values)?;
        }
        _ => return Err("invalid-profile".into()),
    }
    // Writes the live part for a running game, too.
    save(&Map::new()).map(|_| ())
}

pub(crate) fn export_profile(path: &Path) -> Result<(), String> {
    let found = Profiles::load(&store()?);
    let file = ProfileFile { name: found.active.clone(), values: found.values() };
    let text = serde_json::to_string_pretty(&file).map_err(|e| e.to_string())?;
    fs::write(path, text).map_err(|e| e.to_string())
}

/// A new or reset copy starts on the Max FPS preset, worked out for this PC. Saved choices are
/// never touched.
fn start_on_max_fps(store: &Path, script: &str, install: &Install, machine: &Machine) -> Result<(), String> {
    if store.exists() {
        return Ok(());
    }
    let Some(mut values) = build_preset("max-fps", script, &Map::new(), install, machine) else {
        return Ok(());
    };
    values.insert("preset".into(), "max-fps".into());
    order_settings::save(store, script, &values).map(drop)
}

#[tauri::command]
pub(crate) fn order_values(release: String) -> Result<Values, String> {
    let (project, script) = read(&release)?;
    let install = installed(&project, &release, &script, &chosen_runtimes(&project, &release, &script));
    *SHOWN.lock().unwrap() = Some(release);
    start_on_max_fps(&store()?, &script, &install, &machine())?;
    let changed = changed(&store()?);
    let mut values = effective(&script, &changed);
    values.rules = check(&script, &changed, &install).rules;
    values.graphics = Some(graphics(&script, &changed, &install, &machine()));
    Ok(values)
}

static GAME: Mutex<Option<Child>> = Mutex::new(None);

#[tauri::command]
pub(crate) fn order_releases() -> Result<Vec<Release>, String> {
    Ok(releases(&project()?))
}

fn folders_file() -> Result<PathBuf, String> {
    if cfg!(feature = "order-portable") {
        let folder = layout::configs(&project()?);
        fs::create_dir_all(&folder).map_err(|e| format!("{}: {e}", folder.display()))?;
        return Ok(folder.join("order-folders.json"));
    }
    Ok(store()?.with_file_name("order-folders.json"))
}

/// The package's own folder for a choice the player has not made.
fn standard(root: &Path, key: &str) -> Result<Option<PathBuf>, String> {
    let folder = match key {
        "dataDir" => layout::gamedata(root),
        "cacheDir" => layout::shaders(root),
        _ => return Ok(None),
    };
    fs::create_dir_all(&folder).map_err(|e| format!("{}: {e}", folder.display()))?;
    Ok(Some(folder))
}

/// The folders and file the player picked: "gameDir", "dataDir", "cacheDir", "bindings".
fn picked() -> Result<std::collections::BTreeMap<String, String>, String> {
    let file = folders_file()?;
    Ok(fs::read_to_string(file).ok().and_then(|s| serde_json::from_str(&s).ok()).unwrap_or_default())
}

/// The saves and shader folders in use: the player's choice, else the package's own.
pub(crate) fn package_folders() -> Option<(PathBuf, PathBuf)> {
    Some((chosen("dataDir").ok()??, shader_root(&project().ok()?).ok()??))
}

/// Store only paths below the package. Resolve them again after a move, independent of cwd.
fn package_path(root: &Path, path: &Path) -> Result<PathBuf, String> {
    let relative = path.strip_prefix(root).unwrap_or(path);
    if relative.as_os_str().is_empty() || !relative.components().all(|c| matches!(c, std::path::Component::Normal(_))) {
        return Err("Choose a location inside the portable game folder.".into());
    }
    let path = root.join(relative);
    // The picker can create a new subfolder under a junction. Check the existing
    // parent chain before creating anything and again when reusing a saved choice.
    let real_root = root.canonicalize().map_err(|e| e.to_string())?;
    for parent in path.ancestors() {
        match fs::symlink_metadata(parent) {
            Ok(_) => {
                if !parent.canonicalize().is_ok_and(|p| p.starts_with(&real_root) && (p != real_root || parent == root)) {
                    return Err("This location points outside the portable game folder.".into());
                }
                return Ok(path);
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => continue,
            Err(e) => return Err(e.to_string()),
        }
    }
    Err("The portable game folder is missing.".into())
}

/// The game and the shaders take many gigabytes, so they may be anywhere; a relative choice is one
/// inside the package and moves with it. Everything else stays in the package.
fn locate(root: &Path, key: &str, path: &Path) -> Result<PathBuf, String> {
    if matches!(key, "gameDir" | "cacheDir") {
        return Ok(root.join(path));
    }
    package_path(root, path)
}

fn chosen(key: &str) -> Result<Option<PathBuf>, String> {
    let saved = picked()?.get(key).map(PathBuf::from).filter(|path| !retired(key, path));
    let Some(mut path) = saved else {
        return if cfg!(feature = "order-portable") { standard(&project()?, key) } else { Ok(None) };
    };
    if cfg!(feature = "order-portable") {
        path = locate(&project()?, key, &path)?;
    }
    Ok((path.is_absolute() && path.exists()).then_some(path))
}

/// Earlier launchers could share a "Lab" shader folder; a saved choice of it now counts for nothing.
fn retired(key: &str, path: &Path) -> bool {
    key == "cacheDir" && path.file_name().is_some_and(|name| name == "shaders-lab")
}

#[test]
fn a_saved_lab_shader_folder_is_ignored() {
    assert!(retired("cacheDir", Path::new("shaders-lab")));
    assert!(retired("cacheDir", Path::new(r"C:\Game\shaders-lab")));
    assert!(!retired("cacheDir", Path::new(r"mine\order1886-shaders")) && !retired("dataDir", Path::new("shaders-lab")));
}

#[test]
fn play_needs_the_stamp_of_a_complete_preparation_for_this_runtime() {
    let temp = tempfile::tempdir().unwrap();
    let runtime = temp.path().join("order1886-runtime.exe");
    let marker = temp.path().join("shaders-prepared.json");
    fs::write(&runtime, "abc").unwrap();
    let card = ("621.14".to_owned(), "NVIDIA GeForce RTX 5080".to_owned());
    assert!(!stamped(&marker, &runtime, None), "never prepared");
    fs::write(&marker, "{").unwrap();
    assert!(!stamped(&marker, &runtime, None), "a half written mark");
    let hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    let stamp = |runtime_sha256: &str, driver: &str| {
        serde_json::json!({ "runtime_sha256": runtime_sha256, "driver": driver,
            "gpu": "NVIDIA GeForce RTX 5080 GPU-1234" })
        .to_string()
    };
    fs::write(&marker, stamp(hash, "621.14")).unwrap();
    assert!(stamped(&marker, &runtime, None) && stamped(&marker, &runtime, Some(&card)));
    fs::write(&marker, stamp("other build", "621.14")).unwrap();
    assert!(!stamped(&marker, &runtime, None));
    assert!(stamp_matches(&marker, None, Some(&card)), "debug mode keeps another build's shaders");
    fs::write(&marker, stamp(hash, "600.00")).unwrap();
    assert!(!stamped(&marker, &runtime, Some(&card)), "a new driver");
    fs::write(&marker, stamp(hash, "621.14")).unwrap();
    assert!(!stamped(&marker, &temp.path().join("missing.exe"), None));
    assert!(!locked(&temp.path().join("session.lock")));
    let held = fs::File::create(temp.path().join("session.lock")).unwrap();
    held.lock().unwrap();
    assert!(locked(&temp.path().join("session.lock")), "another holder");
}

#[test]
fn only_the_game_and_the_shaders_may_be_outside_the_package() {
    let temp = tempfile::tempdir().unwrap();
    let root = temp.path().join("port");
    let outside = temp.path().join("elsewhere");
    fs::create_dir(&root).unwrap();
    for key in ["gameDir", "cacheDir"] {
        assert_eq!(locate(&root, key, &outside).unwrap(), outside);
        assert_eq!(locate(&root, key, Path::new("mine")).unwrap(), root.join("mine"));
    }
    for key in ["dataDir", "bindings"] {
        assert!(locate(&root, key, &outside).is_err());
    }
}

#[test]
fn portable_order_folders_move_with_the_launcher() {
    let temp = tempfile::tempdir().unwrap();
    let old = temp.path().join("old");
    let new = temp.path().join("new");
    fs::create_dir(&old).unwrap();
    fs::create_dir(&new).unwrap();
    let path = package_path(&old, &old.join("my saves")).unwrap();
    let saved = path.strip_prefix(&old).unwrap();
    assert_eq!(package_path(&new, saved).unwrap(), new.join("my saves"));
    assert!(package_path(&new, &path).is_err());
    assert!(package_path(&new, Path::new("../outside")).is_err());
    assert!(package_path(&new, &new).is_err());
}

/// The key of the player's data folder. A candidate never takes the one chosen for the releases,
/// which holds their saves: it has a choice of its own.
fn data_key(project: &Path, release: &str) -> String {
    if is_candidate(project, release) { format!("dataDir:{release}") } else { "dataDir".into() }
}

/// The data folder a start is told; `None` leaves it to the release's script. A candidate is
/// always told, so that nothing in the launcher's environment points it at another's saves.
fn data_folder(project: &Path, release: &str) -> Result<Option<PathBuf>, String> {
    let own = chosen(&data_key(project, release))?;
    Ok(own.or_else(|| is_candidate(project, release).then(|| default_state(project, release))))
}

fn default_state(project: &Path, release: &str) -> PathBuf {
    if cfg!(feature = "order-portable") {
        return layout::port_state(project);
    }
    let name = format!("release-{}-private", release.to_lowercase());
    project.join("engineering").join("runs").join("states").join(name)
}

/// Temporary files and start logs.
fn work_dir(project: &Path) -> PathBuf {
    if cfg!(feature = "order-portable") { layout::launcher_state(project).join("tmp") } else { project.join("tmp") }
}

/// The folders holding a release's shaders, and the file that says they were prepared.
fn shader_places(release: &str) -> Result<(PathBuf, Vec<PathBuf>, PathBuf), String> {
    let (project, text) = read(release)?;
    if let Some(folder) = shader_root(&project)? {
        let parts = ["pipelines", "level-recipes", "driver", "rebuild"].map(|name| folder.join(name)).to_vec();
        return Ok((folder.clone(), parts, folder.join("shaders-prepared.json")));
    }
    let runs = project.join("engineering").join("runs");
    let state = data_folder(&project, release)?.unwrap_or_else(|| default_state(&project, release));
    let mut parts = vec![state.join("gpu").join("native-ps4-v1").join("cache"), state.join("level-recipes"),
        state.join("rebuild")];
    if cfg!(feature = "order-portable") || text.contains("driver-cache-") {
        parts.push(runs.join(format!("driver-cache-{release}")));
    }
    Ok((parts[0].clone(), parts, state.join("shaders-prepared.json")))
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub(crate) struct Folders {
    game_dir: String,
    runtime_exe: String,
    data_dir: String,
    cache_dir: String,
    bindings: String,
    prepared: bool,
    recorded: bool,
    /// The shader folder was picked with Browse, not the package's own.
    custom_shaders: bool,
    /// The release can build shaders from the game files.
    buildable: bool,
}

#[tauri::command]
pub(crate) fn order_folders(release: String) -> Result<Folders, String> {
    let (project, _) = read(&release)?;
    let (shaders, _, marker) = shader_places(&release)?;
    let show = |key: &str, default: PathBuf| -> Result<String, String> {
        Ok(chosen(key)?.unwrap_or(default).display().to_string())
    };
    Ok(Folders {
        game_dir: show("gameDir", project.join("TheOrder1886PKG").join("CUSA00076"))?,
        runtime_exe: if cfg!(feature = "order-portable") {
            portable::runtime_dir(&project)
        } else {
            layout::engine_dir(&release_folder(&project, &release))
        }
        .join("order1886-runtime.exe")
        .display()
        .to_string(),
        data_dir: show(&data_key(&project, &release), if cfg!(feature = "order-portable") {
            layout::gamedata(&project)
        } else {
            default_state(&project, &release)
        })?,
        cache_dir: shaders.display().to_string(),
        bindings: chosen("bindings")?.map(|path| path.display().to_string()).unwrap_or_default(),
        prepared: shaders_ready(&project, &release)?,
        custom_shaders: chosen("cacheDir")?.is_some_and(|folder| folder != layout::shaders(&project)),
        buildable: release_folder(&project, &release).join(if cfg!(feature = "order-portable") { "bin/_internal/shader-table" } else { "shader-table" }).join("shaders.table").is_file(),
        recorded: has_lists(&match shader_root(&project)? {
            Some(folder) => folder.join("level-recipes"),
            None => data_folder(&project, &release)?.unwrap_or_else(|| default_state(&project, &release)).join("level-recipes"),
        }) || (release_folder(&project, &release).join("shader-pack").is_dir()
            && !marker.with_file_name("shaders-wiped").exists()),
    })
}

/// The shader folder in use. In the package each runtime version has its own below the chosen
/// (or the package's) folder.
fn shader_root(project: &Path) -> Result<Option<PathBuf>, String> {
    let own = chosen("cacheDir")?;
    if !cfg!(feature = "order-portable") {
        return Ok(own);
    }
    let base = own.unwrap_or_else(|| layout::shaders(project));
    let folder = locate(project, "cacheDir", &portable::shader_dir(project, &base))?;
    fs::create_dir_all(&folder).map_err(|e| format!("{}: {e}", folder.display()))?;
    Ok(Some(folder))
}

fn runtime_hash(runtime: &Path) -> Option<String> {
    type Known = (PathBuf, u64, std::time::SystemTime, String);
    static KNOWN: Mutex<Option<Known>> = Mutex::new(None);
    let data = fs::metadata(runtime).ok()?;
    let (length, time) = (data.len(), data.modified().ok()?);
    let mut known = KNOWN.lock().unwrap();
    if let Some((path, l, t, hash)) = known.as_ref()
        && path == runtime
        && (*l, *t) == (length, time)
    {
        return Some(hash.clone());
    }
    let mut hasher = <sha2::Sha256 as sha2::Digest>::new();
    std::io::copy(&mut fs::File::open(runtime).ok()?, &mut hasher).ok()?;
    let hash: String = sha2::Digest::finalize(hasher).iter().map(|byte| format!("{byte:02x}")).collect();
    *known = Some((runtime.to_owned(), length, time, hash.clone()));
    Some(hash)
}

/// The driver version and card names as `order1886.py` stamps them; `None` without nvidia-smi.
fn stamped_card() -> Option<(String, String)> {
    static FOUND: OnceLock<Option<(String, String)>> = OnceLock::new();
    FOUND
        .get_or_init(|| {
            let mut command = Command::new("nvidia-smi");
            command.args(["--query-gpu=driver_version,name", "--format=csv,noheader"]);
            #[cfg(windows)]
            {
                use std::os::windows::process::CommandExt;
                command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
            }
            let out = command.output().ok().filter(|out| out.status.success())?;
            let text = String::from_utf8_lossy(&out.stdout).into_owned();
            let rows: Vec<(&str, &str)> = text.lines().filter_map(|line| line.trim().split_once(", ")).collect();
            (!rows.is_empty()).then(|| (
                rows.iter().map(|row| row.0).collect::<Vec<_>>().join("\n"),
                rows.iter().map(|row| row.1).collect::<Vec<_>>().join("; "),
            ))
        })
        .clone()
}

/// Whether a complete preparation was stamped for this runtime, driver and card. The stamp is
/// written only after every level was prepared (`prepare_shaders` in order1886.py).
fn stamped(marker: &Path, runtime: &Path, card: Option<&(String, String)>) -> bool {
    stamp_matches(marker, Some(runtime), card)
}

/// `runtime` is `None` in debug mode (`configs/debug-mode` in the package): shaders prepared
/// by an earlier build of the engine are kept. A new driver or card still asks again.
fn stamp_matches(marker: &Path, runtime: Option<&Path>, card: Option<&(String, String)>) -> bool {
    let Some(stamp) = fs::read(marker).ok().and_then(|bytes| serde_json::from_slice::<serde_json::Value>(&bytes).ok())
    else {
        return false;
    };
    if let Some(runtime) = runtime {
        let Some(hash) = runtime_hash(runtime) else { return false };
        if stamp["runtime_sha256"].as_str() != Some(hash.as_str()) {
            return false;
        }
    }
    card.is_none_or(|(driver, names)| {
        stamp["driver"].as_str() == Some(driver.as_str())
            && stamp["gpu"].as_str().is_none_or(|gpu| gpu.starts_with(names.as_str()))
    })
}

/// Play is allowed only for a release whose shaders are prepared. A project's own releases
/// (not the package) keep their older, simpler mark.
fn shaders_ready(project: &Path, release: &str) -> Result<bool, String> {
    let (_, _, marker) = shader_places(release)?;
    if !cfg!(feature = "order-portable") {
        return Ok(marker.is_file());
    }
    let runtime = portable::runtime_dir(project).join("order1886-runtime.exe");
    if project.join("configs").join("debug-mode").is_file() {
        return Ok(stamp_matches(&marker, None, stamped_card().as_ref()));
    }
    Ok(stamped(&marker, &runtime, stamped_card().as_ref()))
}

/// The package's runtime versions; a project launcher has none to pick.
#[tauri::command]
pub(crate) fn order_versions() -> Result<portable::Versions, String> {
    if !cfg!(feature = "order-portable") {
        return Ok(portable::Versions { current: String::new(), selected: String::new(), versions: Vec::new() });
    }
    Ok(portable::versions(&project()?))
}

/// The support button's page. It is fixed here: the launcher's pages cannot name another.
#[tauri::command]
pub(crate) fn order_support() -> Result<(), String> {
    crate::platform::open("https://ko-fi.com/seecto".as_ref()).map_err(|e| format!("{e:#}"))
}

#[tauri::command]
pub(crate) fn order_select_version(version: String) -> Result<(), String> {
    if order_running() || building() {
        return Err("Stop the game before choosing another version.".into());
    }
    portable::select(&project()?, &version)
}

/// Where Stop game leaves its request; `order1886.py` closes the runtime when it appears.
fn stop_file(project: &Path) -> PathBuf {
    work_dir(project).join("order-graphics").join("stop")
}

#[tauri::command]
pub(crate) fn order_stop() -> Result<(), String> {
    if !order_running() {
        return Ok(());
    }
    if cfg!(feature = "order-portable") {
        let file = stop_file(&project()?);
        if let Some(folder) = file.parent() {
            fs::create_dir_all(folder).map_err(|e| e.to_string())?;
        }
        return fs::write(file, b"stop").map_err(|e| e.to_string());
    }
    let Some(id) = GAME.lock().unwrap().as_ref().map(Child::id) else {
        return Ok(());
    };
    let mut command = Command::new("taskkill.exe");
    command.args(["/T", "/F", "/PID", &id.to_string()]);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    command.status().map(drop).map_err(|e| e.to_string())
}

/// Whether another process holds the port's session lock: a game or preparation from this
/// package, also one started before this launcher.
fn locked(path: &Path) -> bool {
    let Ok(file) = fs::OpenOptions::new().read(true).write(true).open(path) else { return false };
    match file.try_lock() {
        Ok(()) => {
            let _ = file.unlock();
            false
        }
        Err(error) => matches!(error, fs::TryLockError::WouldBlock),
    }
}

fn has_lists(path: &Path) -> bool {
    fs::read_dir(path).into_iter().flatten().flatten().any(|entry| {
        let path = entry.path();
        if path.is_dir() { has_lists(&path) } else { path.extension().is_some_and(|e| e == "recipe") }
    })
}

fn copy_tree(from: &Path, to: &Path) -> std::io::Result<()> {
    fs::create_dir_all(to)?;
    for entry in fs::read_dir(from)? {
        let entry = entry?;
        let target = to.join(entry.file_name());
        if entry.file_type()?.is_dir() {
            copy_tree(&entry.path(), &target)?;
        } else {
            fs::copy(entry.path(), target)?;
        }
    }
    Ok(())
}

/// The shader folder to keep for a picked folder. Shaders already prepared there are used: in
/// the folder, its `shaders` folder, or beside our own subfolders when the pick was inside them.
/// Any other folder gets one subfolder of our own, so that cleaning never touches anything else.
fn shader_choice(picked: PathBuf, version: &str, package: &Path) -> PathBuf {
    let named = |folder: &Path, name: &str| folder.file_name().is_some_and(|last| last == name);
    let mut outside = picked.clone();
    while named(&outside, "order1886-shaders")
        || (named(&outside, version) && outside.parent().is_some_and(|parent| named(parent, "order1886-shaders")))
    {
        outside.pop();
    }
    let mut candidates = vec![picked.clone(), picked.join("shaders")];
    if named(&picked, version) {
        candidates.extend(picked.parent().map(Path::to_owned));
    }
    candidates.extend([outside.clone(), outside.join("shaders")]);
    // A complete preparation counts before lists that are only partly there.
    for sign in ["shaders-prepared.json", "level-recipes"] {
        if let Some(folder) = candidates.iter().find(|folder| folder.join(version).join(sign).exists()) {
            return folder.clone();
        }
    }
    if picked == package { picked } else { outside.join("order1886-shaders") }
}

#[test]
fn a_picked_folder_with_prepared_shaders_is_used_as_it_is() {
    let temp = tempfile::tempdir().unwrap();
    let shaders = temp.path().join("shaders");
    let versioned = shaders.join("v1");
    fs::create_dir_all(&versioned).unwrap();
    fs::write(versioned.join("shaders-prepared.json"), "{}").unwrap();
    let package = temp.path().join("package");
    assert_eq!(shader_choice(shaders.clone(), "v1", &package), shaders);
    assert_eq!(shader_choice(versioned, "v1", &package), shaders);
    assert_eq!(shader_choice(package.clone(), "v1", &package), package);
    let other = temp.path().join("other");
    assert_eq!(shader_choice(other.clone(), "v1", &package), other.join("order1886-shaders"));
    // The package's root, and a folder an earlier launcher nested inside it, both lead back.
    assert_eq!(shader_choice(temp.path().to_owned(), "v1", &package), shaders);
    let nested = temp.path().join("order1886-shaders").join("v1").join("order1886-shaders").join("v1");
    assert_eq!(shader_choice(nested, "v1", &package), shaders);
    // Our own empty folder is not nested in another.
    let own = other.join("order1886-shaders");
    assert_eq!(shader_choice(own.join("v1"), "v1", &package), own);
}

/// An empty value goes back to the release's own place.
#[tauri::command]
pub(crate) fn order_set_folder(release: String, key: String, value: String) -> Result<(), String> {
    if !["gameDir", "dataDir", "cacheDir", "bindings"].contains(&key.as_str()) {
        return Err(format!("{key} cannot be changed"));
    }
    let mut all = picked()?;
    let stored = if key == "dataDir" { data_key(&project()?, &release) } else { key.clone() };
    if value.is_empty() {
        all.remove(&stored);
    } else {
        let project = project()?;
        let mut path = PathBuf::from(value);
        if cfg!(feature = "order-portable") {
            path = locate(&project, &key, &path)?;
        }
        match key.as_str() {
            "gameDir" if !path.join("eboot.bin").is_file() => {
                return Err("That folder has no eboot.bin; choose the game's CUSA00076 folder.".into());
            }
            "cacheDir" => {
                let version = if cfg!(feature = "order-portable") {
                    portable::versions(&project).selected
                } else {
                    String::new()
                };
                path = shader_choice(path, &version, &layout::shaders(&project));
            }
            "dataDir" => {
                // Take the saves along, by copying: the old ones stay where they are.
                let (project, _) = read(&release)?;
                let old = data_folder(&project, &release)?.unwrap_or_else(|| default_state(&project, &release));
                let old = old.join("savedata");
                if old.is_dir() && !path.join("savedata").exists() {
                    copy_tree(&old, &path.join("savedata")).map_err(|e| e.to_string())?;
                }
            }
            _ => {}
        }
        if key != "bindings" {
            fs::create_dir_all(&path).map_err(|e| e.to_string())?;
        }
        let stored_path = if cfg!(feature = "order-portable") {
            path.strip_prefix(&project).unwrap_or(&path)
        } else {
            path.as_path()
        };
        all.insert(stored, stored_path.display().to_string());
    }
    let text = serde_json::to_string_pretty(&all).map_err(|e| e.to_string())?;
    fs::write(folders_file()?, text).map_err(|e| e.to_string())
}

#[tauri::command]
pub(crate) fn order_open_folder(release: String, key: String) -> Result<(), String> {
    let folders = order_folders(release)?;
    let path = match key.as_str() {
        "runtimeExe" => PathBuf::from(folders.runtime_exe),
        // Where the release keeps its own logs.
        "logs" => Path::new(&folders.data_dir).join("logs"),
        _ => PathBuf::from(folders.cache_dir),
    };
    let folder = if key == "runtimeExe" { path.parent().map(Path::to_owned).unwrap_or(path) } else { path };
    fs::create_dir_all(&folder).map_err(|e| e.to_string())?;
    Command::new("explorer.exe").arg(folder).spawn().map(drop).map_err(|e| e.to_string())
}

/// A line for the launcher's Logs page.
#[derive(Serialize)]
pub(crate) struct LogLine {
    category: &'static str,
    level: &'static str,
    source: &'static str,
    text: String,
}

/// Where the started release is with its shaders, and what it wrote since the last call.
#[derive(Serialize, Default)]
#[serde(rename_all = "camelCase")]
pub(crate) struct Build {
    /// "", "reading", "translating", "preparing", "done" or "playing".
    phase: &'static str,
    /// "", "stopped" (it continues next time) or "failed".
    outcome: &'static str,
    done: u32,
    total: u32,
    seconds_left: Option<u64>,
    /// A release is still at work: the one started from here, or one found writing.
    active: bool,
    error: String,
    /// The runtime's "STOP:" line, which says in words why it did not run.
    stop: String,
    lines: Vec<LogLine>,
}

/// What the start log says so far.
#[derive(Default)]
struct Start<'a> {
    phase: &'static str,
    done: u32,
    total: u32,
    error: &'a str,
    release: &'a str,
    log: &'a str,
    launched: bool,
    stop: &'a str,
}

fn failure(line: &str) -> bool {
    line.contains("did not finish")
        // The release's words and the renderer's: the game may start, the shaders are not ready.
        || line.starts_with("Shader preparation failed")
        // But for a store without lists: a preparation that was asked for may build it and run
        // again, and the release says "preparation failed" itself when that does not help.
        || line.starts_with("Shader preparation: failed") && !line.starts_with("Shader preparation: failed, no level list")
        || line.starts_with("Traceback")
        || line.starts_with("The Order: ") && !line.contains(" | ")
}

/// "..., shader 12 of 34" as (12, 34).
fn counted(line: &str) -> (u32, u32) {
    let Some((_, rest)) = line.split_once(", shader ") else { return (0, 0) };
    let mut numbers = rest.split(' ').filter_map(|word| word.parse().ok());
    (numbers.next().unwrap_or(0), numbers.next().unwrap_or(0))
}

fn started(text: &str) -> Start<'_> {
    let mut at = Start::default();
    for line in text.lines().map(str::trim) {
        at.launched |= line.starts_with("Runtime started");
        if line.starts_with("STOP: ") {
            at.stop = line;
        }
        let phase = if line.starts_with("Shader build: step 1 of 2") {
            "reading"
        } else if line.starts_with("Shader build: step 2 of 2") {
            "translating"
        } else if line.starts_with("Shader preparation: preparing") {
            "preparing"
        } else if line.starts_with("Shader preparation: done") || line.starts_with("No shader lists recorded") {
            "done"
        } else if at.phase == "done" && line.starts_with("Runtime started") {
            "playing"
        } else {
            ""
        };
        if !phase.is_empty() {
            at.phase = phase;
            (at.done, at.total) = counted(line);
        } else if let Some(log) = line.strip_prefix("Log: ") {
            at.log = log;
        } else if let Some(path) = line.strip_prefix("Runtime: ") {
            let mut parts = path.split(['\\', '/']).skip_while(|part| !["releases", "candidates"].contains(part));
            at.release = parts.nth(1).unwrap_or_default();
        } else if at.error.is_empty() && at.phase != "playing" && failure(line) {
            at.error = line;
        }
    }
    if at.error.starts_with("Traceback") {
        at.error = text.lines().map(str::trim).rfind(|line| !line.is_empty()).unwrap_or(at.error);
    }
    at
}

/// The file a release writes when this card or driver uses a `-p<hash>` store beside the usual
/// one (port: `order_pipeline_store.h`).
const STORE_NOTE: &str = "pipeline-store.txt";

/// Whether a folder of level lists belongs to the store the renderer used last (port:
/// `current_store`).
fn current_store(shaders: &Path, lists: &Path) -> bool {
    let name = lists.parent().and_then(Path::file_name).unwrap_or_default().to_string_lossy();
    let used = fs::read_to_string(shaders.join(STORE_NOTE)).unwrap_or_default();
    if !used.trim().is_empty() {
        return name == used.trim();
    }
    !name.rsplit_once("-p").is_some_and(|(_, hash)| hash.len() == 16 && hash.bytes().all(|b| b.is_ascii_hexdigit()))
}

/// The folder of level lists preparation reads: the one just built, else the newest; of the
/// store in use where there are several.
fn lists(shaders: &Path) -> Option<PathBuf> {
    let built = fs::read_to_string(shaders.join("rebuild").join("done.json")).ok()
        .and_then(|text| serde_json::from_str::<serde_json::Value>(&text).ok())
        .and_then(|done| done["store"].as_str().map(PathBuf::from))
        .and_then(|store| if cfg!(feature = "order-portable") { package_path(shaders, &store).ok() } else { Some(store) })
        .filter(|store| store.is_dir() && current_store(shaders, store));
    if built.is_some() {
        return built;
    }
    let mut folders = vec![shaders.join("level-recipes")];
    let mut newest = None;
    while let Some(folder) = folders.pop() {
        for entry in fs::read_dir(&folder).into_iter().flatten().flatten() {
            let path = entry.path();
            if path.is_dir() {
                folders.push(path);
            } else if path.extension().is_some_and(|e| e == "recipe") {
                let time = entry.metadata().and_then(|m| m.modified()).ok();
                newest = newest.max(Some((current_store(shaders, &folder), time, folder.clone())));
            }
        }
    }
    newest.map(|(_, _, folder)| folder)
}

/// Shaders prepared so far, counted as the runtime counts them: what the level
/// lists name, each once. A level counts when the runtime has reported it.
fn prepared(log: &str, store: &Path) -> (u32, u32) {
    let levels: HashSet<&str> = log.lines()
        .filter_map(|line| line.split_once("Level recipe: level="))
        .filter_map(|(_, rest)| rest.split(' ').next())
        .collect();
    let (mut all, mut done) = (HashSet::new(), HashSet::new());
    for entry in fs::read_dir(store).into_iter().flatten().flatten() {
        let path = entry.path();
        if path.extension().is_none_or(|e| e != "recipe") {
            continue;
        }
        let text = fs::read_to_string(&path).unwrap_or_default();
        let names = text.lines().skip(1).filter(|line| !line.is_empty()).map(str::to_owned);
        if path.file_stem().and_then(|s| s.to_str()).is_some_and(|level| levels.contains(level)) {
            done.extend(names.clone());
        }
        all.extend(names);
    }
    let finished = log.contains("Shader preparation: finished");
    (if finished { all.len() } else { done.len() } as u32, all.len() as u32)
}

/// The complete lines a file gained since it was last read; a rewritten file starts over.
fn gained(path: &Path, from: &mut u64) -> Vec<String> {
    use std::io::{Read, Seek, SeekFrom};
    const MOST: u64 = 64 * 1024 * 1024;
    let Ok(mut file) = fs::File::open(path) else { return Vec::new() };
    let length = file.metadata().map_or(0, |data| data.len());
    if length < *from {
        *from = 0;
    }
    let start = (*from).max(length.saturating_sub(MOST));
    let mut bytes = Vec::new();
    if file.seek(SeekFrom::Start(start)).is_err() || file.take(length - start).read_to_end(&mut bytes).is_err() {
        return Vec::new();
    }
    let Some(end) = bytes.iter().rposition(|byte| *byte == b'\n') else { return Vec::new() };
    // A skip lands inside a line.
    let partial = usize::from(start > *from);
    *from = start + end as u64 + 1;
    String::from_utf8_lossy(&bytes[..end]).lines().skip(partial)
        .map(str::trim_end).filter(|line| !line.is_empty()).map(str::to_owned).collect()
}

/// Whether the player closed the renderer's window: it says so near the end of its log.
fn closed(path: &Path) -> bool {
    gained(path, &mut 0).iter().any(|line| line.starts_with("Window: closed by user"))
}

/// What the translator notes about single shaders (lost offsets, odd first
/// instructions) is expected, hundreds of thousands of lines of it: counted, not listed.
fn note(text: &str) -> bool {
    text.contains("[Render.Recompiler]") && !text.contains("<Critical>")
}

/// Whether a line reports something refused, rejected or failed: a count above zero.
fn refused(line: &str) -> bool {
    let words: Vec<&str> = line.split([' ', ',', '(']).filter(|word| !word.is_empty()).collect();
    let some = |word: &str| word.parse::<u64>().is_ok_and(|n| n > 0);
    let every = line.starts_with("Warm-up refusals:");
    words.iter().filter_map(|word| word.split_once('=')).any(|(name, count)| {
        some(count) && (every || ["refused", "rejected", "failed", "failure"].iter().any(|bad| name.contains(bad)))
    }) || words.windows(2).any(|w| some(w[0]) && (w[1].starts_with("refused") || w[1].starts_with("rejected")))
        || words.windows(3).any(|w| some(w[0]) && w[1] == "cache" && w[2] == "errors")
}

/// A line for the Logs page. Only real failures are marked: they make up Problems.
fn entry(category: &'static str, source: &'static str, mut text: String) -> LogLine {
    let trimmed = text.trim_start();
    // The runtime also writes <Error> for stubbed console calls: that alone is no failure.
    let level = if failure(trimmed) || text.contains("<Critical>") || refused(trimmed)
        || text.contains(" refused: ") || trimmed.starts_with("Shader build: stopped")
        || trimmed.starts_with("Runtime failed;") || trimmed.starts_with("STOP:")
    {
        "error"
    } else if trimmed.starts_with("refused: ") {
        "warn"
    } else {
        "info"
    };
    // The start log mixes what the release says with what its shader build says.
    let shader = ["Shader", "Programs:", "Level lists:", "Store:"].iter().any(|word| trimmed.starts_with(word));
    let category = match category {
        "" if shader => "shaders",
        "" => "launcher",
        named => named,
    };
    if let Some((end, _)) = text.char_indices().nth(600) {
        text.truncate(end);
    }
    LogLine { category, level, source, text }
}

struct Watch {
    read: BTreeMap<PathBuf, u64>,
    /// Translator notes not yet summed up on the Logs page, and the step they came in.
    notes: u64,
    step: &'static str,
    /// Phase, total and the recent counts: for the time left.
    pace: Option<(&'static str, u32, VecDeque<(Instant, u32)>)>,
}

static WATCH: Mutex<Watch> = Mutex::new(Watch { read: BTreeMap::new(), notes: 0, step: "", pace: None });

impl Watch {
    /// The time left at the pace of the last while; reading slows down as it goes.
    fn left(&mut self, phase: &'static str, done: u32, total: u32, now: Instant) -> Option<u64> {
        const WINDOW: Duration = Duration::from_secs(45);
        if !matches!(&self.pace, Some((p, t, _)) if *p == phase && *t == total) {
            self.pace = Some((phase, total, VecDeque::new()));
        }
        let (_, _, seen) = self.pace.as_mut()?;
        // Nothing done yet is loading time: the pace starts with the first shader.
        if done == 0 || total < done {
            return None;
        }
        if seen.back().is_none_or(|last| last.1 != done) {
            seen.push_back((now, done));
        }
        while seen.len() > 2 && now.duration_since(seen[1].0) >= WINDOW {
            seen.pop_front();
        }
        // Measured between changes: a long single item does not stretch the estimate.
        let (&(since, first), &(last, _)) = (seen.front()?, seen.back()?);
        let seconds = last.duration_since(since).as_secs_f64();
        (done > first && seconds >= 4.0)
            .then(|| (seconds * f64::from(total - done) / f64::from(done - first)).ceil() as u64)
    }
}

/// The start as it stands, and the logs that tell about it.
struct Seen {
    phase: &'static str,
    outcome: &'static str,
    done: u32,
    total: u32,
    error: String,
    stop: String,
    release: String,
    logs: Vec<(PathBuf, &'static str, &'static str)>,
    running: bool,
    ours: bool,
}

fn seen(project: &Path) -> Seen {
    let main = work_dir(&project).join("order-graphics").join("last-start.log");
    let text = String::from_utf8_lossy(&fs::read(&main).unwrap_or_default()).into_owned();
    let at = started(&text);
    let mut logs = vec![(main, "", "release")];
    if let Some(stem) = at.log.strip_suffix(".log")
        && (!cfg!(feature = "order-portable") || (Path::new(at.log).is_absolute() && package_path(project, Path::new(at.log)).is_ok()))
    {
        logs.push((PathBuf::from(format!("{stem}-build.log")), "shaders", "build"));
        logs.push((PathBuf::from(format!("{stem}-shaders.log")), "shaders", "preparation"));
        logs.push((PathBuf::from(at.log), "game", "runtime"));
    }
    let exit = GAME.lock().unwrap().as_mut().map(|child| child.try_wait().ok().flatten());
    let running = match exit {
        Some(status) => status.is_none(),
        // Not started from here: at work for as long as it writes.
        None => logs.iter().any(|(path, ..)| {
            let age = fs::metadata(path).and_then(|data| data.modified()).ok().and_then(|time| time.elapsed().ok());
            age.is_some_and(|age| age < Duration::from_secs(90))
        }),
    };
    let shaders = matches!(at.phase, "reading" | "translating" | "preparing");
    let mut error = at.error.to_owned();
    let outcome = if !error.is_empty() {
        // Stopped on purpose: the window was closed, or the run had a time limit.
        let by_hand = error.contains("was stopped")
            || stop_file(project).is_file()
            || text.contains("Stopped for the time limit")
            || logs.iter().any(|(path, _, source)| at.phase == "preparing" && *source == "preparation" && closed(path));
        if by_hand { "stopped" } else { "failed" }
    } else if !running && shaders {
        error = "The release ended before the shaders were ready.".into();
        "stopped"
    } else if at.phase.is_empty() && !at.launched && exit.flatten().is_some_and(|status| !status.success()) {
        error = "The release did not start.".into();
        "failed"
    } else {
        ""
    };
    if !error.is_empty() && !at.stop.is_empty() && !error.contains(at.stop) {
        error = format!("{error} {}", at.stop);
    }
    Seen {
        phase: at.phase,
        stop: at.stop.to_owned(),
        outcome,
        done: at.done,
        total: at.total,
        error,
        release: if cfg!(feature = "order-portable") { PORTABLE_RELEASE } else { at.release }.to_owned(),
        logs,
        running,
        ours: exit.is_some(),
    }
}

/// A shader build this launcher did not start, and must not write over.
fn building() -> bool {
    project().is_ok_and(|project| {
        let at = seen(&project);
        !at.ours && at.running && at.outcome.is_empty() && matches!(at.phase, "reading" | "translating" | "preparing")
    })
}

/// Shader progress and new log lines, read from what the release writes.
#[tauri::command]
pub(crate) fn order_build() -> Build {
    let Ok(project) = project() else { return Build::default() };
    let mut at = seen(&project);
    // An old log nobody is writing says nothing about now.
    if !at.ours && !at.running {
        return Build::default();
    }
    if at.phase == "preparing"
        && let Ok((_, _, marker)) = shader_places(&at.release)
        && let Some(store) = marker.parent().and_then(lists)
    {
        let log = at.logs.iter().find(|(_, _, source)| *source == "preparation")
            .and_then(|(path, ..)| fs::read(path).ok()).unwrap_or_default();
        (at.done, at.total) = prepared(&String::from_utf8_lossy(&log), &store);
    }
    let mut watch = WATCH.lock().unwrap();
    let (mut lines, mut notes) = (Vec::new(), 0);
    for (path, category, source) in at.logs {
        let new = gained(&path, watch.read.entry(path.clone()).or_default());
        // Warnings of the shader runs are about the card and the translator, not the run.
        let quiet = matches!(source, "build" | "preparation");
        for text in new {
            if note(&text) {
                notes += 1;
            } else if !(quiet && text.contains("<Warning>")) {
                lines.push(entry(category, source, text));
            }
        }
    }
    watch.notes += notes;
    // One line for each step that had some, and one when the run ends.
    let passed = std::mem::replace(&mut watch.step, at.phase) != at.phase;
    if watch.notes > 0 && (passed || !at.running) {
        let text = format!("Translator notes, expected: {} (full text: Open Logs Folder).", watch.notes);
        lines.push(entry("shaders", "launcher", text));
        watch.notes = 0;
    }
    Build {
        seconds_left: watch.left(at.phase, at.done, at.total, Instant::now()),
        phase: at.phase,
        outcome: at.outcome,
        done: at.done,
        total: at.total,
        active: at.running && at.outcome.is_empty(),
        error: at.error,
        stop: at.stop,
        lines,
    }
}

/// Deletes the built shaders, never saves; "Prepare shaders" builds them again.
#[tauri::command]
pub(crate) fn order_clean_shaders(release: String) -> Result<u64, String> {
    let result = clean_shaders(&release);
    // A record of every attempt, so that "did it delete?" has an answer.
    if let Ok(folder) = project().map(|p| work_dir(&p).join("order-graphics")) {
        let line = match &result {
            Ok(bytes) => format!("{release}: deleted {bytes} bytes\n"),
            Err(error) => format!("{release}: failed: {error}\n"),
        };
        let _ = fs::create_dir_all(&folder);
        let _ = fs::OpenOptions::new().create(true).append(true).open(folder.join("clean.log"))
            .and_then(|mut file| std::io::Write::write_all(&mut file, line.as_bytes()));
    }
    result
}

fn size(path: &Path) -> u64 {
    let entries = fs::read_dir(path).into_iter().flatten().flatten();
    entries.map(|e| match e.metadata() {
        Ok(data) if data.is_dir() => size(&e.path()),
        Ok(data) => data.len(),
        Err(_) => 0,
    }).sum()
}

fn clean_shaders(release: &str) -> Result<u64, String> {
    if order_running() {
        return Err("Close the game before cleaning the shaders.".into());
    }
    if building() {
        return Err("Shaders are being built; wait for that to finish.".into());
    }
    let (_, parts, marker) = shader_places(release)?;
    if cfg!(feature = "order-portable") {
        let root = project()?;
        for path in parts.iter().chain([&marker]) {
            package_path(&root, path)?;
        }
    }
    let bytes = parts.iter().map(|part| size(part)).sum();
    for part in parts.iter().filter(|part| part.is_dir()) {
        fs::remove_dir_all(part).map_err(|e| format!("{}: {e}", part.display()))?;
    }
    // The sibling stores of other cards are inside the folders above; their note is beside them.
    for record in [marker.clone(), marker.with_file_name(STORE_NOTE)] {
        if record.is_file() {
            fs::remove_file(&record).map_err(|e| e.to_string())?;
        }
    }
    // Start from nothing: the release's script does not copy its pack back past this file,
    // until "Prepare shaders" is asked for. The driver writes into an existing folder.
    if let Some(home) = marker.parent() {
        fs::create_dir_all(home).map_err(|e| e.to_string())?;
        fs::write(home.join("shaders-wiped"), b"").map_err(|e| e.to_string())?;
    }
    for part in parts.iter().filter(|part| part.to_string_lossy().contains("driver")) {
        fs::create_dir_all(part).map_err(|e| e.to_string())?;
    }
    Ok(bytes)
}

#[tauri::command]
pub(crate) fn order_running() -> bool {
    let own = {
        let mut game = GAME.lock().unwrap();
        game.as_mut().is_some_and(|child| matches!(child.try_wait(), Ok(None)))
    };
    own || cfg!(feature = "order-portable")
        && project().is_ok_and(|project| locked(&layout::port_state(&project).join("session.lock")))
}

#[tauri::command]
pub(crate) fn order_start(release: String, prepare: Option<bool>) -> Result<(), String> {
    let prepare = prepare.unwrap_or(false);
    let (project, text) = read(&release)?;
    if order_running() {
        return Err("The game started from here is still running.".into());
    }
    if building() {
        return Err("A shader build is already running.".into());
    }
    if cfg!(feature = "order-portable") && !prepare && !shaders_ready(&project, &release)? {
        return Err("Prepare shaders first: this version's shaders are not prepared yet.".into());
    }
    if cfg!(feature = "order-portable") && prepare {
        // A preparation that stops or fails leaves no earlier "prepared" mark behind.
        let (_, _, marker) = shader_places(&release)?;
        if marker.is_file() {
            fs::remove_file(&marker).map_err(|e| format!("{}: {e}", marker.display()))?;
        }
    }
    let _ = fs::remove_file(stop_file(&project));
    *WATCH.lock().unwrap() = Watch { read: BTreeMap::new(), notes: 0, step: "", pace: None };
    let logs = work_dir(&project).join("order-graphics");
    fs::create_dir_all(&logs).map_err(|e| e.to_string())?;
    let log = fs::File::create(logs.join("last-start.log")).map_err(|e| e.to_string())?;
    let changed = changed(&store()?);
    let folder = release_folder(&project, &release);
    // Check selected versions before merging the standalone defaults.
    let python = fs::read_to_string(layout::port_script(&folder)).unwrap_or_default();
    let (managed, mut notes) = match crate::order_runtimes::Store::app() {
        Ok(runtimes) => runtimes.for_start(&python),
        Err(error) => (Managed::default(), vec![format!("Runtimes: not read: {error:#}")]),
    };
    let (managed, held) = managed.for_card(card(&machine()).as_ref());
    notes.extend(held);
    let managed = runtime_folders(&project, managed, &text, &python);
    for note in notes {
        let _ = std::io::Write::write_all(&mut &log, format!("{note}\r\n").as_bytes());
    }
    let install = installed(&project, &release, &text, &managed);
    let source = settings_source(&project, &release);
    let (mut command, sent, engine) = if cfg!(feature = "order-portable") {
        let (sent, mut extra, engine) = launch_options(&release, &text, &changed, &install, prepare)?;
        extra.extend(["--stop-file".into(), stop_file(&project).display().to_string()]);
        (portable::command(&project, &extra, managed)?, sent, engine)
    } else {
        let start = Launch {
            release: &release,
            text: &text,
            folder: &folder,
            script: &source,
            patched: &logs.join("play.cmd"),
            changed: &changed,
            install: &install,
            prepare,
        };
        let plan = use_managed(launch_plan(&start)?, &start, &managed)?;
        if let Some(content) = &plan.content {
            fs::write(&plan.run, content).map_err(|e| e.to_string())?;
        }
        let managed = managed.for_script(plan.content.as_deref().unwrap_or(&text));
        let mut command = Command::new("cmd.exe");
        command.args(["/d", "/c"]).arg(plan.run).envs(managed.environment());
        (command, plan.sent, plan.engine)
    };
    let mut folders = BTreeMap::new();
    for key in ["gameDir", "bindings"] {
        if let Some(path) = chosen(key)? {
            folders.insert(key.to_owned(), path);
        }
    }
    if let Some(path) = shader_root(&project)? {
        folders.insert("cacheDir".into(), path);
    }
    if let Some(path) = data_folder(&project, &release)? {
        // In the package the chosen folder holds saves only; the port's files stay in `settings`.
        let key = if cfg!(feature = "order-portable") { "saveDir" } else { "dataDir" };
        folders.insert(key.into(), path);
    }
    let live = match session_state(&project, &release, &text) {
        Some(state) => Some(live_files(&text, &sent, engine, &state)?),
        None => None,
    };
    // The in-game F10 menu reads and writes the same file.
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let library = if cfg!(feature = "order-portable") {
        layout::engine_dir(&project).join("order_menu.dll")
    } else {
        exe.with_file_name("order_menu.dll")
    };
    let menu = if library.is_file() { Some([library, store()?, source]) } else { None };
    let pc = profile();
    command.envs(start_environment(&folders, live, menu, pinned_adapter(&pc, &install)));
    command
        .stdin(Stdio::null())
        .stderr(log.try_clone().map_err(|e| e.to_string())?)
        .stdout(log);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    *GAME.lock().unwrap() = Some(command.spawn().map_err(|e| e.to_string())?);
    *STARTED.lock().unwrap() = Some((release, engine));
    Ok(())
}


#[cfg(not(feature = "order-portable"))]
#[test]
fn candidates_are_listed_only_by_a_candidate_launcher_and_after_the_releases() {
    let project = std::env::temp_dir().join(format!("order-candidates-test-{}", std::process::id()));
    let _ = fs::remove_dir_all(&project);
    for (place, id) in [("releases", "R03.12"), ("releases", "R02"), ("candidates", "R04.0-multi"), ("candidates", "R02")] {
        let folder = project.join(place).join(id);
        fs::create_dir_all(folder.join("out")).unwrap();
        fs::write(folder.join(format!("Play-{id}.cmd")), "x").unwrap();
        fs::write(folder.join("out/order1886-runtime.exe"), "x").unwrap();
        fs::write(folder.join("release.json"), "{}").unwrap();
    }
    let ids = |candidates| listed(&project, candidates).iter().map(|r| (r.id.clone(), r.candidate)).collect::<Vec<_>>();
    let releases = [("R03.12".to_owned(), false), ("R02".to_owned(), false)];
    assert_eq!(ids(false), releases);
    // The newer candidate stays behind every release, and a name taken by a release is the release's.
    assert_eq!(ids(true), [releases.to_vec(), vec![("R04.0-multi".to_owned(), true)]].concat());

    assert!(is_candidate(&project, "R04.0-multi") && !is_candidate(&project, "R02") && !is_candidate(&project, "R9"));
    assert_eq!(settings_source(&project, "R04.0-multi"), project.join("candidates/R04.0-multi/Play-R04.0-multi.cmd"));
    assert_eq!(data_key(&project, "R03.12"), "dataDir");
    assert_eq!(data_key(&project, "R04.0-multi"), "dataDir:R04.0-multi");
    assert_eq!(default_state(&project, "R04.0-multi"), project.join("engineering/runs/states/release-r04.0-multi-private"));
    fs::remove_dir_all(project).unwrap();

    for (folder, offered) in [("dist-candidate", true), ("Launcher-Update", true), ("The Order 1886", false), ("dist-order", false)] {
        assert_eq!(candidate_launcher(&Path::new("p").join(folder).join("launcher.exe")), offered, "{folder}");
    }
}

#[test]
fn newer_releases_come_first() {
    assert!(version("R02.10-light") > version("R02.9"));
}

#[test]
fn the_start_log_gives_the_step_and_count() {
    let mut log = String::from("The Order: 1886 | CUSA00076\r\nLog: C:\\s\\logs\\a-boot.log\r\n\
        Runtime: C:\\p\\releases\\R9\\out\\order1886-runtime.exe | SHA256 1\r\nShader build: step 1 of 2, shader 12 of 34 read\r\n");
    let at = started(&log);
    assert_eq!((at.phase, at.done, at.total, at.release, at.log), ("reading", 12, 34, "R9", "C:\\s\\logs\\a-boot.log"));
    log += "Shader build: step 2 of 2, translating them for this graphics card\nShader build: step 2 of 2, shader 3 of 9\n";
    assert_eq!((started(&log).phase, started(&log).done), ("translating", 3));
    log += "Runtime started (PID 1)\nShader preparation: preparing the shaders.\n";
    assert_eq!(started(&log).phase, "preparing");
    assert_eq!(started(&(log.clone() + "Shader preparation: done, starting the game.\nRuntime started (PID 2)\n")).phase, "playing");
    // A failed preparation is not a finished one, even where the game starts anyway.
    let failed = log.clone() + "Shader preparation failed: the shader store could not be used. Log: x\nRuntime started (PID 2)\n";
    let at = started(&failed);
    assert_eq!((at.phase, at.error.starts_with("Shader preparation failed")), ("preparing", true));
    let said = "Shader preparation: failed, the pipeline store is closed or no level list was read";
    assert_eq!(entry("shaders", "preparation", said.into()).level, "error");
    let stopped = log.clone() + "STOP: this CPU lacks AVX and the rewrite is disabled\nRuntime failed; exit 20.\n";
    assert_eq!(started(&stopped).stop, "STOP: this CPU lacks AVX and the rewrite is disabled");
    assert_eq!(started(&(log.clone() + "Shader preparation did not finish, so the game was not started.\n")).error,
        "Shader preparation did not finish, so the game was not started.");
    assert_eq!(started(&(log + "Traceback (most recent call last):\n  x\nValueError: bad\n")).error, "ValueError: bad");
}

#[test]
fn only_real_failures_are_problems() {
    let level = |text: &str| entry("shaders", "build", text.into()).level;
    let srt = "GPU [Render.Recompiler] <Error> x.cpp:337 ReportOffsetFailure: SRT offset failure: shader=0x1";
    assert!(note(srt));
    assert_eq!(level("Warm-up refusals: meta_missing=0 build_failure=0"), "info");
    assert_eq!(level("Warm-up refusals: meta_missing=0 build_failure=2"), "error");
    assert_eq!(level("Pipeline binary cache: 0 hits, 0 rejected, 0 saved, 0 cache errors (restore 0.000 ms)"), "info");
    assert_eq!(level("Pipeline binary cache: 0 hits, 1 rejected, 0 saved, 0 cache errors"), "error");
    assert_eq!(level("Level recipe: level=a size=2 compiled=2 already_cached=0 refused=0 ms=1.0"), "info");
    assert_eq!(level("Shader preparation: finished, 83 levels, 0 refused"), "info");
    assert_eq!(level("Shader preparation: finished, 83 levels, 3 refused"), "error");
    assert_eq!(level("GPU [Render.Vulkan] <Warning> Extension unavailable."), "info");
    assert_eq!(level("GPU [Lib.VideoOut] <Error> x.cpp:472 f: (STUBBED) called"), "info");
    assert_eq!(level(srt), "info");
    assert_eq!(level("Runtime failed; exit 3. Log: x"), "error");
    // The first run of a new store, before the automatic build: not a problem by itself.
    assert_eq!(level("Shader preparation: failed, no level list in the shader store has an entry"), "info");
    assert_eq!(level("Shader preparation: failed, the pipeline store is closed or no level list could be opened"), "error");
    assert_eq!(level("Shader preparation failed: the shader store for this graphics card and driver has no shader lists."), "error");
}

#[test]
fn level_lists_come_from_the_store_this_card_uses() {
    let folder = std::env::temp_dir().join(format!("order-store-test-{}", std::process::id()));
    let _ = fs::remove_dir_all(&folder);
    let usual = folder.join("level-recipes").join("CUSA00076").join("sb1");
    let other = folder.join("level-recipes").join("CUSA00076-p0123456789abcdef").join("sb1");
    for store in [&usual, &other] {
        fs::create_dir_all(store).unwrap();
    }
    fs::write(usual.join("a.recipe"), "header\n").unwrap();
    std::thread::sleep(Duration::from_millis(20));
    fs::write(other.join("a.recipe"), "header\n").unwrap();
    // Newer, but of another card's store while no note names it.
    assert_eq!(lists(&folder).unwrap(), usual);
    fs::write(folder.join("pipeline-store.txt"), "CUSA00076-p0123456789abcdef").unwrap();
    assert_eq!(lists(&folder).unwrap(), other);
    // A finished build of the other store is not the one preparation reads.
    let done = folder.join("rebuild");
    fs::create_dir_all(&done).unwrap();
    fs::write(done.join("done.json"), serde_json::json!({ "store": usual }).to_string()).unwrap();
    assert_eq!(lists(&folder).unwrap(), other);
    fs::remove_dir_all(folder).unwrap();
}

#[test]
fn preparation_counts_each_shader_once_and_logs_are_followed() {
    let folder = std::env::temp_dir().join(format!("order-build-test-{}", std::process::id()));
    fs::create_dir_all(&folder).unwrap();
    fs::write(folder.join("a.recipe"), "header\n1\n2\n").unwrap();
    fs::write(folder.join("b.recipe"), "header\n2\n3\n4\n").unwrap();
    let log = "Level recipe: selected level=b size=3\nLevel recipe: level=a size=2 compiled=2\n";
    assert_eq!(prepared(log, &folder), (2, 4));
    assert_eq!(prepared("Shader preparation: finished, 2 levels, 0 refused", &folder), (4, 4));

    let file = folder.join("x.log");
    let mut from = 0;
    fs::write(&file, "one\r\ntw").unwrap();
    assert_eq!(gained(&file, &mut from), ["one"]);
    fs::write(&file, "one\r\ntwo\r\n").unwrap();
    assert_eq!(gained(&file, &mut from), ["two"]);
    fs::write(&file, "new\n").unwrap();
    assert_eq!(gained(&file, &mut from), ["new"]);
    fs::remove_dir_all(folder).unwrap();

    let mut watch = Watch { read: BTreeMap::new(), notes: 0, step: "", pace: None };
    let now = Instant::now();
    assert_eq!(watch.left("reading", 10, 110, now), None);
    assert_eq!(watch.left("reading", 60, 110, now + Duration::from_secs(10)), Some(10));
    // A slower last minute counts, not the fast start.
    assert_eq!(watch.left("reading", 70, 110, now + Duration::from_secs(60)), Some(200));
    assert_eq!(watch.left("reading", 70, 110, now + Duration::from_secs(90)), Some(200));
    assert_eq!(watch.left("translating", 0, 9, now), None);
}
