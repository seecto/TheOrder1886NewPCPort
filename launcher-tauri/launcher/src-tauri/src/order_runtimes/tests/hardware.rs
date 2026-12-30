//! Every catalogued runtime against simulated PCs: those of
//! `engineering/MULTI-HARDWARE/HARDWARE-PROFILES.json` and more. For each PC: the line under each
//! runtime, whether it is greyed, whether it can be used, and the variables and arguments a start
//! then hands the port. The expectations are written out here, apart from the code they check.
//!
//! The port's side is its own code: its `order1886.py` is run up to the start of the runtime (no
//! game, no GPU), and its pins are read from `gpu/dlss_bridge`. Tests that need the project folder
//! or the port's new files are skipped, with a line saying so, where those are not there; with
//! `ORDER_ACCEPTANCE=1` they fail instead.

use std::{
    collections::{BTreeMap, BTreeSet},
    process::{Command, Stdio},
};

use order_settings::{Install, Launch, Machine, Map, arguments, gpu_support, launch_plan, use_managed};
use serde_json::{Value, json};

use super::*;

const RELEASE_SCRIPT: &str = include_str!("../../../../../crates/order-settings/tests/golden/Play-R03.12-motion-blur-dof.cmd");
const DECLARED: &str = include_str!("../../../../../crates/order-settings/tests/golden/declared.txt");
const HELPER: &str = include_str!("../../../../../crates/order-settings/tests/golden/runtime_env.py");

/// What a test checks against is not there: it passes, saying so. An acceptance run
/// (`ORDER_ACCEPTANCE=1`) checks everything, so there it fails.
fn skip(what: &str) {
    assert!(std::env::var_os("ORDER_ACCEPTANCE").is_none_or(|value| value != "1"), "ORDER_ACCEPTANCE=1: {what}");
    eprintln!("skipped: {what}");
}

/// The reference release's script, with its own neural rendering folder naming one that is not
/// there: the real one holds a library on the reference PC only.
fn play() -> String {
    let lines = RELEASE_SCRIPT.lines().map(|line| {
        if line.starts_with("set \"ORDER1886_NR_DIR=") { "set \"ORDER1886_NR_DIR=X:\\none\"" } else { line }
    });
    lines.collect::<Vec<_>>().join("\r\n") + "\r\n"
}

/// A release that names every variable the launcher has.
fn takes_everything() -> String {
    format!("{DECLARED}\n'ORDER1886_DLSS_DIR' 'ORDER1886_NR_DIR' 'ORDER1886_WARP_DIR' 'ORDER1886_NR_COMPAT_DIR' \
             'ORDER1886_DLSS_INT8_DIR' 'ORDER1886_DLSS_INT8_MODE' 'ORDER1886_MFG_UNLOCKER_DIR'")
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Gen {
    /// RTX 20 and 30.
    Older,
    Forty,
    Fifty,
    /// RTX 60 and later.
    Newer,
    NoRtx,
    /// No card reported.
    Unknown,
}

#[derive(Clone)]
struct Pc {
    id: String,
    machine: Machine,
    gen_: Gen,
    old_driver: bool,
}

fn pc(id: &str, gpu: &str, arch: &str, driver: Option<&str>, gen_: Gen) -> Pc {
    let machine = Machine {
        gpu: gpu.into(),
        nvidia: gpu.starts_with("NVIDIA"),
        arch: arch.into(),
        driver: driver.map(Into::into),
        ..Machine::default()
    };
    let old_driver = driver.is_some_and(|d| d.parse::<f64>().is_ok_and(|d| d < 610.88));
    Pc { id: id.into(), machine, gen_, old_driver }
}

fn project() -> Option<PathBuf> {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .find(|dir| dir.join("releases").is_dir() && dir.join("engineering").is_dir())
        .map(Path::to_owned)
}

/// The assignment's profiles (where the project folder is there) and the cases they lack.
fn pcs() -> Vec<Pc> {
    let mut found = vec![
        pc("RTX20", "NVIDIA GeForce RTX 2070", "turing", Some("621.14"), Gen::Older),
        pc("RTX30", "NVIDIA GeForce RTX 3080", "ampere", Some("621.14"), Gen::Older),
        pc("RTX40", "NVIDIA GeForce RTX 4090", "ada", Some("610.88"), Gen::Forty),
        pc("RTX50-reference", "NVIDIA GeForce RTX 5080", "blackwell", Some("621.14"), Gen::Fifty),
        pc("GTX16", "NVIDIA GeForce GTX 1660", "turing", Some("621.14"), Gen::NoRtx),
        pc("GTX10", "NVIDIA GeForce GTX 1080 Ti", "unknown", Some("560.94"), Gen::NoRtx),
        pc("AMD", "AMD Radeon RX 7900 XTX", "unknown", None, Gen::NoRtx),
        pc("Intel", "Intel(R) Arc(TM) B580 Graphics", "unknown", None, Gen::NoRtx),
        pc("newer", "NVIDIA GeForce RTX 6090", "unknown", Some("700.00"), Gen::Newer),
        pc("none", "", "unknown", None, Gen::Unknown),
        pc("RTX20-old-driver", "NVIDIA GeForce RTX 2060", "turing", Some("606.00"), Gen::Older),
        pc("RTX30-old-driver", "NVIDIA GeForce RTX 3060", "ampere", Some("610.62"), Gen::Older),
        pc("RTX40-old-driver", "NVIDIA GeForce RTX 4070", "ada", Some("591.44"), Gen::Forty),
        pc("RTX50-old-driver", "NVIDIA GeForce RTX 5070", "blackwell", Some("591.44"), Gen::Fifty),
    ];
    let file = project().map(|p| p.join("engineering").join("MULTI-HARDWARE").join("HARDWARE-PROFILES.json"));
    let Some(text) = file.and_then(|file| fs::read_to_string(file).ok()) else {
        skip("no HARDWARE-PROFILES.json around this checkout");
        return found;
    };
    let matrix: Value = serde_json::from_str(&text).unwrap();
    let profiles = matrix["profiles"].as_array().unwrap();
    for number in 1..=24 {
        assert!(profiles.iter().any(|case| case["id"] == format!("H{number:02}")), "H{number:02}");
    }
    for case in profiles {
        let (gpu, arch) = (case["gpu"].as_str().unwrap(), case["arch"].as_str().unwrap());
        let gen_ = if gpu.is_empty() {
            Gen::Unknown
        } else if !gpu.contains("RTX") {
            Gen::NoRtx
        } else {
            match arch {
                "turing" | "ampere" => Gen::Older,
                "ada" => Gen::Forty,
                "blackwell" => Gen::Fifty,
                _ => Gen::Newer,
            }
        };
        found.push(pc(case["id"].as_str().unwrap(), gpu, arch, None, gen_));
    }
    found
}

/// What the launcher's `card()` gives the rules.
fn card(pc: &Pc) -> Option<GpuSupport> {
    (!pc.machine.gpu.is_empty()).then(|| gpu_support(&pc.machine))
}

/// The catalogue with a small stand-in for each file: the same ids, folders, names, publishers and
/// purposes.
fn stand_ins() -> Manifest {
    let mut found = order_settings::manifest().clone();
    for component in &mut found.components {
        component.archive = None;
        for file in &mut component.files {
            (file.sha256, file.size, file.member) = (format!("{:x}", Sha256::digest(&file.name)), None, None);
            file.url = Some(format!("https://example.invalid/{}", file.name));
        }
    }
    found
}

fn publisher(path: &Path) -> Result<String, String> {
    let intel = path.file_name().is_some_and(|name| name.to_string_lossy().starts_with("libx"));
    Ok(if intel { "Intel Corporation" } else { "NVIDIA Corporation" }.into())
}

/// A store holding every component, and a release folder that brings only DLSS.
struct Installed {
    fixture: Fixture,
    manifest: Manifest,
    release: PathBuf,
}

impl Installed {
    fn new() -> Self {
        let fixture = Fixture::new();
        let manifest = stand_ins();
        let store = Store { root: fixture.root.clone(), manifest: &manifest, signer: publisher };
        for component in &manifest.components {
            let files: Vec<PathBuf> = component
                .files
                .iter()
                .enumerate()
                .map(|(index, file)| {
                    let path = fixture.owner.join(format!("{}-{index}", component.id));
                    fs::write(&path, &file.name).unwrap();
                    path
                })
                .collect();
            store.import(&component.id, &files).unwrap();
        }
        let release = fixture.owner.join("release");
        fs::create_dir_all(release.join("out")).unwrap();
        for file in ["nvngx_dlss.dll", "order1886_dlss.dll"] {
            fs::write(release.join("out").join(file), "x").unwrap();
        }
        Self { fixture, manifest, release }
    }

    fn store(&self) -> Store<'_> {
        Store { root: self.fixture.root.clone(), manifest: &self.manifest, signer: publisher }
    }

    fn view(&self, python: &str, card: Option<GpuSupport>) -> Vec<Value> {
        let release = Release {
            id: "R9".into(),
            python: python.into(),
            card,
            files: Libraries::read(&self.release, &play()),
            included: Vec::new(),
        };
        serde_json::to_value(self.store().view(&release)).unwrap()["rows"].as_array().unwrap().clone()
    }

    fn choose(&self, ids: &[String]) {
        let active = Active {
            selected: self
                .manifest
                .components
                .iter()
                .filter(|c| ids.contains(&c.id))
                .map(|c| (c.id.clone(), c.version.clone()))
                .collect(),
            ..Active::default()
        };
        fs::write(self.fixture.root.join(Active::FILE), serde_json::to_vec(&active).unwrap()).unwrap();
    }

    fn folder(&self, id: &str) -> PathBuf {
        let component = self.manifest.components.iter().find(|c| c.id == id).unwrap();
        Managed::folder(&self.fixture.root, component, &component.version)
    }
}

/// The variables and the command line `order_start` makes of the choices, for a release whose
/// `order1886.py` reads `python`, with neural rendering and 2x frame generation asked for.
fn start(store: &Store, release: &Path, python: &str, card: Option<GpuSupport>) -> (BTreeMap<String, String>, String) {
    let asked = [("neural_rendering", "on"), ("frame_generation", "2x")];
    start_with(store, release, python, card, &asked)
}

fn start_with(
    store: &Store,
    release: &Path,
    python: &str,
    card: Option<GpuSupport>,
    asked_for: &[(&str, &str)],
) -> (BTreeMap<String, String>, String) {
    fs::write(release.join("order1886.py"), python).unwrap();
    let text = play();
    let (managed, _) = store.for_start(python);
    let managed = managed.for_card(card.as_ref()).0.keeping_warp(&text, python);
    let mut install = Install::read_managed(release, &text, &managed);
    install.card = card;
    let changed: Map = asked_for.iter().map(|&(k, v)| (k.to_owned(), v.to_owned())).collect();
    let asked = Launch {
        release: "R9",
        text: &text,
        folder: release,
        script: &release.join("Play-R9.cmd"),
        patched: &release.join("play.cmd"),
        changed: &changed,
        install: &install,
        prepare: false,
    };
    let plan = use_managed(launch_plan(&asked).unwrap(), &asked, &managed).unwrap();
    let managed = managed.for_script(plan.content.as_deref().unwrap_or(&text));
    let env = managed
        .environment()
        .into_iter()
        .map(|(name, value)| (name.to_owned(), value.to_string_lossy().into_owned()))
        .collect();
    (env, plan.content.unwrap_or(text))
}

fn game_argument<'a>(script: &'a str, name: &str) -> Option<&'a str> {
    let line = script.lines().find(|line| line.contains("order1886.py\"")).expect("game line");
    arguments(line).get(name).copied()
}

/// (greyed, offered for use, what the line says after the purpose), for a release that names every
/// variable and brings DLSS but no neural rendering library of its own.
fn expected(id: &str, pc: &Pc) -> (bool, bool, &'static str) {
    use Gen::*;
    const NEWER_20: &str = "Not supported on your GPU: needs RTX 20 or newer";
    const DRIVER: &str = "Not supported on your PC: needs NVIDIA driver 610.88 or newer";
    const UNUSED: &str = "Optional: not used by the game yet";
    let no = |need: &'static str, usable: bool| (true, usable, need);
    match (id, pc.gen_) {
        ("dlss" | "frame-warp", NoRtx) => no(NEWER_20, true),
        ("dlss" | "frame-warp", _) => (false, true, "Optional"),
        ("neural-rendering", Fifty) => (false, true, "Needed for your GPU"),
        ("neural-rendering", Newer | Unknown) => (false, true, "Optional"),
        ("neural-rendering", _) => no("Not supported on your GPU: needs RTX 50", true),
        ("ray-reconstruction" | "streamline", NoRtx) => no(NEWER_20, false),
        ("neural-rendering-opennr", Older | Forty) if pc.old_driver => no(DRIVER, true),
        ("neural-rendering-opennr", Older | Forty | Unknown) => (false, true, "Optional"),
        ("neural-rendering-opennr", _) => no("Not supported on your GPU: needs RTX 20-40", true),
        ("dlss-int8", Older | Unknown) => (false, true, "Optional"),
        ("dlss-int8", _) => no("Not supported on your GPU: needs RTX 20-30", true),
        ("mfg-unlocker", Forty | Unknown) => (false, true, "Optional"),
        ("mfg-unlocker", _) => no("Not supported on your GPU: needs RTX 40", true),
        ("ray-reconstruction" | "streamline" | "xess" | "sdl3", _) => (false, false, UNUSED),
        _ => panic!("{id}: no expectation"),
    }
}

/// What each runtime is for, as its line starts.
const PURPOSES: [(&str, &str); 10] = [
    ("dlss", "DLSS upscaling, DLAA and frame generation."),
    ("neural-rendering", "DLSS 5 neural rendering (NVIDIA-signed)."),
    ("frame-warp", "Reflex Frame Warp: lower input delay."),
    ("ray-reconstruction", "Less noise in reflections and lighting."),
    ("neural-rendering-opennr", "Neural rendering on RTX 20-40 (community, experimental)."),
    ("dlss-int8", "Makes DLSS presets M/L cheaper (community)."),
    ("mfg-unlocker", "Frame generation 3x and 4x on RTX 40 (community)."),
    ("streamline", "NVIDIA's frame generation and Reflex libraries."),
    ("xess", "Intel XeSS upscaling."),
    ("sdl3", "Window and controller support."),
];

/// The variables a start names once every runtime that can be used is in use.
fn variables(pc: &Pc) -> Vec<&'static str> {
    use Gen::*;
    // The MFG Unlocker is named only by a start that asks for 3x or 4x: see its own test.
    let (signed, warp, open, int8) = match pc.gen_ {
        Older => (false, true, !pc.old_driver, true),
        Forty => (false, true, !pc.old_driver, false),
        Fifty | Newer => (true, true, false, false),
        NoRtx => return Vec::new(),
        // Nothing is known, so nothing is held back and the port asks the driver.
        Unknown => (true, true, true, true),
    };
    let mut found = vec!["ORDER1886_DLSS_DIR"];
    for (wanted, name) in [(signed, "ORDER1886_NR_DIR"), (warp, "ORDER1886_WARP_DIR"),
        (open, "ORDER1886_NR_COMPAT_DIR"), (int8, "ORDER1886_DLSS_INT8_DIR"), (int8, "ORDER1886_DLSS_INT8_MODE")]
    {
        if wanted {
            found.push(name);
        }
    }
    found
}

fn component_of(variable: &str) -> &'static str {
    match variable {
        "ORDER1886_DLSS_DIR" => "dlss",
        "ORDER1886_NR_DIR" => "neural-rendering",
        "ORDER1886_WARP_DIR" => "frame-warp",
        "ORDER1886_NR_COMPAT_DIR" => "neural-rendering-opennr",
        "ORDER1886_DLSS_INT8_DIR" => "dlss-int8",
        "ORDER1886_MFG_UNLOCKER_DIR" => "mfg-unlocker",
        other => panic!("{other}"),
    }
}

#[test]
fn every_simulated_pc_is_told_and_handed_what_it_can_use() {
    let installed = Installed::new();
    let python = takes_everything();
    let pcs = pcs();
    let (mut lines, mut starts) = (0, 0);
    for pc in &pcs {
        let card = card(pc);
        installed.choose(&[]);
        let rows = installed.view(&python, card);
        assert_eq!(rows.len(), PURPOSES.len(), "{}", pc.id);
        let mut usable_here = Vec::new();
        for (row, (id, purpose)) in rows.iter().zip(PURPOSES) {
            let at = format!("{} {id}", pc.id);
            let (greyed, usable, word) = expected(id, pc);
            assert_eq!(row["id"], id, "{at}");
            assert_eq!(row["line"], format!("{purpose} {word}."), "{at}");
            assert_eq!(row["unsupported"], greyed, "{at}");
            assert_eq!(row["usable"], usable, "{at}");
            // Greyed or not, it can be downloaded.
            assert_eq!(row["downloadable"], true, "{at}");
            if usable && !greyed {
                usable_here.push(id.to_owned());
            }
            lines += 1;
        }

        // Nothing chosen: no variable.
        let (env, _) = start(&installed.store(), &installed.release, &python, card);
        assert!(env.is_empty(), "{}: {env:?}", pc.id);

        // Everything that can be used here, in use.
        installed.choose(&usable_here);
        let (env, script) = start(&installed.store(), &installed.release, &python, card);
        let mut wanted: Vec<&str> = variables(pc);
        wanted.sort();
        assert_eq!(env.keys().map(String::as_str).collect::<Vec<_>>(), wanted, "{}", pc.id);
        for (name, value) in &env {
            if name == "ORDER1886_DLSS_INT8_MODE" {
                assert_eq!(value, "M-INT8", "{}", pc.id);
            } else {
                assert_eq!(Path::new(value), installed.folder(component_of(name)), "{} {name}", pc.id);
            }
        }
        use Gen::*;
        let neural = match pc.gen_ {
            Older | Forty => !pc.old_driver,
            Fifty | Newer | Unknown => true,
            NoRtx => false,
        };
        let generates = matches!(pc.gen_, Forty | Fifty | Newer | Unknown);
        assert_eq!(game_argument(&script, "neural-rendering") == Some("1"), neural, "{}: {script}", pc.id);
        assert_eq!(game_argument(&script, "frame-generation") == Some("1"), generates, "{}: {script}", pc.id);
        starts += 2;

        // A choice made on another card: the community packages stay behind where they cannot run.
        installed.choose(&PURPOSES.map(|p| p.0.to_owned()));
        let (env, _) = start(&installed.store(), &installed.release, &python, card);
        for name in ["ORDER1886_NR_COMPAT_DIR", "ORDER1886_DLSS_INT8_DIR", "ORDER1886_DLSS_INT8_MODE",
            "ORDER1886_MFG_UNLOCKER_DIR"]
        {
            assert_eq!(env.contains_key(name), variables(pc).contains(&name), "{} {name}", pc.id);
        }
        starts += 1;
    }
    println!("{} PCs, {lines} runtime lines, {starts} starts", pcs.len());
}

#[test]
fn dlss_is_needed_only_where_a_release_brings_none() {
    let installed = Installed::new();
    fs::remove_file(installed.release.join("out/nvngx_dlss.dll")).unwrap();
    for pc in pcs() {
        let line = installed.view(&takes_everything(), card(&pc))[0]["line"].as_str().unwrap().to_owned();
        let word = match pc.gen_ {
            Gen::NoRtx => "needs RTX 20 or newer.",
            Gen::Unknown => " Optional.",
            _ => " Needed for your GPU.",
        };
        assert!(line.ends_with(word), "{}: {line}", pc.id);
    }
}

#[test]
fn a_release_that_names_no_community_variable_is_offered_and_handed_none() {
    let installed = Installed::new();
    for pc in pcs() {
        let card = card(&pc);
        let rows = installed.view(DECLARED, card);
        for row in &rows[4..7] {
            assert_eq!(row["usable"], false, "{}", pc.id);
            let greyed = row["unsupported"].as_bool().unwrap();
            let line = row["line"].as_str().unwrap();
            assert_eq!(!greyed, line.ends_with("Optional: not used by the game yet."), "{}: {line}", pc.id);
        }
        installed.choose(&PURPOSES.map(|p| p.0.to_owned()));
        let (env, _) = start(&installed.store(), &installed.release, DECLARED, card);
        // R03.12 names the signed neural rendering folder only.
        assert!(env.keys().all(|name| name == "ORDER1886_NR_DIR"), "{}: {env:?}", pc.id);
    }
}

#[test]
fn the_ports_test_switches_open_the_community_packages_on_rtx_50() {
    let installed = Installed::new();
    let python = takes_everything();
    let all = PURPOSES.map(|p| p.0.to_owned());
    installed.choose(&all);
    let forced = |pc: &Pc| card(pc).map(|c| c.forced(|_| true));
    for pc in pcs() {
        let (env, _) = start(&installed.store(), &installed.release, &python, forced(&pc));
        let open = env.contains_key("ORDER1886_NR_COMPAT_DIR");
        let int8 = env.contains_key("ORDER1886_DLSS_INT8_DIR");
        match pc.gen_ {
            // No switch changes the driver openNR needs.
            Gen::Older | Gen::Forty | Gen::Fifty => assert_eq!(open, !pc.old_driver, "{}", pc.id),
            Gen::Newer | Gen::Unknown => assert!(open, "{}", pc.id),
            Gen::NoRtx => assert!(!open && !int8, "{}", pc.id),
        }
        if pc.gen_ != Gen::NoRtx {
            assert!(int8, "{}", pc.id);
        }
    }
}

/// 3x and 4x on RTX 40 through the MFG Unlocker: named only where it can be used, never beside
/// openNR, and the port's `order1886.py` passes it on.
#[test]
fn the_mfg_unlocker_gives_rtx_40_3x_and_4x() {
    let installed = Installed::new();
    let python = takes_everything();
    let without: Vec<String> = ["dlss", "mfg-unlocker"].map(str::to_owned).into();
    for pc in pcs() {
        let card = card(&pc);
        for (choice, frames) in [("3x", "2"), ("4x", "3")] {
            let asked = [("frame_generation", choice)];
            installed.choose(&without);
            let (env, script) = start_with(&installed.store(), &installed.release, &python, card, &asked);
            let unlocked = matches!(pc.gen_, Gen::Forty | Gen::Unknown);
            assert_eq!(env.contains_key("ORDER1886_MFG_UNLOCKER_DIR"), unlocked, "{} {choice} {env:?}", pc.id);
            let generates = matches!(pc.gen_, Gen::Forty | Gen::Fifty | Gen::Newer | Gen::Unknown);
            let sent = game_argument(&script, "frame-generation") == Some(frames);
            assert_eq!(sent, generates, "{} {choice}: {script}", pc.id);
            if pc.gen_ == Gen::Forty
                && let Some(port) = port()
                && project().is_some()
            {
                let answer = port_environment(&port, &script, &env, &installed.fixture.owner);
                assert_eq!(answer["environment"]["ORDER1886_MFG_UNLOCKER_DIR"],
                    env["ORDER1886_MFG_UNLOCKER_DIR"].as_str(), "{}", pc.id);
            }
        }
    }
    let forty = pcs().into_iter().find(|pc| pc.id == "RTX40").unwrap();
    let card = card(&forty);
    // Not chosen: an RTX 40 is not sent 3x.
    installed.choose(&["dlss".to_owned()]);
    let (env, script) =
        start_with(&installed.store(), &installed.release, &python, card, &[("frame_generation", "3x")]);
    assert!(!env.contains_key("ORDER1886_MFG_UNLOCKER_DIR"));
    assert_ne!(game_argument(&script, "frame-generation"), Some("2"), "{script}");
    // Beside openNR with neural rendering it is left out, and so is 3x.
    installed.choose(&["dlss", "mfg-unlocker", "neural-rendering-opennr"].map(str::to_owned));
    let (env, script) = start_with(&installed.store(), &installed.release, &python, card,
        &[("neural_rendering", "on"), ("frame_generation", "3x")]);
    assert!(env.contains_key("ORDER1886_NR_COMPAT_DIR") && !env.contains_key("ORDER1886_MFG_UNLOCKER_DIR"), "{env:?}");
    assert_ne!(game_argument(&script, "frame-generation"), Some("2"), "{script}");
    // A release that does not name it offers neither.
    installed.choose(&without);
    let (env, script) =
        start_with(&installed.store(), &installed.release, DECLARED, card, &[("frame_generation", "3x")]);
    assert!(!env.contains_key("ORDER1886_MFG_UNLOCKER_DIR"));
    assert_ne!(game_argument(&script, "frame-generation"), Some("2"), "{script}");
}

/// As the port's `Int8Problem`: one NVIDIA card outside RTX 20 and 30 keeps DLSS INT8 out,
/// though the game renders on a card it is for.
#[test]
fn dlss_int8_is_handed_only_where_every_nvidia_card_takes_it() {
    let installed = Installed::new();
    let python = takes_everything();
    for (other, arch, with_switch) in [
        ("NVIDIA GeForce RTX 4090", "ada", true),
        ("NVIDIA GeForce GTX 1080 Ti", "unknown", false),
    ] {
        let mut two = pc(other, "NVIDIA GeForce RTX 3080", "ampere", Some("621.14"), Gen::Older);
        two.machine.nvidia_cards =
            vec![(two.machine.gpu.clone(), two.machine.arch.clone()), (other.into(), arch.into())];
        let card = card(&two);
        installed.choose(&[]);
        let row = installed.view(&python, card)[5].clone();
        assert_eq!(row["id"], "dlss-int8");
        assert_eq!(row["unsupported"], true, "{other}");
        assert_eq!(
            row["line"],
            "Makes DLSS presets M/L cheaper (community). Not supported on your PC: needs RTX 20-30 on every NVIDIA card.",
        );
        installed.choose(&PURPOSES.map(|p| p.0.to_owned()));
        let (env, _) = start(&installed.store(), &installed.release, &python, card);
        assert!(!env.keys().any(|name| name.contains("INT8")), "{other}: {env:?}");
        // openNR is judged on the render card, as before.
        assert!(env.contains_key("ORDER1886_NR_COMPAT_DIR"), "{other}: {env:?}");
        let (env, _) = start(&installed.store(), &installed.release, &python, card.map(|c| c.forced(|_| true)));
        assert_eq!(env.contains_key("ORDER1886_DLSS_INT8_DIR"), with_switch, "{other}: {env:?}");
    }
}

/// The port checkout: `versions/hw-port`, or what `ORDER_GOLDEN_PORT` names.
fn port() -> Option<PathBuf> {
    let port = std::env::var_os("ORDER_GOLDEN_PORT")
        .map(PathBuf::from)
        .or_else(|| project().map(|p| p.join("versions").join("hw-port")))?;
    port.join("order1886.py").is_file().then_some(port)
}

/// What `order1886.py` of the folder `port` hands the runtime for one start (no process started).
fn port_environment(port: &Path, script: &str, env: &BTreeMap<String, String>, scratch: &Path) -> Value {
    let project = project().unwrap();
    let release = project.join("releases").join("R03.12-motion-blur-dof");
    let mut inherited: BTreeMap<String, String> = [
        ("REPO".to_owned(), release.display().to_string()),
        ("PROJECT".to_owned(), project.display().to_string()),
    ]
    .into();
    let fill = |text: &str, known: &BTreeMap<String, String>| {
        known.iter().fold(text.to_owned(), |text, (k, v)| text.replace(&format!("%{k}%"), v))
    };
    for line in script.lines() {
        let set = line.trim().strip_prefix("set \"").and_then(|l| l.strip_suffix('"'));
        if let Some((key, value)) = set.and_then(|l| l.split_once('='))
            && !["REPO", "PROJECT", "RESULT"].contains(&key)
        {
            let value = fill(value, &inherited);
            inherited.insert(key.to_owned(), value);
        }
    }
    let line = script.lines().find(|line| line.contains("order1886.py\"")).unwrap();
    let argv: Vec<String> = fill(line.split_once("order1886.py\"").unwrap().1, &inherited)
        .split_whitespace()
        .map(|word| word.trim_matches('"').to_owned())
        .collect();
    inherited.extend(env.clone());
    let helper = scratch.join("runtime_env.py");
    fs::write(&helper, HELPER).unwrap();
    let request = json!({ "port": port, "state": scratch.join("state"), "argv": argv, "inherited": inherited });
    fs::create_dir_all(scratch.join("state")).unwrap();
    let python = project.join("engineering/tools/python/Scripts/python.exe");
    let mut command = Command::new(&python);
    // No console window flashes up for the helper.
    #[cfg(windows)]
    std::os::windows::process::CommandExt::creation_flags(&mut command, 0x0800_0000); // CREATE_NO_WINDOW
    let mut child = command
        .args(["-I", "-B"])
        .arg(helper)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap_or_else(|e| panic!("{}: {e}", python.display()));
    child.stdin.take().unwrap().write_all(request.to_string().as_bytes()).unwrap();
    let output = child.wait_with_output().unwrap();
    assert!(output.status.success(), "{}: {}", port.display(), String::from_utf8_lossy(&output.stderr));
    serde_json::from_slice(&output.stdout).unwrap()
}

/// The port, the candidate and the reference release: every variable the launcher hands each is one
/// its `order1886.py` passes to the runtime unchanged, with the arguments beside it.
#[test]
fn each_release_accepts_what_it_is_handed() {
    let (Some(project), Some(port)) = (project(), port()) else {
        skip("no project folder or port checkout around this checkout");
        return;
    };
    let installed = Installed::new();
    let releases = [
        ("port", port),
        ("R04.0-multi-hardware", project.join("candidates").join("R04.0-multi-hardware")),
        ("R03.12", project.join("releases").join("R03.12-motion-blur-dof")),
    ];
    for (label, folder) in releases {
        let Ok(python) = fs::read_to_string(folder.join("order1886.py")) else {
            skip(&format!("no {label}"));
            continue;
        };
        let (mut seen, mut names) = (BTreeSet::new(), BTreeSet::new());
        for pc in pcs() {
            let card = card(&pc);
            let usable: Vec<String> = installed
                .view(&python, card)
                .iter()
                .filter(|row| row["usable"] == true && row["unsupported"] == false)
                .map(|row| row["id"].as_str().unwrap().to_owned())
                .collect();
            installed.choose(&usable);
            let (env, script) = start(&installed.store(), &installed.release, &python, card);
            if !seen.insert((env.clone(), script.clone())) {
                continue;
            }
            let answer = port_environment(&folder, &script, &env, &installed.fixture.owner);
            for (name, value) in &env {
                assert_eq!(answer["environment"][name], value.as_str(), "{label} {} {name}", pc.id);
                names.insert(name.clone());
            }
            if game_argument(&script, "neural-rendering") == Some("1") {
                assert_eq!(answer["environment"]["ORDER1886_NR"], "1", "{label} {}", pc.id);
            }
        }
        let missing: Vec<&str> = ["ORDER1886_NR_COMPAT_DIR", "ORDER1886_DLSS_INT8_DIR", "ORDER1886_DLSS_INT8_MODE"]
            .into_iter()
            .filter(|name| !python.contains(name))
            .collect();
        println!("{label}: {} distinct starts accepted; handed {names:?}; does not name {missing:?}", seen.len());
    }
}

/// The port's own file names and pins for the community packages are the catalogue's.
#[test]
fn the_port_pins_the_same_community_files() {
    let bridge = port().map(|p| p.join("gpu").join("dlss_bridge"));
    let read = |file: &str| bridge.as_ref().and_then(|b| fs::read_to_string(b.join(file)).ok());
    let (Some(int8), Some(runtimes), Some(mfg)) = (read("int8.cpp"), read("nr_runtimes.h"), read("mfg.cpp")) else {
        skip("the port has no int8.cpp, nr_runtimes.h and mfg.cpp here");
        return;
    };
    let files = |id: &str| -> BTreeMap<String, String> {
        let component = order_settings::manifest().components.iter().find(|c| c.id == id).unwrap();
        component.files.iter().map(|f| (f.name.clone(), f.sha256.clone())).collect()
    };
    // Lines such as {L"dlssg_sm86\\backend\\sm86_backend.dll", "2e73..."},
    let pinned: BTreeMap<String, String> = int8
        .lines()
        .filter_map(|line| {
            let (name, rest) = line.trim().strip_prefix("{L\"")?.split_once("\", \"")?;
            Some((name.replace("\\\\", "/"), rest.split_once('"')?.0.to_owned()))
        })
        .collect();
    assert_eq!(pinned, files("dlss-int8"));
    assert!(mfg.contains(files("mfg-unlocker")["MFGUnlocker.dll"].as_str()));
    for id in ["neural-rendering-opennr", "neural-rendering"] {
        let pin = &files(id)["nvngx_dlssnr.dll"];
        assert!(runtimes.contains(pin.as_str()), "{id} {pin}");
    }
}

/// The reference PC with the really downloaded files in use. `ORDER_RUNTIME_ROOT` names the store
/// `download_every_catalogued_runtime` filled. The store is only read: its files are hard-linked
/// into a folder beside it, where the choices are made, and that folder goes again.
#[cfg(windows)]
#[test]
#[ignore = "needs the downloaded runtimes; set ORDER_RUNTIME_ROOT"]
fn the_reference_pc_with_the_downloaded_files_in_use() {
    fn link(from: &Path, to: &Path) {
        fs::create_dir_all(to).unwrap();
        for entry in fs::read_dir(from).unwrap().flatten() {
            let (path, target) = (entry.path(), to.join(entry.file_name()));
            if path.is_dir() {
                link(&path, &target);
            } else {
                fs::hard_link(&path, &target).unwrap();
            }
        }
    }
    let real = PathBuf::from(std::env::var_os("ORDER_RUNTIME_ROOT").expect("set ORDER_RUNTIME_ROOT"));
    let beside = real.with_file_name(format!("hardware-test-{}", std::process::id()));
    let manifest = order_settings::manifest();
    for component in &manifest.components {
        let folder = Managed::folder(&real, component, &component.version);
        link(&folder, &Managed::folder(&beside, component, &component.version));
    }
    let release = beside.join("release");
    fs::create_dir_all(release.join("out")).unwrap();
    for file in ["nvngx_dlss.dll", "order1886_dlss.dll"] {
        fs::write(release.join("out").join(file), "x").unwrap();
    }
    let done = std::panic::catch_unwind(|| {
        let store = Store { root: beside.clone(), manifest, signer: signature::signer };
        for component in &manifest.components {
            store.verify(&component.id, &component.version).unwrap();
        }
        println!("{} components verified (hash and signature)", manifest.components.len());
        let pc = pcs().into_iter().find(|pc| pc.id == "RTX50-reference").unwrap();
        let project = project().expect("the project folder");
        let releases = [
            ("every variable named", None),
            ("port", port()),
            ("R04.0-multi-hardware", Some(project.join("candidates").join("R04.0-multi-hardware"))),
            ("R03.12", Some(project.join("releases").join("R03.12-motion-blur-dof"))),
        ];
        for (label, folder) in releases {
            let python = folder.as_ref().map_or_else(takes_everything, |f| {
                fs::read_to_string(f.join("order1886.py")).unwrap()
            });
            for (switches, card) in [("", card(&pc)), (", test switches", card(&pc).map(|c| c.forced(|_| true)))] {
                for component in manifest.components.iter().filter(|c| c.variable().is_some()) {
                    store.select(&component.id, Some(&component.version)).unwrap();
                }
                let (env, script) = start(&store, &release, &python, card);
                println!("{label}{switches}:");
                for (name, value) in &env {
                    println!("    {name}={}", value.replace(&beside.display().to_string(), "<runtimes>"));
                }
                for (name, value) in env.iter().filter(|(name, _)| name.ends_with("_DIR")) {
                    let component = manifest.components.iter().find(|c| c.variable() == Some(name)).unwrap();
                    for file in &component.files {
                        assert!(Path::new(value).join(&file.name).is_file(), "{name} {}", file.name);
                    }
                }
                if switches.is_empty() {
                    assert!(!env.contains_key("ORDER1886_NR_COMPAT_DIR"), "RTX 50 does not take openNR");
                    assert!(!env.contains_key("ORDER1886_DLSS_INT8_DIR"), "RTX 50 does not take DLSS INT8");
                }
                if let Some(folder) = &folder {
                    let answer = port_environment(folder, &script, &env, &release);
                    for (name, value) in &env {
                        assert_eq!(answer["environment"][name], value.as_str(), "{label} {name}");
                    }
                    println!("    accepted by its order1886.py");
                }
            }
        }
    });
    fs::remove_dir_all(&beside).unwrap();
    if let Err(panic) = done {
        std::panic::resume_unwind(panic);
    }
}
