#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod config;
mod hardware;
mod instance;
mod order;
mod order_runtimes;
mod platform;
mod runtimes;
mod settings;
mod window_state;

#[cfg(test)]
use std::fs;
use std::{
    path::{Path, PathBuf},
    sync::{Arc, Condvar, Mutex, MutexGuard},
};

use anyhow::Result;
use config::{Config, LaunchOptions};
use serde::{Deserialize, Serialize};
use settings::Values;
use tauri::{AppHandle, Manager, State, WindowEvent, async_runtime};

#[derive(Clone)]
struct Launcher {
    /// The folder of `launcher-config.json`.
    base: PathBuf,
    operations: Arc<Mutex<()>>,
    runtime_batch: Arc<Mutex<(u64, Option<runtimes::InstallBatch>)>>,
    auto_runtime: Arc<(Mutex<usize>, Condvar)>,
    settings_io: Arc<Mutex<()>>,
}

impl Launcher {
    fn new(base: PathBuf) -> Self {
        Self {
            base,
            operations: Arc::default(),
            runtime_batch: Arc::default(),
            auto_runtime: Arc::default(),
            settings_io: Arc::default(),
        }
    }
}

struct AutoRuntimeGuard {
    state: Arc<(Mutex<usize>, Condvar)>,
}

impl AutoRuntimeGuard {
    fn enter(state: &Arc<(Mutex<usize>, Condvar)>) -> Self {
        let mut active = state.0.lock().unwrap_or_else(|e| e.into_inner());
        *active += 1;
        Self { state: Arc::clone(state) }
    }
}

impl Drop for AutoRuntimeGuard {
    fn drop(&mut self) {
        let mut active = self.state.0.lock().unwrap_or_else(|e| e.into_inner());
        *active = active.saturating_sub(1);
        if *active == 0 {
            self.state.1.notify_all();
        }
    }
}

type Reply<T> = std::result::Result<T, String>;

fn reply<T>(result: Result<T>) -> Reply<T> {
    result.map_err(|error| format!("{error:#}"))
}

/// Serializes saves.
fn settings_write(io: &Mutex<()>) -> Reply<MutexGuard<'_, ()>> {
    Ok(io.lock().unwrap_or_else(|e| e.into_inner()))
}

// Always take operations first.
fn begin_operation<'a>(
    state: &'a Launcher,
    busy: &str,
) -> Reply<(MutexGuard<'a, ()>, MutexGuard<'a, ()>)> {
    let operation = state.operations.try_lock().map_err(|_| busy.to_owned())?;
    let settings = settings_write(&state.settings_io)?;
    Ok((operation, settings))
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Bootstrap {
    app_version: &'static str,
    system_language: Option<String>,
    config: Config,
    config_path: PathBuf,
    default_launch: LaunchOptions,
    definitions: &'static [settings::Definition],
    notice: Option<String>,
}

#[tauri::command]
async fn bootstrap(state: State<'_, Launcher>) -> Reply<Bootstrap> {
    let state = state.inner().clone();
    async_runtime::spawn_blocking(move || load_bootstrap(&state))
        .await
        .map_err(|error| error.to_string())
}

fn load_bootstrap(state: &Launcher) -> Bootstrap {
    let _settings = settings_write(&state.settings_io);
    let config_path = state.base.join("launcher-config.json");
    let (mut config, notice) = match Config::load(&state.base) {
        Ok(config) => (config, None),
        Err(error) => (Config::default(), Some(format!("{error:#}"))),
    };
    order_config(&mut config);
    // The Order: these are the release's own values, so they show as unchanged.
    let default_launch = LaunchOptions {
        resolution: config.launch.resolution.clone(),
        vsync: config.launch.vsync,
        dlss_preset: config.launch.dlss_preset.clone(),
        dlss5: LaunchOptions::default().dlss5,
    };
    Bootstrap {
        app_version: env!("CARGO_PKG_VERSION"),
        system_language: platform::system_language(),
        config,
        config_path,
        default_launch,
        definitions: settings::definitions(),
        notice,
    }
}

#[tauri::command]
async fn hardware_info() -> Reply<hardware::Hardware> {
    async_runtime::spawn_blocking(hardware::detect).await.map_err(|e|e.to_string())
}

#[tauri::command]
fn save_config(state: State<Launcher>, config: Config) -> Reply<()> {
    // The launcher's language is the launcher's own and the only part of it that is kept here.
    {
        let _settings = settings_write(&state.settings_io)?;
        keep_language(&state.base, &config.language).map_err(|error| format!("{error:#}"))?;
    }
    // The Order: of the launcher's configuration only these reach the game.
    let vsync = if config.launch.vsync { "on" } else { "off" };
    order::save(&[
        ("resolution".to_owned(), config.launch.resolution),
        ("vsync".to_owned(), vsync.to_owned()),
        ("dlssPreset".to_owned(), config.launch.dlss_preset),
    ]
    .into())
    .map(drop)
}

fn keep_language(base: &Path, language: &str) -> Result<()> {
    let mut own = Config::load(base).unwrap_or_default();
    if own.language != language {
        own.language = language.to_owned();
        own.save(base)?;
    }
    Ok(())
}

#[test]
fn the_chosen_launcher_language_is_kept() {
    let temp = tempfile::tempdir().unwrap();
    keep_language(temp.path(), "fr").unwrap();
    assert_eq!(Config::load(temp.path()).unwrap().language, "fr");
    assert!(keep_language(temp.path(), "not a language").is_err());
    assert_eq!(Config::load(temp.path()).unwrap().language, "fr");
}

/// The Order: the output size the game really runs at, and its own profiles.
fn order_config(config: &mut Config) {
    // The package has its own folders, and the page refuses to save while these are empty.
    if cfg!(feature = "order-portable")
        && let Some((saves, shaders)) = order::package_folders()
    {
        config.paths.data_dir = saves;
        config.paths.cache_dir = shaders;
    }
    if let Ok(real) = order::game_settings()
        && let Some(size) = real.get("resolution")
    {
        config.launch.resolution = size.clone();
        config.launch.vsync = real.get("vsync").is_some_and(|v| v == "on");
        config.launch.dlss_preset = real.get("dlssPreset").cloned().unwrap_or_else(|| "default".into());
        // The DLSS 5 selector follows the neural rendering row it drives.
        config.launch.dlss5 = real.get("dlss5").cloned().unwrap_or_else(|| "off".into());
    }
    if let Ok((active, names)) = order::order_profiles() {
        config.profiles = names
            .into_iter()
            .filter(|name| *name != active)
            .map(|name| (name, Default::default()))
            .collect();
        config.active_profile = active;
    }
}

/// What the profile bar asks for.
#[derive(Deserialize)]
#[serde(tag = "kind", content = "name", rename_all = "snake_case")]
enum ProfileAction {
    Create(String),
    Import(PathBuf),
    Rename(String),
    Select(String),
    Delete,
}

#[tauri::command]
fn edit_profile(mut config: Config, action: ProfileAction) -> Reply<(Config, Values)> {
    let (kind, name) = match action {
        ProfileAction::Create(name) => ("create", name),
        ProfileAction::Import(path) => ("import", path.to_string_lossy().into_owned()),
        ProfileAction::Rename(name) => ("rename", name),
        ProfileAction::Select(name) => ("select", name),
        ProfileAction::Delete => ("delete", String::new()),
    };
    order::edit_profile(kind, &name)?;
    order_config(&mut config);
    Ok((config, order::game_settings()?.into_iter().collect()))
}

#[tauri::command]
fn export_profile(path: PathBuf) -> Reply<()> {
    order::export_profile(&path)
}

#[tauri::command]
fn load_settings() -> Reply<Values> {
    // The Order: the game's real values.
    order::game_settings().map(|rows| rows.into_iter().collect())
}

#[tauri::command]
fn save_settings(changes: Values) -> Reply<Values> {
    // The Order: the launcher's own file.
    order::save(&changes.into_iter().collect()).map(|rows| rows.into_iter().collect())
}

#[test]
fn automatic_runtime_install_only_reserves_the_installation() {
    let temp = tempfile::tempdir().unwrap();
    let state = Launcher::new(temp.path().to_owned());
    let exe = state.base.join("order.exe");
    fs::write(&exe, b"fixture").unwrap();
    runtime_operation(&state, &exe, true, |root| {
        assert!(begin_operation(&state, "busy").is_ok());
        assert!(instance::lock_install(root).is_err());
        Ok(())
    }).unwrap();
}

#[test]
fn runtime_install_keeps_operations_exclusive_and_settings_available() {
    let temp = tempfile::tempdir().unwrap();
    let state = Launcher::new(temp.path().to_owned());
    let exe = state.base.join("order.exe");
    fs::write(&exe, b"fixture").unwrap();
    runtime_operation(&state, &exe, false, |_| {
        assert!(state.settings_io.try_lock().is_ok());
        assert!(state.operations.try_lock().is_err());
        Ok(())
    })
    .unwrap();
}

#[derive(Serialize)]
struct RuntimeStatus {
    packages: Vec<runtimes::Status>,
}

#[tauri::command]
async fn runtime_status(runtime_exe: PathBuf) -> Reply<RuntimeStatus> {
    async_runtime::spawn_blocking(move || {
        RuntimeStatus { packages: runtimes::list(runtimes::runtime_dir(&runtime_exe).ok().as_deref()) }
    })
    .await
    .map_err(|error| error.to_string())
}

fn runtime_operation(
    state: &Launcher,
    exe: &Path,
    automatic: bool,
    action: impl FnOnce(&Path) -> Result<()>,
) -> Result<Vec<runtimes::Status>> {
    // Background transfers only need the installation lock. Reserving all
    // launcher operations over network I/O would block profiles and saves.
    let _operation = if automatic {
        None
    } else {
        let (operation, _settings) = begin_operation(state, "An installation is already in progress")
            .map_err(anyhow::Error::msg)?;
        Some(operation)
    };
    let root = runtimes::runtime_dir(exe)?;
    let _installation = instance::lock_install(&root)?;
    if automatic {
        drop(settings_write(&state.settings_io).map_err(instance::InstallBusy)?);
    }
    action(&root)?;
    Ok(runtimes::list(Some(&root)))
}

#[tauri::command]
fn begin_runtime_batch(state: State<'_, Launcher>, automatic: bool) -> u64 {
    let mut current = state.runtime_batch.lock().unwrap();
    if let Some(previous) = current.1.replace(runtimes::InstallBatch::new(automatic)) {
        previous.cancel();
    }
    current.0 += 1;
    current.0
}

#[tauri::command]
fn cancel_runtime_batch(state: State<'_, Launcher>, batch: u64) {
    let mut current = state.runtime_batch.lock().unwrap();
    if current.0 == batch && let Some(active) = current.1.take() {
        active.cancel();
    }
}

#[derive(Debug, Serialize)]
#[serde(tag = "kind", rename_all = "camelCase")]
enum RuntimeFailure {
    Busy,
    Cancelled,
    // Preserve localized string errors for explicit repairs and download failures.
    #[serde(untagged)]
    Message(String),
}

fn runtime_failure(error: anyhow::Error, automatic: bool) -> RuntimeFailure {
    if automatic && error.is::<instance::InstallBusy>() {
        RuntimeFailure::Busy
    } else if automatic && error.is::<runtimes::InstallCancelled>() {
        RuntimeFailure::Cancelled
    } else {
        RuntimeFailure::Message(format!("{error:#}"))
    }
}

#[test]
fn runtime_contention_is_retryable_only_for_automatic_installs() {
    let dir = tempfile::tempdir().unwrap();
    let _held = instance::lock_install(dir.path()).unwrap();
    let error = || instance::lock_install(dir.path()).unwrap_err();
    let auto = runtime_failure(error(), true);
    assert_eq!(serde_json::to_value(auto).unwrap(), serde_json::json!({"kind":"busy"}));
    let manual = runtime_failure(error(), false);
    assert_eq!(serde_json::to_value(manual).unwrap(), error().to_string());
    let permanent = runtime_failure(anyhow::anyhow!("Access denied"), true);
    assert!(matches!(permanent, RuntimeFailure::Message(_)));
}

fn claim_runtime_batch(
    state: &Launcher,
    automatic: bool,
    batch: Option<u64>,
) -> Result<(runtimes::InstallBatch, Option<AutoRuntimeGuard>), RuntimeFailure> {
    if !automatic && batch.is_none() {
        return Ok((runtimes::InstallBatch::new(false), None));
    }
    let current = state.runtime_batch.lock().unwrap();
    let lease = current.1.as_ref()
        .filter(|lease| Some(current.0) == batch && lease.automatic == automatic)
        .ok_or_else(|| runtime_failure(runtimes::InstallCancelled.into(), automatic))?;
    // Register before releasing runtime_batch so quick-play cannot cancel
    // this lease and observe zero active installs between the two steps.
    let guard = automatic.then(|| AutoRuntimeGuard::enter(&state.auto_runtime));
    Ok((lease.clone(), guard))
}

#[tauri::command]
async fn install_runtimes(
    app: AppHandle,
    state: State<'_, Launcher>,
    runtime_exe: PathBuf,
    id: Option<String>,
    automatic: Option<bool>,
    batch: Option<u64>,
) -> Result<Vec<runtimes::Status>, RuntimeFailure> {
    let state = state.inner().clone();
    async_runtime::spawn_blocking(move || {
        let automatic = automatic.unwrap_or(false);
        // Keep the guard until runtime_operation has released the installation lock.
        let (lease, _auto_guard) = claim_runtime_batch(&state, automatic, batch)?;
        runtime_operation(&state, &runtime_exe, automatic, |root| {
            runtimes::install(&app, root, id.as_deref(), &lease)
        }).map_err(|error| runtime_failure(error, automatic))
    })
    .await
    .map_err(|error| RuntimeFailure::Message(error.to_string()))?
}

#[tauri::command]
async fn import_runtime(
    app: AppHandle,
    state: State<'_, Launcher>,
    runtime_exe: PathBuf,
    id: String,
    files: Vec<PathBuf>,
) -> Reply<Vec<runtimes::Status>> {
    let state = state.inner().clone();
    async_runtime::spawn_blocking(move || {
        reply(runtime_operation(&state, &runtime_exe, false, |root| {
            runtimes::import(&app, root, &id, &files)
        }))
    })
    .await
    .map_err(|error| error.to_string())?
}

/// Refuses, before it runs, every command The Order does not support yet.
fn order_gate(
    handler: impl Fn(tauri::ipc::Invoke) -> bool + Send + Sync + 'static,
) -> impl Fn(tauri::ipc::Invoke) -> bool + Send + Sync + 'static {
    move |invoke| match order::refusal(invoke.message.command()) {
        Some(hint) => {
            invoke.resolver.reject(hint);
            true
        }
        None => handler(invoke),
    }
}

fn setup_launcher(app: &AppHandle) -> Result<()> {
    let base = platform::base_dir(&platform::instance::launcher_path(app)?, || Ok(app.path().app_config_dir()?))?;
    app.manage(Launcher::new(base));
    instance::enter(app)?;
    window_state::open(app)
}

fn startup_failure(app: &AppHandle, error: anyhow::Error) {
    let message = format!("{error:#}");
    eprintln!("{message}");
    platform::startup_error(app, message);
}

fn main() {
    // Before any DLL load: never pick up game mod proxies beside the launcher.
    #[cfg(windows)]
    platform::dll_search::restrict();

    // The package's "Play" copy starts the game with the saved settings and no window.
    if cfg!(feature = "order-portable") && order::play_copy() {
        return;
    }
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .setup(|app| {
            if let Err(error) = setup_launcher(app.handle()) {
                startup_failure(app.handle(), error);
            }
            Ok(())
        })
        .on_window_event(|window, event| {
            if let WindowEvent::CloseRequested { api, .. } = event
                && runtimes::installing()
            {
                api.prevent_close();
            }
            window_state::event(window, event);
        })
        .invoke_handler(order_gate(tauri::generate_handler![
            bootstrap,
            finish_close,
            hardware_info,
            save_config,
            edit_profile,
            export_profile,
            load_settings,
            save_settings,
            runtime_status,
            runtimes::open_runtime_folder,
            begin_runtime_batch,
            cancel_runtime_batch,
            install_runtimes,
            import_runtime,
            order::order_releases,
            order::order_versions,
            order::order_select_version,
            order::order_stop,
            order::order_support,
            order::order_values,
            order::order_start,
            order::order_folders,
            order::order_set_folder,
            order::order_open_folder,
            order::order_clean_shaders,
            order::order_build,
            order::order_running,
            order::order_profiles,
            order::order_hardware,
            order::order_runtimes,
            order::order_runtime,
            order::order_runtime_cancel,
        ]))
        .run(tauri::generate_context!())
        .expect("The Order Launcher failed to start");
}

/// Where logs, the web view and temporary files go: the package keeps them out of `configs`.
fn state_dir(base: &Path) -> PathBuf {
    match base.parent().filter(|_| cfg!(feature = "order-portable")) {
        Some(root) => order_settings::layout::launcher_state(root),
        None => base.to_owned(),
    }
}

#[tauri::command]
fn finish_close(window: tauri::WebviewWindow) -> Reply<bool> {
    if !runtimes::begin_close() {
        return Ok(false);
    }
    window_state::flush_window(&window.as_ref().window());
    window.destroy().map_err(|error| error.to_string())?;
    Ok(true)
}

fn portable_directory(dir: &Path) -> bool {
    dir.join("launcher-config.json").is_file() || dir.join("order-portable.txt").is_file()
}

#[test]
fn portable_mode_accepts_a_marker_or_an_existing_configuration() {
    let temp = tempfile::tempdir().unwrap();
    let dir = temp.path();
    assert!(!portable_directory(dir));
    let marker = dir.join("order-portable.txt");
    fs::write(&marker, b"").unwrap();
    assert!(portable_directory(dir));
    assert!(!dir.join("launcher-config.json").exists());
    fs::remove_file(&marker).unwrap();
    fs::create_dir(&marker).unwrap();
    assert!(!portable_directory(dir));
    fs::write(dir.join("launcher-config.json"), b"{}").unwrap();
    assert!(portable_directory(dir));
}
