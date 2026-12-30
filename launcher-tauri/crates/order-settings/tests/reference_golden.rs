//! Regression protection for the reference PC (Ryzen 9 9900X3D, RTX 5080 16 GB, 32 GB, 4K 120 Hz):
//! the owner's saved profiles on release R03.12 must keep resolving to the same settings, game
//! arguments, launch script, live files, preset choices and runtime environment.
//!
//! `golden/reference.json` needs nothing but this crate. `golden/reference-env.json` runs the port's
//! own `order1886.py` (no game start) and so needs the project folder around this checkout; it is
//! skipped outside it (with `ORDER_ACCEPTANCE=1` that fails instead). `ORDER_GOLDEN_PORT` names another port
//! checkout than `versions/hw-port`.
//!
//! A failure means behaviour on the reference PC changed. Only after that change is approved,
//! rewrite the golden files with `ORDER_GOLDEN_BLESS=1`.

use std::{
    fs,
    io::Write,
    path::{Path, PathBuf},
    process::{Command, Stdio},
    sync::atomic::{AtomicU32, Ordering},
};

use order_settings::{
    Install, Machine, Map, PRESET_IDS, Profiles, arguments, build_preset, check, effective, engine_rate,
    graphics, live_files, patched_script, start_arguments,
};
use serde_json::{Value, json};

const RELEASE: &str = "R03.12-motion-blur-dof";
const REFERENCE_PROJECT: &str = r"C:\Port";
const SCRIPT: &str = include_str!("golden/Play-R03.12-motion-blur-dof.cmd");
const STORE: &str = include_str!("golden/order-settings.json");
/// The words of R03.12's `order1886.py` that the launcher's rules look for.
const DECLARED: &str = include_str!("golden/declared.txt");

/// What a test checks against is not there: it passes, saying so. An acceptance run
/// (`ORDER_ACCEPTANCE=1`) checks everything, so there it fails.
fn skip(what: &str) {
    assert!(std::env::var_os("ORDER_ACCEPTANCE").is_none_or(|value| value != "1"), "ORDER_ACCEPTANCE=1: {what}");
    eprintln!("skipped: {what}");
}

fn golden(name: &str) -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("tests").join("golden").join(name)
}

/// The reference PC as `launcher/src-tauri/src/order.rs` `machine()` reports it.
fn reference() -> Machine {
    Machine {
        gpu: "NVIDIA GeForce RTX 5080".into(),
        nvidia: true,
        arch: "blackwell".into(),
        vram_mib: 15977,
        display_w: 3840,
        display_h: 2160,
        refresh_hz: 120,
        ram_mib: 31232,
        ram_free_mib: 20480,
        threads: 24,
        // Not part of the guarded description; `launch_golden.rs` covers them.
        physical_cores: None,
        commit_free_mib: None,
        driver: None,
        nvidia_cards: Vec::new(),
    }
}

/// What `Install::read` finds in R03.12 on the reference PC.
fn installed() -> Install {
    Install { python: DECLARED.into(), dlss: true, neural: true, warp: true, blur: true, sr_dof: true, warp_displaced: false, mfg_unlocker: false, card: None, community_nr: false, int8_preset: None }
}

/// A fresh folder for each call: the tests run in parallel.
fn scratch(name: &str) -> PathBuf {
    static NEXT: AtomicU32 = AtomicU32::new(0);
    let folder = Path::new(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("golden-{name}-{}-{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
    let _ = fs::remove_dir_all(&folder);
    fs::create_dir_all(&folder).expect("scratch folder");
    folder
}

fn profiles() -> Profiles {
    let store = scratch("store").join("order-settings.json");
    fs::write(&store, STORE).expect("store");
    let found = Profiles::load(&store);
    fs::remove_dir_all(store.parent().expect("folder")).expect("scratch");
    found
}

/// Default (the release's script alone) and every saved profile.
fn every_profile() -> Vec<(String, Map)> {
    let found = profiles();
    found
        .names()
        .into_iter()
        .map(|name| {
            let values = found.profiles.get(&name).cloned().unwrap_or_default();
            (name, values)
        })
        .collect()
}

fn resolve(changed: &Map, install: &Install) -> Value {
    let machine = reference();
    let values = effective(SCRIPT, changed);
    let checked = check(SCRIPT, changed, install);
    let (sent, extra) = start_arguments(SCRIPT, changed, install);
    // As `order_start`: the release's own script, or a patched copy when anything differs.
    let release = Path::new(REFERENCE_PROJECT).join("releases").join(RELEASE);
    let script = if extra.is_empty() {
        SCRIPT.to_owned()
    } else {
        patched_script(SCRIPT, &release, &extra).expect("patched script")
    };
    let line = script.lines().find(|line| line.contains("order1886.py\"")).expect("game line");
    let engine = engine_rate(SCRIPT, &extra);
    let state = scratch("live");
    let [tuning, settings] = live_files(SCRIPT, &sent, engine, &state).expect("live files");
    let lines = |path: PathBuf| -> Vec<String> {
        fs::read_to_string(path).expect("live file").lines().map(str::to_owned).collect()
    };
    let (tuning, settings) = (lines(tuning), lines(settings));
    fs::remove_dir_all(&state).expect("scratch");
    let rules: serde_json::Map<String, Value> = checked
        .rules
        .iter()
        .filter(|(_, rule)| rule.locked || rule.value.is_some() || !rule.blocked.is_empty())
        .map(|(key, rule)| {
            let blocked: Vec<&String> = rule.blocked.keys().collect();
            (key.clone(), json!({ "locked": rule.locked, "value": rule.value, "blocked": blocked }))
        })
        .collect();
    json!({
        "changes": changed,
        "rows": values.rows,
        "own": values.own,
        "rules": rules,
        "sent": sent,
        "picture": format!("{:?}", checked.picture),
        "extra_arguments": extra,
        "game_arguments": arguments(line),
        "engine_rate": engine,
        "live_settings": settings,
        "live_tuning": tuning,
        "active_preset": graphics(SCRIPT, changed, install, &machine).active,
    })
}

fn pure() -> Value {
    let install = installed();
    let found = profiles();
    let resolved: serde_json::Map<String, Value> = every_profile()
        .into_iter()
        .map(|(name, changed)| (name, resolve(&changed, &install)))
        .collect();
    let presets: serde_json::Map<String, Value> = PRESET_IDS
        .iter()
        .filter(|id| **id != "custom")
        .map(|id| {
            let map = build_preset(id, SCRIPT, &found.values(), &install, &reference()).expect("preset");
            ((*id).to_owned(), json!(map))
        })
        .collect();
    let play: Vec<String> = {
        let extra = start_arguments(SCRIPT, &found.values(), &install).1;
        let release = Path::new(REFERENCE_PROJECT).join("releases").join(RELEASE);
        patched_script(SCRIPT, &release, &extra).expect("patched script").lines().map(str::to_owned).collect()
    };
    json!({
        "release": RELEASE,
        "machine": reference(),
        "active_profile": found.active,
        "active_play_cmd": play,
        "profiles": resolved,
        "presets_beside_active_profile": presets,
    })
}

/// Where two results differ, as paths.
fn differences(at: &str, old: &Value, new: &Value, out: &mut Vec<String>) {
    match (old, new) {
        (Value::Object(a), Value::Object(b)) => {
            let keys: std::collections::BTreeSet<&String> = a.keys().chain(b.keys()).collect();
            for key in keys {
                let null = Value::Null;
                differences(&format!("{at}/{key}"), a.get(key).unwrap_or(&null), b.get(key).unwrap_or(&null), out);
            }
        }
        _ if old != new => out.push(format!("{at}: golden {old} now {new}")),
        _ => {}
    }
}

/// Mash assist is newer than the reference: at its default (Off) it changes nothing.
fn drop_new_defaults(value: &mut Value) {
    match value {
        Value::Object(map) => {
            map.retain(|key, v| !(key == "mash_assist" && v == "1" || key == "bar_fill" && v == "0"));
            map.values_mut().for_each(drop_new_defaults);
        }
        Value::Array(list) => {
            list.retain(|v| !matches!(v.as_str(), Some("mash_assist 1" | "mash_assist=1" | "bar_fill 0" | "bar_fill=0")));
            list.iter_mut().for_each(drop_new_defaults);
        }
        _ => {}
    }
}

fn compare(name: &str, now: &Value) {
    let mut now = now.clone();
    drop_new_defaults(&mut now);
    let now = &now;
    let path = golden(name);
    if std::env::var_os("ORDER_GOLDEN_BLESS").is_some() {
        let text = serde_json::to_string_pretty(now).expect("json") + "\n";
        fs::write(&path, text).expect("write golden");
        return;
    }
    let text = fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    let old: Value = serde_json::from_str(&text).expect("golden json");
    let mut changed = Vec::new();
    differences("", &old, now, &mut changed);
    assert!(changed.is_empty(), "{name}: behaviour on the reference PC changed:\n{}", changed.join("\n"));
}

#[test]
fn stored_profiles_survive_loading() {
    // A schema change must not silently drop or rewrite what the owner saved.
    let raw: Value = serde_json::from_str(STORE).expect("store json");
    let found = profiles();
    assert_eq!(raw["active"], json!(found.active));
    assert_eq!(raw["profiles"], json!(found.profiles));
}

#[test]
fn reference_pc_resolves_as_before() {
    compare("reference.json", &pure());
}

/// The project folder this checkout sits in, if it does.
fn project() -> Option<PathBuf> {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .find(|dir| dir.join("releases").is_dir() && dir.join("engineering").is_dir())
        .map(Path::to_owned)
}

#[test]
fn the_installed_release_matches_the_fixture() {
    let Some(project) = project() else {
        skip("no project folder around this checkout");
        return;
    };
    let release = project.join("releases").join(RELEASE);
    let script = fs::read_to_string(release.join(format!("Play-{RELEASE}.cmd"))).expect("release script");
    assert_eq!(script, SCRIPT, "the installed release script is not the fixture's");
    let real = Install::read(&release, &script);
    let fixture = installed();
    assert_eq!(
        (real.dlss, real.neural, real.warp, real.blur, real.sr_dof),
        (fixture.dlss, fixture.neural, fixture.warp, fixture.blur, fixture.sr_dof),
        "(dlss, neural, warp, blur, sr_dof) found in the installed release"
    );
    for (name, changed) in every_profile() {
        assert_eq!(start_arguments(&script, &changed, &real), start_arguments(SCRIPT, &changed, &fixture), "{name}");
    }
}

/// The variables the release's script sets, with `%VAR%` filled in.
fn script_environment(release: &Path) -> Map {
    let project = release.ancestors().nth(2).expect("project");
    let mut env = Map::new();
    env.insert("REPO".into(), release.display().to_string());
    env.insert("PROJECT".into(), project.display().to_string());
    for line in SCRIPT.lines() {
        let Some((key, value)) =
            line.trim().strip_prefix("set \"").and_then(|l| l.strip_suffix('"')).and_then(|l| l.split_once('='))
        else {
            continue;
        };
        if ["REPO", "PROJECT"].contains(&key) || key == "RESULT" {
            continue;
        }
        let value = fill(value, &env);
        env.insert(key.to_owned(), value);
    }
    env
}

fn fill(text: &str, env: &Map) -> String {
    env.iter().fold(text.to_owned(), |text, (key, value)| text.replace(&format!("%{key}%"), value))
}

#[test]
fn reference_pc_runtime_environment_is_as_before() {
    let Some(project) = project() else {
        skip("no project folder around this checkout");
        return;
    };
    let python = project.join("engineering").join("tools").join("python").join("Scripts").join("python.exe");
    let port = std::env::var_os("ORDER_GOLDEN_PORT")
        .map_or_else(|| project.join("versions").join("hw-port"), PathBuf::from);
    let release = project.join("releases").join(RELEASE);
    let changed = profiles().values();
    let extra = start_arguments(SCRIPT, &changed, &installed()).1;
    let script = patched_script(SCRIPT, &release, &extra).expect("patched script");
    let line = script.lines().find(|line| line.contains("order1886.py\"")).expect("game line");
    let variables = script_environment(&release);
    let argv: Vec<String> = fill(line.split_once("order1886.py\"").expect("arguments").1, &variables)
        .split_whitespace()
        .map(|word| word.trim_matches('"').to_owned())
        .collect();
    let state = scratch("env");
    // What `order_start` adds for the runtime; the folders here stand in for the real ones.
    let mut inherited = variables;
    for (key, value) in [
        ("ORDER1886_MENU_DLL", r"<LAUNCHER>\order_menu.dll"),
        ("ORDER1886_MENU_STORE", r"<LAUNCHER>\order-settings.json"),
        ("ORDER1886_MENU_SCRIPT", r"<RELEASE>\Play.cmd"),
    ] {
        inherited.insert(key.into(), value.into());
    }
    let request = json!({
        "port": port, "state": state, "argv": argv, "inherited": inherited,
    });
    let mut child = Command::new(&python)
        .args(["-I", "-B"])
        .arg(golden("runtime_env.py"))
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap_or_else(|e| panic!("{}: {e}", python.display()));
    child.stdin.take().expect("stdin").write_all(request.to_string().as_bytes()).expect("request");
    let output = child.wait_with_output().expect("python");
    assert!(output.status.success(), "{}", String::from_utf8_lossy(&output.stderr));
    let answer: Value = serde_json::from_slice(&output.stdout).expect("answer");
    fs::remove_dir_all(&state).expect("scratch");
    compare("reference-env.json", &answer);
}
