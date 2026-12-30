//! Every PC of `engineering/MULTI-HARDWARE/HARDWARE-PROFILES.json` through the launcher's path:
//! adapters, profile, `machine`, recommendation. The results are kept in
//! `golden/hardware-profiles.json` (`ORDER_GOLDEN_BLESS=1` rewrites it; review the diff). They
//! describe what the resolver decides, not what any of those PCs does. Skipped outside the
//! project folder; with `ORDER_ACCEPTANCE=1` that fails instead.

use std::{fs, path::Path};

use order_settings::{
    Display, Fact, Gpu, HardwareProfile, Install, Map, VulkanDevice, assess, hex, machine, select_adapter,
};
use serde::Deserialize;
use serde_json::{Value, json};

const SCRIPT: &str = include_str!("golden/Play-R03.12-motion-blur-dof.cmd");
const DECLARED: &str = include_str!("golden/declared.txt");

/// What a test checks against is not there: it passes, saying so. An acceptance run
/// (`ORDER_ACCEPTANCE=1`) checks everything, so there it fails.
fn skip(what: &str) {
    assert!(std::env::var_os("ORDER_ACCEPTANCE").is_none_or(|value| value != "1"), "ORDER_ACCEPTANCE=1: {what}");
    eprintln!("skipped: {what}");
}

#[derive(Deserialize)]
struct Adapter {
    name: String,
    vendor_id: u32,
    device_id: u32,
    vram_mib: u64,
    #[serde(rename = "type")]
    kind: u32,
}

#[derive(Deserialize)]
struct Case {
    id: String,
    case: String,
    gpu: String,
    arch: String,
    vram_mib: u64,
    ram_mib: u64,
    #[serde(default)]
    ram_free_mib: Option<u64>,
    #[serde(default)]
    commit_free_mib: Option<u64>,
    cpu_cores: Option<u32>,
    cpu_threads: Option<u32>,
    display: Option<(u32, u32, u32)>,
    #[serde(default)]
    missing: Vec<String>,
    #[serde(default)]
    changes: Map,
    /// Adapters beside the NVIDIA card; Windows lists them first.
    #[serde(default)]
    adapters: Vec<Adapter>,
}

#[derive(Deserialize)]
struct Matrix {
    profiles: Vec<Case>,
}

fn profile(case: &Case) -> HardwareProfile {
    let bytes = |mib: u64| (mib > 0).then_some(mib << 20);
    let fact = |value: Option<u64>| Fact::or_unknown(value, "fixture", "not reported");
    let mut cards = Vec::new();
    for other in &case.adapters {
        cards.push(Adapter {
            name: other.name.clone(), vendor_id: other.vendor_id, device_id: other.device_id,
            vram_mib: other.vram_mib, kind: other.kind,
        });
    }
    if !case.gpu.is_empty() {
        cards.push(Adapter { name: case.gpu.clone(), vendor_id: 0x10de, device_id: 1, vram_mib: case.vram_mib, kind: 2 });
    }
    let (mut windows, mut vulkan) = (Vec::new(), Vec::new());
    for (index, card) in cards.iter().enumerate() {
        let id = [index as u8 + 1; 8];
        let nvidia = card.vendor_id == 0x10de;
        windows.push(Gpu {
            name: Fact::known(card.name.clone(), "fixture"),
            vendor_id: Fact::known(card.vendor_id, "fixture"),
            device_id: Fact::known(card.device_id, "fixture"),
            adapter_luid: Fact::known(hex(&id), "fixture"),
            architecture: Fact::known(if nvidia { case.arch.clone() } else { "unknown".into() }, "fixture"),
            dedicated_bytes: fact(bytes(card.vram_mib)),
            ..Gpu::default()
        });
        vulkan.push(VulkanDevice {
            vendor_id: card.vendor_id, device_id: card.device_id, device_type: card.kind,
            api_version: (1 << 22) | (3 << 12), uuid: [index as u8 + 1; 16], luid: Some(id),
            local_heap: card.vram_mib << 20, extensions: Vec::new(),
        });
    }
    let mut found = HardwareProfile::default();
    (found.gpu, found.adapters, found.selection) = select_adapter(windows, &vulkan);
    found.cpu.physical_cores = Fact::or_unknown(case.cpu_cores, "fixture", "not reported");
    found.cpu.logical_processors = Fact::or_unknown(case.cpu_threads, "fixture", "not reported");
    found.memory.installed = fact(bytes(case.ram_mib));
    found.memory.available = fact(bytes(case.ram_free_mib.unwrap_or(case.ram_mib * 6 / 10)));
    found.memory.commit_available = fact(case.commit_free_mib.map(|mib| mib << 20));
    found.display = case.display.map(|(width, height, hz)| Display {
        width, height, refresh_hz: Fact::known(hz, "fixture"), ..Display::default()
    });
    found
}

#[test]
fn every_profile_resolves_as_recorded() {
    let Some(project) = Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .find(|dir| dir.join("releases").is_dir() && dir.join("engineering").is_dir())
    else {
        skip("no project folder around this checkout");
        return;
    };
    let file = project.join("engineering").join("MULTI-HARDWARE").join("HARDWARE-PROFILES.json");
    let text = fs::read_to_string(&file).unwrap_or_else(|e| panic!("{}: {e}", file.display()));
    let matrix: Matrix = serde_json::from_str(&text).unwrap();
    // The mandatory rows of the assignment.
    for number in 1..=24 {
        assert!(matrix.profiles.iter().any(|case| case.id == format!("H{number:02}")), "H{number:02}");
    }

    let mut all = serde_json::Map::new();
    for case in &matrix.profiles {
        let install = Install {
            python: DECLARED.into(),
            dlss: !case.missing.iter().any(|m| m == "dlss"),
            neural: !case.missing.iter().any(|m| m == "neural"),
            warp: !case.missing.iter().any(|m| m == "warp"),
            blur: true,
            sr_dof: true,
            warp_displaced: false, mfg_unlocker: false,
            card: None,
            community_nr: false,
            int8_preset: None,
        };
        let pc = machine(&profile(case), false);
        assert_eq!(pc.gpu, case.gpu, "{}: the NVIDIA card is the render adapter", case.id);
        let found = assess(SCRIPT, &case.changes, &install, &pc);
        // A recommendation is one the PC is offered, and a cost alone removes no control.
        assert!(found.offered.contains(&found.recommended), "{}", case.id);
        assert!(found.offered.len() >= 5, "{}", case.id);
        let mut value = serde_json::to_value(&found).unwrap();
        value["case"] = json!(case.case);
        all.insert(case.id.clone(), value);
    }
    assert_eq!(all["H20"]["recommended"], "balanced");
    assert_eq!(all["H20"]["unavailable"], json!({}));

    let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests").join("golden").join("hardware-profiles.json");
    let now = Value::Object(all);
    if std::env::var_os("ORDER_GOLDEN_BLESS").is_some() {
        fs::write(&path, serde_json::to_string_pretty(&now).unwrap() + "\n").unwrap();
        return;
    }
    let text = fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    let old: Value = serde_json::from_str(&text).unwrap();
    for (id, found) in now.as_object().unwrap() {
        assert_eq!(&old[id], found, "the result for {id} changed");
    }
    assert_eq!(old, now);
}
