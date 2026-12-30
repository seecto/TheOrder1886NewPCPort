//! Regression protection for what the launcher does with the reference PC and the owner's saved
//! profiles: the PC it describes to the presets and the script, arguments and variables of a start.
//! `ORDER_GOLDEN_BLESS=1` rewrites `golden/reference-start.json`, only after an approved change.

use std::{collections::BTreeMap, fs, path::{Path, PathBuf}};

use order_settings::{
    Display, Fact, HardwareProfile, Install, Launch, Map, Profiles, launch_plan, live_files, machine, pinned_adapter,
    start_environment, use_managed, Managed,
};
use serde_json::{Value, json};

const RELEASE: &str = "R03.12-motion-blur-dof";
const PROJECT: &str = r"C:\Port";
const SCRIPT: &str = include_str!("golden/Play-R03.12-motion-blur-dof.cmd");
const STORE: &str = include_str!("golden/order-settings.json");
const DECLARED: &str = include_str!("golden/declared.txt");

/// This PC's Windows answers (REFERENCE-PC-BASELINE.md).
fn reference() -> HardwareProfile {
    let mut found = HardwareProfile::default();
    found.gpu.name = Fact::known("NVIDIA GeForce RTX 5080".into(), "test");
    found.gpu.vendor_id = Fact::known(0x10de, "test");
    found.gpu.architecture = Fact::known("blackwell".into(), "test");
    found.gpu.dedicated_bytes = Fact::known(15977 << 20, "test");
    found.cpu.logical_processors = Fact::known(24, "test");
    found.cpu.physical_cores = Fact::known(12, "test");
    found.memory.installed = Fact::known(31652 << 20, "test");
    found.memory.available = Fact::known(20500 << 20, "test");
    found.display = Some(Display { width: 3840, height: 2160, refresh_hz: Fact::known(120, "test"), ..Display::default() });
    found
}

fn install() -> Install {
    Install { python: DECLARED.into(), dlss: true, neural: true, warp: true, blur: true, sr_dof: true, warp_displaced: false, mfg_unlocker: false, card: None, community_nr: false, int8_preset: None }
}

#[test]
fn the_reference_pc_is_described_as_before() {
    let found = machine(&reference(), false);
    assert_eq!(
        serde_json::to_value(&found).unwrap(),
        json!({ "gpu": "NVIDIA GeForce RTX 5080", "nvidia": true, "arch": "blackwell", "vram_mib": 15977,
            "display_w": 3840, "display_h": 2160, "refresh_hz": 120, "ram_mib": 31232, "ram_free_mib": 20480,
            "threads": 24, "physical_cores": 12 })
    );
    // A running game holds the memory its own settings are compared with.
    assert_eq!(machine(&reference(), true).ram_free_mib, 31232);
    let unknown = machine(&HardwareProfile::default(), false);
    assert_eq!((unknown.vram_mib, unknown.display_w, unknown.refresh_hz, unknown.ram_mib), (0, 0, 0, 0));
}

#[test]
fn the_processor_and_commit_figures_change_no_preset_on_the_reference_pc() {
    let full = machine(&reference(), false);
    // What `reference_golden.rs` guards: the description without the newer fields.
    let guarded = order_settings::Machine { physical_cores: None, commit_free_mib: None, ..full.clone() };
    for id in order_settings::PRESET_IDS.into_iter().filter(|id| *id != "custom") {
        let of = |pc| order_settings::build_preset(id, SCRIPT, &Map::new(), &install(), pc);
        assert_eq!(of(&full), of(&guarded), "{id}");
    }
    assert!(order_settings::graphics(SCRIPT, &Map::new(), &install(), &full).warnings.is_empty());
    // The owner's active profile runs as saved, and nothing is warned of.
    let stored: serde_json::Value = serde_json::from_str(STORE).unwrap();
    let mine: Map = serde_json::from_value(stored["profiles"]["myprofile"].clone()).unwrap();
    let found = order_settings::graphics(SCRIPT, &mine, &install(), &full);
    assert_eq!((found.overrides.len(), found.warnings.len()), (0, 0), "{:?}", found.overrides);
    assert_eq!((found.active, found.recommended), ("custom", "balanced"));
}

#[test]
fn the_reference_pc_starts_as_before() {
    let scratch = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("launch-{}", std::process::id()));
    let _ = fs::remove_dir_all(&scratch);
    fs::create_dir_all(&scratch).unwrap();
    let store = scratch.join("order-settings.json");
    fs::write(&store, STORE).unwrap();
    let profiles = Profiles::load(&store);
    let release = Path::new(PROJECT).join("releases").join(RELEASE);
    let script = release.join(format!("Play-{RELEASE}.cmd"));
    let patched = Path::new(PROJECT).join("tmp").join("order-graphics").join("play.cmd");
    let install = install();
    // The owner chose only a data folder.
    let folders = BTreeMap::from([("dataDir".to_owned(), Path::new(PROJECT).join("saves-all-chapters"))]);
    let launcher = Path::new(PROJECT).join("dist-order");
    let menu = [launcher.join("order_menu.dll"), launcher.join("order-settings.json"), script.clone()];

    // One discrete card: no card is named, also by a release that takes the name.
    let pc = reference();
    let mut all = serde_json::Map::new();
    for name in profiles.names() {
        let changed: Map = profiles.profiles.get(&name).cloned().unwrap_or_default();
        for prepare in [false, true] {
            let plan = launch_plan(&Launch {
                release: RELEASE, text: SCRIPT, folder: &release, script: &script, patched: &patched,
                changed: &changed, install: &install, prepare,
            })
            .unwrap();
            let live = live_files(SCRIPT, &plan.sent, plan.engine, &scratch).unwrap();
            let adapter = pinned_adapter(&pc, &install);
            let environment: BTreeMap<&str, String> = start_environment(&folders, Some(live), Some(menu.clone()), adapter)
                .into_iter()
                .map(|(key, value)| (key, value.to_string_lossy().replace(&scratch.display().to_string(), "<STATE>")))
                .collect();
            let content: Option<Vec<&str>> = plan.content.as_deref().map(|text| text.lines().collect());
            all.insert(
                format!("{name}{}", if prepare { " (prepare)" } else { "" }),
                json!({ "run": plan.run.display().to_string(), "content": content, "arguments": plan.extra,
                    "engine_rate": plan.engine, "environment": environment }),
            );
        }
    }
    fs::remove_dir_all(&scratch).unwrap();
    compare(&Value::Object(all));
}

fn compare(now: &Value) {
    let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests").join("golden").join("reference-start.json");
    if std::env::var_os("ORDER_GOLDEN_BLESS").is_some() {
        fs::write(&path, serde_json::to_string_pretty(now).unwrap() + "\n").unwrap();
        return;
    }
    let text = fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    let old: Value = serde_json::from_str(&text).unwrap();
    for (name, start) in now.as_object().unwrap() {
        assert_eq!(&old[name], start, "the start of {name} on the reference PC changed");
    }
    assert_eq!(&old, now);
}

#[test]
fn a_release_that_cannot_start_is_refused() {
    let release = Path::new("R");
    let changed = Map::new();
    let refused = |install: &Install, prepare: bool| {
        launch_plan(&Launch {
            release: "R", text: SCRIPT, folder: release, script: release, patched: release,
            changed: &changed, install, prepare,
        })
        .err()
    };
    assert_eq!(refused(&Install::default(), false).unwrap(), "R has no order1886.py to start.");
    let old = Install { python: "'--frame-rate'".into(), ..install() };
    assert_eq!(refused(&old, true).unwrap(), "R cannot prepare shaders; choose a newer release.");
    // Without changes the release's own script runs.
    let plain = launch_plan(&Launch {
        release: "R", text: SCRIPT, folder: release, script: release, patched: Path::new("P"),
        changed: &changed, install: &install(), prepare: false,
    })
    .unwrap();
    assert!(plain.content.is_none() == plain.extra.is_empty());
    assert!(start_environment(&BTreeMap::new(), None, None, None).is_empty());
    // A second card is named only to a release that declares it takes the name.
    let mut two = reference();
    two.selection.pin_uuid = Some("ab".repeat(16));
    assert_eq!(pinned_adapter(&two, &install()), None);
    let takes = Install { python: "ORDER1886_GPU_UUID".into(), ..install() };
    let uuid = pinned_adapter(&two, &takes).unwrap();
    assert_eq!(start_environment(&BTreeMap::new(), None, None, Some(uuid)), [("ORDER1886_GPU_UUID", "ab".repeat(16).into())]);
}

#[test]
fn a_chosen_runtime_reaches_the_start_and_no_choice_changes_nothing() {
    let changed = Map::new();
    let install = install();
    let release = Path::new(PROJECT).join("releases").join(RELEASE);
    let script = release.join(format!("Play-{RELEASE}.cmd"));
    let patched = Path::new(PROJECT).join("tmp").join("play.cmd");
    let start = Launch {
        release: RELEASE, text: SCRIPT, folder: &release, script: &script, patched: &patched,
        changed: &changed, install: &install, prepare: false,
    };
    let plain = launch_plan(&start).unwrap();
    let none = use_managed(launch_plan(&start).unwrap(), &start, &Managed::default()).unwrap();
    assert_eq!((&none.run, &none.content, &none.extra), (&plain.run, &plain.content, &plain.extra));
    assert!(Managed::default().environment().is_empty());
    // The script sets its own neural folder: the temporary copy names the chosen one instead.
    let managed = Managed { neural: Some(PathBuf::from(r"C:\L 100%\runtimes\nr")), ..Managed::default() };
    let chosen = use_managed(launch_plan(&start).unwrap(), &start, &managed).unwrap();
    assert_eq!(chosen.run, patched);
    let content = chosen.content.unwrap();
    assert!(content.contains(r#"set "ORDER1886_NR_DIR=C:\L 100%%\runtimes\nr""#), "{content}");
    assert_eq!(content.matches("ORDER1886_NR_DIR=").count(), 1);
    assert_eq!(managed.environment(), [("ORDER1886_NR_DIR", r"C:\L 100%\runtimes\nr".into())]);
}
