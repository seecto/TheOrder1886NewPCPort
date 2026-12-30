//! The Order: 1886's settings, shared by the launcher and the in-game F10 menu: what is
//! supported (`order-supported.json`), what a release runs with, what the player changed,
//! and how a change reaches the game.

use std::{collections::BTreeMap, fs, path::{Path, PathBuf}, sync::OnceLock};

use serde::{Deserialize, Serialize};

mod estimate;
mod hardware;
mod launch;
mod managed;
mod presets;
mod rules;
mod support;
pub use estimate::{Basis, Machine, Picture};
pub use hardware::{
    Cpu, Display, Fact, Gpu, HardwareProfile, Hdr, Libraries, Provider, Providers, SCHEMA, Selection, SystemMemory,
    Topology, Vulkan, VulkanDevice, hardware_rows, hex, machine, performance_class, providers, select_adapter,
};
pub mod layout;
pub use launch::{
    Launch, PORTABLE_DEFAULTS, PORTABLE_RELEASE, Plan, launch_options, launch_plan, pinned_adapter,
    start_environment, use_managed,
};
pub use managed::{
    INT8_MODES,
    Active, Archive, Component, MANIFEST, Managed, Manifest, PinnedFile, manifest, plain_path, plain_version,
    usable_folder,
};
pub use support::{GpuSupport, Support, gpu_support};
pub use presets::{
    Assessment, Graphics, IDS as PRESET_IDS, Override, PRESET_KEYS, assess, build as build_preset, graphics,
};
pub use rules::{Checked, Install, Rule, check, start_arguments};

pub const LIST: &str = include_str!("../../../order-supported.json");

#[derive(Deserialize)]
pub struct Supported {
    pub hint: String,
    pub commands: Vec<String>,
    /// The launcher's own rows: the choices the game can really do.
    pub settings: BTreeMap<String, Vec<String>>,
    /// The Order's settings the launcher has no row for.
    pub own: Vec<Spec>,
}

#[derive(Deserialize, Clone)]
pub struct Spec {
    pub key: String,
    pub default: String,
    /// The game's argument that carries it, when it has one.
    pub arg: Option<String>,
    pub choices: Option<Vec<(String, String)>>,
    pub min: Option<f64>,
    pub max: Option<f64>,
}

/// The list, read once: every check of a value asks for it.
pub fn supported() -> &'static Supported {
    static LIST_READ: OnceLock<Supported> = OnceLock::new();
    LIST_READ.get_or_init(|| serde_json::from_str(LIST).expect("order-supported.json"))
}

/// The refusal for a command that is not on the list, `None` when it may run.
pub fn refusal(command: &str) -> Option<String> {
    let list = supported();
    (!list.commands.iter().any(|c| c == command)).then(|| list.hint.clone())
}

pub fn allowed(key: &str, value: &str) -> bool {
    // The profile's own two entries, which no release knows about.
    match key {
        "preset" => return presets::is_name(value),
        "preset_base" => return value != "custom" && presets::is_name(value),
        _ => {}
    }
    let list = supported();
    if let Some(choices) = list.settings.get(key) {
        return choices.iter().any(|c| c == value);
    }
    let Some(spec) = list.own.iter().find(|s| s.key == key) else { return false };
    match (&spec.choices, spec.min, spec.max) {
        (Some(choices), ..) => choices.iter().any(|(v, _)| v == value),
        (None, Some(min), Some(max)) => value.parse::<f64>().is_ok_and(|v| v >= min && v <= max),
        _ => false,
    }
}

pub type Map = BTreeMap<String, String>;

/// What a release runs with, plus what the player changed.
#[derive(Serialize)]
pub struct Values {
    /// Keyed by the launcher's setting rows.
    pub rows: Map,
    /// The Order tab's settings.
    pub own: Map,
    /// What the release's script alone would use.
    pub defaults: Map,
    /// How settings that depend on others stand; only the launcher's screens fill it.
    pub rules: BTreeMap<String, Rule>,
    /// Presets and estimated cost; like `rules`, only the launcher's screens fill it.
    pub graphics: Option<Graphics>,
}

pub fn arguments(script: &str) -> BTreeMap<&str, &str> {
    let mut words = script.split_whitespace().peekable();
    let mut found = BTreeMap::new();
    while let Some(word) = words.next() {
        // A flag without a value does not take the next argument for one.
        if let Some(name) = word.strip_prefix("--")
            && let Some(value) = words.next_if(|next| !next.starts_with("--"))
        {
            found.insert(name, value.trim_matches('"'));
        }
    }
    found
}

/// The release's own values, in the launcher's spellings.
pub fn script_values(script: &str) -> (Map, Map) {
    let args = arguments(script);
    let get = |name: &str, default: &str| args.get(name).copied().unwrap_or(default).to_owned();
    let output = get("output-resolution", "1920x1080");
    let upscaler = match get("temporal", "off").as_str() {
        "dlss" => "dlss",
        "fsr3" => "fsr",
        "auto" => "auto",
        _ => "off",
    };
    let sharpness: u32 = get("sharpness", "0").parse().unwrap_or(0);
    let on = |value: bool| if value { "on" } else { "off" };
    let overlay = if get("show-fps", "0") != "1" {
        "off"
    } else if get("overlay-gpu", "0") == "1" {
        "full"
    } else {
        "simple"
    };
    let mut rows: Map = [
        ("display_mode", get("display-mode", "windowed")),
        ("vsync", on(get("vsync", "1") == "1").into()),
        ("frame_rate", get("frame-rate", "30")),
        ("resolution", output.clone()),
        ("upscaler", upscaler.into()),
        ("dlssPreset", get("dlss-preset", "K")),
        ("reflex", get("reflex", "off")),
        ("upscaler_sharpener", get("sharpener", "rcas")),
        ("upscaler_sharpening", if sharpness == 0 { "off".into() } else { format!("{}", f64::from(sharpness) / 100.0) }),
        ("anisotropic_filtering", on(get("anisotropy", "1") == "16").into()),
        ("perf_overlay", overlay.into()),
        ("motion_blur", get("motion-blur", "high")),
        ("depth_of_field", "on".into()),
        ("frame_generation", match get("frame-generation", "0").as_str() {
            "1" => "2x",
            "2" => "3x",
            "3" => "4x",
            _ => "off",
        }.into()),
        ("frame_generator", get("fg-provider", "dlss")),
        ("frame_warp", on(get("frame-warp", "0") == "1").into()),
        ("frame_warp_reach", get("frame-warp-reach", "1.9")),
        ("hdr", "off".into()),
    ]
    .into_iter()
    .map(|(k, v)| (k.to_owned(), v))
    .collect();
    rows.extend(rules::NOT_SENT.map(|(key, value, _)| (key.to_owned(), value.to_owned())));
    rows.insert("aspectRatio".into(), get("aspect-ratio", "original"));
    // Neural rendering, in the launcher's own spellings: its "default" is the runtime's.
    let neural = get("neural-rendering", "0") == "1";
    rows.insert("neural_rendering".into(), on(neural).into());
    rows.insert("dlss5".into(), if neural { "builtin" } else { "off" }.into());
    for (key, name, usual) in NEURAL_ROWS {
        let value = get(name, usual);
        let spelled = if value == usual {
            "default".into()
        } else if key == "neural_rendering_passes" {
            format!("{value}x")
        } else if value.parse::<u32>().is_ok() && key != "neural_rendering_auto_mask" {
            format!("{value}%")
        } else if key == "neural_rendering_auto_mask" {
            "off".into()
        } else {
            value
        };
        rows.insert(key.into(), spelled);
    }
    if let Some(wide) = width(&get("dlss-output", "off")) {
        // The mode whose render width is nearest the script's.
        let render = get("render-width", "1920").parse().unwrap_or(1920_u32);
        let mode = UPSCALER_MODES
            .iter()
            .min_by_key(|(_, scale)| render_width(wide, *scale).abs_diff(render))
            .expect("modes");
        rows.insert("upscaler_mode".into(), mode.0.into());
    } else if upscaler != "off" && output.starts_with(&get("render-width", "1920")) {
        rows.insert("upscaler_mode".into(), "native".into());
    }
    let own = supported()
        .own
        .iter()
        .map(|spec| {
            let value = spec.arg.as_deref().map_or(spec.default.clone(), |arg| get(arg, &spec.default));
            (spec.key.clone(), value)
        })
        .collect();
    (rows, own)
}

/// The launcher's neural rendering rows: row, game argument, the game's own default.
const NEURAL_ROWS: [(&str, &str, &str); 9] = [
    ("neural_rendering_style", "neural-style", "natural"),
    ("neural_rendering_strength", "neural-strength", "100"),
    ("neural_rendering_detail", "neural-detail", "100"),
    ("neural_rendering_local_tone", "neural-local-tone", "0"),
    ("neural_rendering_skin_detail", "neural-skin", "auto"),
    ("neural_rendering_auto_mask", "neural-auto-mask", "1"),
    ("neural_rendering_preset", "neural-preset", "auto"),
    ("neural_rendering_scale", "neural-scale", "100"),
    ("neural_rendering_passes", "neural-passes", "1"),
];

/// A neural rendering row's value as the game argument takes it.
fn neural_argument(key: &str, value: &str) -> String {
    let usual = NEURAL_ROWS.iter().find(|row| row.0 == key).map_or("", |row| row.2);
    match value {
        "default" => usual.into(),
        "off" if key == "neural_rendering_auto_mask" => "0".into(),
        _ => value.trim_end_matches(['%', 'x']).into(),
    }
}

/// Motion blur was off or on; "on" is the game's own amount, now "high".
fn upgrade(values: &mut Map) {
    if let Some(value) = values.get_mut("motion_blur")
        && value == "on"
    {
        *value = "high".into();
    }
}

/// The release's own values: no changes, and never written to.
pub const DEFAULT: &str = "Default";

/// The player's named sets of changes, in the file the launcher and the in-game menu share.
/// Changes go to the selected one; changing something on Default starts a new one.
#[derive(Serialize, Deserialize)]
pub struct Profiles {
    pub active: String,
    pub profiles: BTreeMap<String, Map>,
}

impl Default for Profiles {
    fn default() -> Self {
        Self { active: DEFAULT.into(), profiles: BTreeMap::new() }
    }
}

impl Profiles {
    pub fn load(store: &Path) -> Self {
        let text = fs::read_to_string(store).unwrap_or_default();
        let mut found: Self = serde_json::from_str(&text).unwrap_or_else(|_| {
            // The file from before profiles: one set of changes.
            let flat: Map = serde_json::from_str(&text).unwrap_or_default();
            let mut found = Self::default();
            if !flat.is_empty() {
                found.active = "Profile 1".into();
                found.profiles.insert(found.active.clone(), flat);
            }
            found
        });
        found.profiles.remove(DEFAULT);
        for values in found.profiles.values_mut() {
            upgrade(values);
            values.retain(|key, value| allowed(key, value));
        }
        if !found.profiles.contains_key(&found.active) {
            found.active = DEFAULT.into();
        }
        found
    }

    fn write(&self, store: &Path) -> Result<(), String> {
        let text = serde_json::to_string_pretty(self).map_err(|e| e.to_string())?;
        replace_file(store, &text)
    }

    /// Default first, then by name.
    pub fn names(&self) -> Vec<String> {
        std::iter::once(DEFAULT.to_owned()).chain(self.profiles.keys().cloned()).collect()
    }

    pub fn values(&self) -> Map {
        self.profiles.get(&self.active).cloned().unwrap_or_default()
    }

    fn free(&self) -> String {
        (1..).map(|n| format!("Profile {n}")).find(|name| self.check(name).is_ok()).expect("a free name")
    }

    /// Whether a new or renamed profile may be called this.
    fn check(&self, name: &str) -> Result<(), String> {
        if name.trim().is_empty() || name.chars().count() > 40 || name.chars().any(char::is_control) {
            return Err("profile-name".into());
        }
        let folded = name.to_lowercase();
        if self.names().iter().any(|other| other.to_lowercase() == folded) {
            return Err("profile-duplicate".into());
        }
        Ok(())
    }

    pub fn select(store: &Path, name: &str) -> Result<(), String> {
        let mut found = Self::load(store);
        if name != DEFAULT && !found.profiles.contains_key(name) {
            return Err("Profile not found.".into());
        }
        found.active = name.into();
        found.write(store)
    }

    /// A copy of the selected one, which is then selected. No name takes the next free one.
    pub fn create(store: &Path, name: Option<&str>) -> Result<(), String> {
        let mut found = Self::load(store);
        let name = match name.map(str::trim) {
            Some(name) => {
                found.check(name)?;
                name.to_owned()
            }
            None => found.free(),
        };
        found.profiles.insert(name.clone(), found.values());
        found.active = name;
        found.write(store)
    }

    /// Add a profile from elsewhere and select it; a taken or unusable name gets a free one.
    pub fn import(store: &Path, name: &str, mut values: Map) -> Result<(), String> {
        let mut found = Self::load(store);
        let name = if found.check(name.trim()).is_ok() { name.trim().to_owned() } else { found.free() };
        upgrade(&mut values);
        values.retain(|key, value| allowed(key, value));
        found.profiles.insert(name.clone(), values);
        found.active = name;
        found.write(store)
    }

    pub fn rename(store: &Path, name: &str) -> Result<(), String> {
        let mut found = Self::load(store);
        let name = name.trim();
        if found.active == DEFAULT {
            return Err("The Default profile cannot be renamed.".into());
        }
        if found.active.to_lowercase() != name.to_lowercase() {
            found.check(name)?;
        }
        let values = found.profiles.remove(&found.active).unwrap_or_default();
        found.profiles.insert(name.into(), values);
        found.active = name.into();
        found.write(store)
    }

    pub fn delete(store: &Path) -> Result<(), String> {
        let mut found = Self::load(store);
        if found.active == DEFAULT {
            return Err("The Default profile cannot be deleted.".into());
        }
        found.profiles.remove(&found.active);
        found.active = DEFAULT.into();
        found.write(store)
    }
}

/// What the selected profile changes.
pub fn changed(store: &Path) -> Map {
    Profiles::load(store).values()
}

pub fn effective(script: &str, changed: &Map) -> Values {
    let (mut rows, mut own) = script_values(script);
    let defaults = own.clone();
    for (key, value) in changed {
        if ["preset", "preset_base"].contains(&key.as_str()) {
            continue;
        }
        if supported().settings.contains_key(key) {
            rows.insert(key.clone(), value.clone());
        } else {
            own.insert(key.clone(), value.clone());
        }
    }
    // The DLSS 5 selector follows the neural rendering row it drives.
    if let Some(neural) = changed.get("neural_rendering") {
        rows.insert("dlss5".into(), if neural == "on" { "builtin" } else { "off" }.into());
    }
    Values { rows, own, defaults, rules: BTreeMap::new(), graphics: None }
}

/// Values of older arguments that only newer releases take; their `order1886.py` lists them.
const NEWER: [&str; 7] = ["temporal=auto", "dlss-preset=auto", "reflex=auto", "sharpener=cas",
    "frame-generation=2", "frame-generation=3", "fg-provider=fsr"];

/// The picture sizes DLSS Super Resolution reconstructs to in this release (port: `DLSS_OUTPUTS`).
pub(crate) fn dlss_outputs(python: &str) -> &'static [&'static str] {
    if python.contains("'dlss-output=1920x1080'") {
        &["3840x2160", "2560x1440", "1920x1080"]
    } else {
        &["3840x2160", "2560x1440"]
    }
}

/// Drop changes a release is too old to know: its `order1886.py` would refuse to start.
fn known(extra: Vec<String>, python: &str) -> Vec<String> {
    let taken = |name: &str, value: &str| {
        let choice = format!("{name}={value}");
        !NEWER.contains(&choice.as_str()) || python.contains(&format!("'{choice}'"))
    };
    extra
        .chunks(2)
        .filter(|pair| declares(python, &pair[0][2..]) && taken(&pair[0][2..], &pair[1]))
        .flatten()
        .cloned()
        .collect()
}

/// Whether a release's `order1886.py` takes an argument; some are declared by name alone.
pub fn declares(python: &str, argument: &str) -> bool {
    ['\'', '"'].iter().any(|q| {
        python.contains(&format!("{q}--{argument}{q}")) || python.contains(&format!("{q}{argument}{q}"))
    })
}

/// The game arguments for what the player changed; nothing changed, nothing added.
pub fn extra_arguments(changed: &Map) -> Vec<String> {
    let mut args = Vec::new();
    let mut put = |name: &str, value: &str| args.extend([format!("--{name}"), value.to_owned()]);
    let flag = |value: &str| if value == "on" { "1" } else { "0" };
    for (key, value) in changed {
        let value = value.as_str();
        match key.as_str() {
            "display_mode" => put("display-mode", value),
            "vsync" => put("vsync", flag(value)),
            // Dropped for releases that do not know it; `off` is also in the off list below.
            "motion_blur" => put("motion-blur", value),
            "frame_rate" => match value {
                // The game has 30, 60, 90 and unlocked; other rates are the presentation cap.
                "40" => {
                    put("frame-rate", "60");
                    put("fps-cap", "40");
                }
                "120" => {
                    put("frame-rate", "0");
                    put("fps-cap", "120");
                }
                _ => put("frame-rate", value),
            },
            "resolution" => {
                put("output-resolution", value);
                if !changed.contains_key("render_width") {
                    put("render-width", value.split('x').next().unwrap_or("1920"));
                }
            }
            "upscaler" => put("temporal", match value {
                "dlss" => "dlss",
                "fsr" => "fsr3",
                "auto" => "auto",
                _ => "off",
            }),
            "dlssPreset" => put("dlss-preset", value),
            "neural_rendering" => put("neural-rendering", flag(value)),
            key if NEURAL_ROWS.iter().any(|row| row.0 == key) => {
                let name = NEURAL_ROWS.iter().find(|row| row.0 == key).expect("listed").1;
                put(name, &neural_argument(key, value));
            }
            "reflex" => put("reflex", value),
            // DLSS Frame Generation: one to three generated frames between two real ones.
            "frame_generation" => put("frame-generation", generated(value)),
            // Only the alternative is named; DLSS is the release's own and is never passed.
            "frame_generator" if value == "fsr" => put("fg-provider", "fsr"),
            // Reflex 2 Frame Warp; the game does not warp while frames are generated.
            "frame_warp" => put("frame-warp", flag(value)),
            "frame_warp_reach" => put("frame-warp-reach", value),
            "upscaler_sharpener" => put("sharpener", value),
            "upscaler_sharpening" => {
                let percent = (value.parse::<f64>().unwrap_or(0.0) * 100.0).round();
                put("sharpness", &format!("{percent:.0}"));
            }
            "anisotropic_filtering" => put("anisotropy", if value == "on" { "16" } else { "1" }),
            "perf_overlay" => {
                put("show-fps", if value == "off" { "0" } else { "1" });
                for name in ["overlay-gpu", "overlay-cpu", "overlay-memory"] {
                    put(name, if value == "full" { "1" } else { "0" });
                }
            }
            _ => {}
        }
    }
    for spec in &supported().own {
        if let (Some(arg), Some(value)) = (&spec.arg, changed.get(&spec.key)) {
            put(arg, value);
        }
    }
    // What depends on a switched-off feature goes off with it.
    if changed.get("ambient_occlusion").is_some_and(|v| v == "0") {
        put("ray-tracing-switch", "0");
        put("ray-traced-ambient", "0");
    }
    if changed.get("reflections").is_some_and(|v| v == "0") {
        put("reflection-coverage", "0");
    }
    // Frame generation, neural rendering and Frame Warp read what DLSS was given; Auto is DLSS
    // where it is installed. AMD's generator also reads what FSR was given.
    if changed.get("upscaler").is_some_and(|v| v != "dlss" && v != "auto") {
        if !fsr_generates(changed.get("upscaler").map_or("", String::as_str), changed) {
            put("frame-generation", "0");
        }
        put("frame-warp", "0");
        put("neural-rendering", "0");
    }
    let off: Vec<&str> = ["motion_blur", "depth_of_field", "film_grain", "chromatic_aberration"]
        .into_iter()
        .filter(|key| changed.get(*key).is_some_and(|v| v == "off"))
        .collect();
    if !off.is_empty() {
        put("disable-effects", &off.join(","));
    }
    args
}

/// Whether frames can be generated from what FSR upscaled: only AMD's generator does that.
fn fsr_generates(upscaler: &str, changed: &Map) -> bool {
    upscaler == "fsr" && changed.get("frame_generator").is_some_and(|v| v == "fsr")
}

/// How many frames DLSS generates for the launcher's "2x", "3x" and "4x".
fn generated(value: &str) -> &'static str {
    match value {
        "2x" => "1",
        "3x" => "2",
        "4x" => "3",
        _ => "0",
    }
}

/// The DLSS Super Resolution modes: the render width as a part of the output width.
const UPSCALER_MODES: [(&str, f64); 4] = [
    ("quality", 2.0 / 3.0),
    ("balanced", 0.58),
    ("performance", 0.5),
    ("ultra performance", 1.0 / 3.0),
];

fn width(size: &str) -> Option<u32> {
    size.split_once('x')?.0.parse().ok()
}

/// The width the game draws for a mode: a multiple of 16, and 1280 at least (its smallest), so
/// Ultra Performance at 2560x1440 draws what Performance does.
fn render_width(output: u32, scale: f64) -> u32 {
    ((f64::from(output) * scale / 16.0).round() as u32 * 16).max(1280)
}

/// The arguments for a changed upscaling mode, appended after the others (the last one wins).
/// Native is DLAA at the output size. The others are DLSS Super Resolution: the game renders
/// narrower (`render_width`) and DLSS reconstructs the chosen output size. `python` is the release's `order1886.py`; releases without the option are
/// left as they are.
pub fn upscaler_mode_arguments(script: &str, changed: &Map, python: &str) -> Vec<String> {
    let mode = changed.get("upscaler_mode").map(String::as_str);
    if mode.is_none() || !python.contains("'--dlss-output'") {
        return Vec::new();
    }
    let values = effective(script, changed);
    let output = values.rows.get("resolution").map(String::as_str).unwrap_or("");
    let args = |list: &[&str]| list.iter().map(|s| (*s).to_owned()).collect();
    if mode == Some("native") {
        let width = output.split('x').next().unwrap_or("1920");
        return args(&["--render-width", width, "--dlss-output", "off"]);
    }
    // DLSS only, to the outputs the game takes.
    let scale = UPSCALER_MODES.iter().find(|row| Some(row.0) == mode).map(|row| row.1);
    let Some(scale) = scale else { return Vec::new() };
    // A release too old for Auto keeps its script's own upscaler.
    let dlss = match values.rows.get("upscaler").map(String::as_str) {
        Some("dlss") => true,
        Some("auto") => {
            python.contains("'temporal=auto'") || script_values(script).0["upscaler"] == "dlss"
        }
        _ => false,
    };
    if !dlss || !dlss_outputs(python).contains(&output) {
        return Vec::new();
    }
    let render = render_width(width(output).expect("listed"), scale).to_string();
    let mut off: Vec<&str> =
        arguments(script).get("disable-effects").map_or_else(Vec::new, |v| v.split(',').collect());
    let chosen = ["film_grain", "chromatic_aberration"]
        .into_iter()
        .filter(|key| changed.get(*key).is_some_and(|v| v == "off"));
    for name in ["motion_blur", "depth_of_field"].into_iter().chain(chosen) {
        if !off.contains(&name) {
            off.push(name);
        }
    }
    args(&[
        "--render-width",
        &render,
        "--output-resolution",
        output,
        "--dlss-output",
        output,
        "--disable-effects",
        &off.join(","),
    ])
}

/// The release's script with the changes appended (the game takes the last of a repeated
/// argument). The release itself is never edited.
pub fn patched_script(script: &str, release: &Path, extra: &[String]) -> Result<String, String> {
    let mut found = (false, false);
    let lines: Vec<String> = script
        .lines()
        .map(|line| {
            if line.contains("\"%~dp0.\"") {
                found.0 = true;
                format!("set \"REPO={}\"", release.display())
            } else if line.contains("order1886.py\"") {
                found.1 = true;
                format!("{line} {}", extra.join(" "))
            } else {
                line.to_owned()
            }
        })
        .collect();
    if found != (true, true) {
        return Err("This release's script cannot take changed settings.".into());
    }
    Ok(lines.join("\r\n") + "\r\n")
}

/// The engine rate of a session started with these arguments (`start_arguments`) on top of the
/// release's script; 0 is unlimited. It holds until the next start.
pub fn engine_rate(script: &str, extra: &[String]) -> u32 {
    let extra = extra.join(" ");
    let rate = arguments(&extra).get("frame-rate").copied().or(arguments(script).get("frame-rate").copied());
    rate.and_then(|v| v.parse().ok()).unwrap_or(30)
}

/// The two files a running game re-reads (the formats of scripts/order1886_live.py). `engine` is
/// the running session's `engine_rate`: the live limit can only cap what that engine shows.
pub fn live_files(script: &str, changed: &Map, engine: u32, state: &Path) -> Result<[PathBuf; 2], String> {
    let values = effective(script, changed);
    let row = |key: &str| values.rows.get(key).map(String::as_str).unwrap_or("");
    let own = |key: &str| values.own.get(key).map(String::as_str).unwrap_or("");
    let bit = |value: bool| u8::from(value).to_string();
    let wanted: u32 = row("frame_rate").parse().ok().filter(|rate| *rate > 0).unwrap_or(120);
    let limit = if engine == 0 { wanted } else { engine.min(wanted) };
    let sharpness = (row("upscaler_sharpening").parse::<f64>().unwrap_or(0.0) * 100.0).round() as u32;
    let full = bit(row("perf_overlay") == "full");
    let settings = [
        ("display_mode", row("display_mode").to_owned()),
        ("vsync", bit(row("vsync") == "on")),
        ("fps_limit", limit.to_string()),
        ("frames_queued", own("frames_queued").to_owned()),
        ("reflex", match row("reflex") { "on" | "auto" => "1", "boost" => "2", _ => "0" }.into()),
        ("sharpener", row("upscaler_sharpener").to_owned()),
        // A release without frame generation ignores the name.
        ("fg", if ["dlss", "auto"].contains(&row("upscaler")) || fsr_generates(row("upscaler"), changed) {
            generated(row("frame_generation")).into()
        } else {
            "0".into()
        }),
        ("fg_hudless", own("fg_hudless").to_owned()),
        ("fw", bit(["dlss", "auto"].contains(&row("upscaler")) && row("frame_warp") == "on")),
        ("fw_reach", row("frame_warp_reach").to_owned()),
        ("rcas", bit(sharpness > 0)),
        ("rcas_strength", sharpness.to_string()),
        ("show_fps", bit(row("perf_overlay") != "off")),
        ("overlay_fps", "1".into()),
        ("overlay_frametime", "1".into()),
        ("overlay_gpu", full.clone()),
        ("overlay_cpu", full.clone()),
        ("overlay_ram", full.clone()),
        ("overlay_vram", full),
        ("mouse_look", own("mouse_look").to_owned()),
        ("mouse_sensitivity", own("mouse_sensitivity").to_owned()),
        ("mouse_invert_y", own("mouse_invert_y").to_owned()),
        ("mash_assist", own("mash_assist").to_owned()),
        // A full-height 16:9 picture has no bars to fill.
        ("bar_fill", if own("aspect_ratio") == "16:9" { "0" } else { own("bar_fill") }.to_owned()),
    ];
    let mut tuning = String::new();
    // No "ambient" line: switching occlusion while the game runs loses the GPU device
    // (seen 2026-12-24), so that switch takes effect at the next start.
    for name in ["power", "length", "rays", "specular", "march", "normals", "passes", "radius"] {
        tuning += &format!("{name} {}\n", own(&format!("ao_{name}")));
    }
    tuning += &format!("reflections {}\n", own("reflection_strength"));
    let mut settings: String = settings.iter().map(|(k, v)| format!("{k} {v}\n")).collect();
    settings += &neural_live(&values.rows);
    fs::create_dir_all(state).map_err(|e| e.to_string())?;
    let paths = [state.join("live-tuning.txt"), state.join("live-settings.txt")];
    for (path, text) in paths.iter().zip([tuning, settings]) {
        replace_file(path, &text)?;
    }
    Ok(paths)
}

/// Neural rendering's live lines. A release without it ignores names it does not know.
fn neural_live(rows: &Map) -> String {
    let row = |key: &str| neural_argument(key, rows.get(key).map_or("default", String::as_str));
    let pick = |key: &str, names: &[&str]| {
        let value = row(key);
        names.iter().position(|name| *name == value).unwrap_or(0).to_string()
    };
    let skin = row("neural_rendering_skin_detail");
    [
        ("nr", u8::from(rows.get("neural_rendering").is_some_and(|v| v == "on")).to_string()),
        ("nr_strength", row("neural_rendering_strength")),
        ("nr_style", pick("neural_rendering_style", &["standard", "natural", "cinematic"])),
        ("nr_detail", row("neural_rendering_detail")),
        ("nr_local_tone", row("neural_rendering_local_tone")),
        ("nr_skin", if skin == "auto" { "-1".into() } else { skin }),
        ("nr_auto_mask", row("neural_rendering_auto_mask")),
        ("nr_preset", pick("neural_rendering_preset", &["auto", "A", "B"])),
        ("nr_scale", row("neural_rendering_scale")),
        ("nr_passes", row("neural_rendering_passes")),
    ]
    .iter()
    .map(|(name, value)| format!("{name} {value}\n"))
    .collect()
}

/// Whole file at once: the game never sees half of it.
fn replace_file(path: &Path, text: &str) -> Result<(), String> {
    let part = path.with_extension("txt.part");
    fs::write(&part, text).map_err(|e| e.to_string())?;
    for attempt in 0.. {
        match fs::rename(&part, path) {
            Ok(()) => break,
            // Windows: the game has it open for this instant.
            Err(e) if attempt == 19 => return Err(e.to_string()),
            Err(_) => std::thread::sleep(std::time::Duration::from_millis(20)),
        }
    }
    Ok(())
}

/// The live-capable state folder the script names, if the release has one.
pub fn live_state(project: &Path, script: &str) -> Option<PathBuf> {
    let args = arguments(script);
    if args.get("live-controls") != Some(&"1") {
        return None;
    }
    let state = args.get("state-dir")?.strip_prefix("%ENG%\\")?;
    Some(project.join("engineering").join(state))
}


/// Whether the change moved what the game gets for a setting a preset decides.
fn moved(script: &str, before: &Map, after: &Map) -> bool {
    let (before, after) = (effective(script, before), effective(script, after));
    let get = |values: &Values, key: &str| values.rows.get(key).or_else(|| values.own.get(key)).cloned();
    PRESET_KEYS.iter().any(|key| match (get(&before, key), get(&after, key)) {
        (Some(a), Some(b)) => !presets::same(&a, &b),
        (a, b) => a != b,
    })
}

/// Keep what is on the list; "default", or the release's own value, forgets a change. A profile
/// on a preset keeps the preset's values whole, also those equal to the release's own, and an
/// edit that changes one of them turns the profile into Custom, remembering where it started.
pub fn save(store: &Path, script: &str, changes: &Map) -> Result<Map, String> {
    let mut found = Profiles::load(store);
    let before = found.values();
    let mut saved = before.clone();
    let (rows, own) = script_values(script);
    let picks = changes.contains_key("preset");
    let pinned = picks || before.contains_key("preset");
    for (key, value) in changes {
        let release = rows.get(key).or_else(|| own.get(key)) == Some(value);
        if value == "default" || release && !(pinned && PRESET_KEYS.contains(&key.as_str())) {
            saved.remove(key);
        } else if allowed(key, value) {
            saved.insert(key.clone(), value.clone());
        }
    }
    if !picks
        && moved(script, &before, &saved)
        && let Some(base) = before.get("preset").filter(|preset| *preset != "custom")
    {
        saved.insert("preset_base".into(), base.clone());
        saved.insert("preset".into(), "custom".into());
    }
    if saved != before {
        if found.active == DEFAULT {
            found.active = found.free();
        }
        found.profiles.insert(found.active.clone(), saved.clone());
        found.write(store)?;
    }
    Ok(saved)
}

#[test]
fn arguments_a_release_does_not_know_are_dropped() {
    let python = "add_argument('--vsync')\nfor name in (('overlay-gpu', 0),):";
    let extra = ["--reflex", "on", "--vsync", "0", "--dlss-preset", "M", "--overlay-gpu", "1"];
    assert_eq!(known(extra.map(String::from).to_vec(), python), ["--vsync", "0", "--overlay-gpu", "1"]);
}

#[test]
fn values_a_release_does_not_list_are_dropped() {
    let old = "add_argument('--frame-generation')\nadd_argument('--reflex')";
    let new = format!("{old}\nCHOICES = ('frame-generation=3', 'reflex=auto')");
    let extra = ["--frame-generation", "3", "--reflex", "auto", "--reflex", "boost"].map(String::from);
    assert_eq!(known(extra.to_vec(), old), ["--reflex", "boost"]);
    assert_eq!(known(extra.to_vec(), &new), extra);
}

#[test]
fn only_listed_commands_run() {
    assert!(refusal("bootstrap").is_none());
    for command in ["start_process", "install_update", "pc_fix", "toggle_mod"] {
        assert_eq!(refusal(command).as_deref(), Some("Not yet supported for The Order"));
    }
}

#[test]
fn only_changes_reach_the_game_and_only_listed_values() {
    let script = "for %%I in (\"%~dp0.\") do x\r\n\"%PYTHON%\" \"%REPO%\\order1886.py\" --render-width 3840 --output-resolution 3840x2160 --temporal dlss --frame-rate 60 --anisotropy 16\r\n";
    let none = effective(script, &Map::new());
    assert_eq!(none.rows["upscaler_mode"], "native");
    assert_eq!(none.rows["anisotropic_filtering"], "on");
    assert!(extra_arguments(&Map::new()).is_empty());
    assert!(!allowed("frame_rate", "20") && !allowed("upscaler", "xess") && !allowed("reflex", "ultra"));
    assert!(allowed("ao_power", "2.5") && !allowed("ao_power", "99"));
    let changed: Map = [("frame_rate", "40"), ("motion_blur", "off"), ("resolution", "2560x1440")]
        .into_iter()
        .map(|(k, v)| (k.to_owned(), v.to_owned()))
        .collect();
    let extra = extra_arguments(&changed).join(" ");
    for part in ["--frame-rate 60 --fps-cap 40", "--render-width 2560", "--disable-effects motion_blur"] {
        assert!(extra.contains(part), "{extra}");
    }
    let new: Map = [("dlssPreset", "M"), ("reflex", "boost")].map(|(k, v)| (k.into(), v.into())).into();
    assert!(new.iter().all(|(k, v)| allowed(k, v)));
    assert_eq!(extra_arguments(&new).join(" "), "--dlss-preset M --reflex boost");
    assert_eq!((none.rows["dlssPreset"].as_str(), none.rows["reflex"].as_str()), ("K", "off"));
    let state = std::env::temp_dir().join(format!("order-live-{}", std::process::id()));
    let [_, live] = live_files(script, &new, 60, &state).unwrap();
    assert!(fs::read_to_string(live).unwrap().contains("reflex 2\n"));
    fs::remove_dir_all(&state).unwrap();
    let nis: Map = [("upscaler_sharpener".into(), "nis".into())].into();
    assert!(allowed("upscaler_sharpener", "nis") && !allowed("upscaler_sharpener", "xess"));
    assert_eq!(extra_arguments(&nis).join(" "), "--sharpener nis");
    assert_eq!(none.rows["upscaler_sharpener"], "rcas");
    let [_, live] = live_files(script, &nis, 60, &state).unwrap();
    assert!(fs::read_to_string(live).unwrap().contains("sharpener nis\n"));
    fs::remove_dir_all(state).unwrap();
    let fast: Map = [("upscaler_mode", "performance"), ("film_grain", "off")]
        .map(|(k, v)| (k.into(), v.into()))
        .into();
    assert!(fast.iter().all(|(k, v)| allowed(k, v)));
    let python = "add_argument('--dlss-output')";
    assert_eq!(
        upscaler_mode_arguments(script, &fast, python).join(" "),
        "--render-width 1920 --output-resolution 3840x2160 --dlss-output 3840x2160 \
         --disable-effects motion_blur,depth_of_field,film_grain"
    );
    assert!(upscaler_mode_arguments(script, &fast, "add_argument('--vsync')").is_empty());
    assert!(upscaler_mode_arguments(script, &Map::new(), python).is_empty());
    for (mode, output, render) in [
        ("quality", "3840x2160", 2560), ("balanced", "3840x2160", 2224),
        ("performance", "3840x2160", 1920), ("ultra performance", "3840x2160", 1280),
        ("quality", "2560x1440", 1712), ("balanced", "2560x1440", 1488),
        ("performance", "2560x1440", 1280), ("ultra performance", "2560x1440", 1280),
    ] {
        let chosen: Map = [("upscaler_mode", mode), ("resolution", output)]
            .map(|(k, v)| (k.into(), v.into()))
            .into();
        assert!(chosen.iter().all(|(k, v)| allowed(k, v)));
        let args = upscaler_mode_arguments(script, &chosen, python).join(" ");
        assert!(args.starts_with(&format!("--render-width {render} ")), "{mode} {output}: {args}");
        // A release script that already asks for this shows as the same mode.
        let shown = effective(&format!("x {args} --temporal dlss"), &Map::new());
        if !(mode == "ultra performance" && output == "2560x1440") {
            assert_eq!(shown.rows["upscaler_mode"], mode);
        }
    }
    let extras: Map = [("sr_mip_bias", "1"), ("sr_motion_repair", "1")].map(|(k, v)| (k.into(), v.into())).into();
    assert!(extras.iter().all(|(k, v)| allowed(k, v)));
    assert_eq!(extra_arguments(&extras).join(" "), "--sr-mip-bias 1 --sr-motion-repair 1");
    assert_eq!((none.own["sr_mip_bias"].as_str(), none.own["sr_motion_repair"].as_str()), ("0", "0"));
    let patched = patched_script(script, Path::new("C:\\r"), &["--vsync".into(), "0".into()]).unwrap();
    assert!(patched.contains("set \"REPO=C:\\r\"") && patched.contains("--anisotropy 16 --vsync 0"));
}

#[test]
fn neural_rendering_reaches_the_game_at_start_and_live() {
    let script = "x --temporal dlss --frame-rate 60 --live-controls 1";
    let none = effective(script, &Map::new());
    assert_eq!((none.rows["neural_rendering"].as_str(), none.rows["dlss5"].as_str()), ("off", "off"));
    assert_eq!(none.rows["neural_rendering_strength"], "default");
    let on = effective("x --neural-rendering 1 --neural-strength 60 --neural-auto-mask 0", &Map::new());
    assert_eq!((on.rows["neural_rendering"].as_str(), on.rows["dlss5"].as_str()), ("on", "builtin"));
    assert_eq!((on.rows["neural_rendering_strength"].as_str(), on.rows["neural_rendering_auto_mask"].as_str()), ("60%", "off"));
    let changed: Map = [("neural_rendering", "on"), ("neural_rendering_strength", "40%"),
        ("neural_rendering_style", "cinematic"), ("neural_rendering_skin_detail", "25%"),
        ("neural_rendering_auto_mask", "off"), ("neural_rendering_preset", "B")]
        .map(|(k, v)| (k.into(), v.into()))
        .into();
    assert!(changed.iter().all(|(k, v)| allowed(k, v)));
    let extra = extra_arguments(&changed).join(" ");
    for part in ["--neural-rendering 1", "--neural-strength 40", "--neural-style cinematic",
                 "--neural-skin 25", "--neural-auto-mask 0", "--neural-preset B"] {
        assert!(extra.contains(part), "{extra}");
    }
    let state = std::env::temp_dir().join(format!("order-neural-{}", std::process::id()));
    let [_, live] = live_files(script, &changed, 60, &state).unwrap();
    let text = fs::read_to_string(live).unwrap();
    for line in ["nr 1\n", "nr_strength 40\n", "nr_style 2\n", "nr_detail 100\n", "nr_local_tone 0\n",
                 "nr_skin 25\n", "nr_auto_mask 0\n", "nr_preset 2\n"] {
        assert!(text.contains(line), "{text}");
    }
    let [_, live] = live_files(script, &Map::new(), 60, &state).unwrap();
    let text = fs::read_to_string(live).unwrap();
    assert!(text.contains("nr 0\n") && text.contains("nr_style 1\n") && text.contains("nr_skin -1\n"));
    fs::remove_dir_all(state).unwrap();
    // Without DLSS there is nothing for it to read.
    let other: Map = [("upscaler", "off"), ("neural_rendering", "on")].map(|(k, v)| (k.into(), v.into())).into();
    assert!(extra_arguments(&other).join(" ").ends_with("--neural-rendering 0"));
}

#[test]
fn frame_generation_is_off_unless_chosen_with_dlss() {
    let script = "x --temporal dlss --frame-rate 60 --live-controls 1";
    assert_eq!(effective(script, &Map::new()).rows["frame_generation"], "off");
    assert_eq!(effective("x --frame-generation 1", &Map::new()).rows["frame_generation"], "2x");
    assert!(!allowed("frame_generation", "5x") && allowed("frame_generation", "2x"));
    for (multiple, count) in [("3x", "2"), ("4x", "3")] {
        assert_eq!(effective(&format!("x --frame-generation {count}"), &Map::new()).rows["frame_generation"], multiple);
        let chosen: Map = [("frame_generation".into(), multiple.into())].into();
        assert!(allowed("frame_generation", multiple));
        assert_eq!(extra_arguments(&chosen), ["--frame-generation", count]);
        let state = std::env::temp_dir().join(format!("order-fg{count}-{}", std::process::id()));
        let [_, live] = live_files(script, &chosen, 60, &state).unwrap();
        assert!(fs::read_to_string(live).unwrap().contains(&format!("fg {count}\n")));
        fs::remove_dir_all(state).unwrap();
    }
    let on: Map = [("frame_generation", "2x")].map(|(k, v)| (k.into(), v.into())).into();
    assert!(extra_arguments(&on).join(" ").contains("--frame-generation 1"));
    let state = std::env::temp_dir().join(format!("order-fg-{}", std::process::id()));
    let [_, live] = live_files(script, &on, 60, &state).unwrap();
    assert!(fs::read_to_string(live).unwrap().contains("fg 1\n"));
    let [_, live] = live_files(script, &Map::new(), 60, &state).unwrap();
    assert!(fs::read_to_string(live).unwrap().contains("fg 0\n"));
    fs::remove_dir_all(state).unwrap();
    // Without DLSS there is no depth or motion for it.
    let other: Map = [("upscaler", "off"), ("frame_generation", "2x")].map(|(k, v)| (k.into(), v.into())).into();
    assert!(extra_arguments(&other).join(" ").contains("--frame-generation 0"));
}

#[test]
fn frame_warp_reaches_the_game_only_with_dlss() {
    let script = "x --temporal dlss --frame-rate 60 --live-controls 1";
    let none = effective(script, &Map::new());
    assert_eq!((none.rows["frame_warp"].as_str(), none.rows["frame_warp_reach"].as_str()), ("off", "1.9"));
    let on: Map = [("frame_warp", "on"), ("frame_warp_reach", "3.0")].map(|(k, v)| (k.into(), v.into())).into();
    assert_eq!(extra_arguments(&on).join(" "), "--frame-warp 1 --frame-warp-reach 3.0");
    let state = std::env::temp_dir().join(format!("order-fw-{}", std::process::id()));
    let [_, live] = live_files(script, &on, 60, &state).unwrap();
    let text = fs::read_to_string(live).unwrap();
    assert!(text.contains("fw 1\n") && text.contains("fw_reach 3.0\n"), "{text}");
    let off: Map = [("upscaler", "fsr"), ("frame_warp", "on")].map(|(k, v)| (k.into(), v.into())).into();
    // The last one given wins.
    let args = extra_arguments(&off).join(" ");
    assert!(args.rfind("--frame-warp 0") > args.rfind("--frame-warp 1"), "{args}");
    let [_, live] = live_files(script, &off, 60, &state).unwrap();
    assert!(fs::read_to_string(live).unwrap().contains("fw 0\n"));
    fs::remove_dir_all(state).unwrap();
}

#[test]
fn auto_choices_and_neural_extras_reach_the_game() {
    let script = "x --temporal dlss --frame-rate 60 --output-resolution 3840x2160 --render-width 3840 --live-controls 1";
    let changed: Map = [("upscaler", "auto"), ("dlssPreset", "auto"), ("reflex", "auto"),
        ("upscaler_sharpener", "cas"), ("frame_generation", "2x"), ("neural_rendering_scale", "50%"),
        ("neural_rendering_passes", "3x")]
        .map(|(k, v)| (k.into(), v.into()))
        .into();
    assert!(changed.iter().all(|(k, v)| allowed(k, v)));
    let extra = extra_arguments(&changed).join(" ");
    for part in ["--temporal auto", "--dlss-preset auto", "--reflex auto", "--sharpener cas",
                 "--frame-generation 1", "--neural-scale 50", "--neural-passes 3"] {
        assert!(extra.contains(part), "{extra}");
    }
    assert!(!extra.contains("--frame-generation 0"));
    let state = std::env::temp_dir().join(format!("order-auto-{}", std::process::id()));
    let [_, live] = live_files(script, &changed, 60, &state).unwrap();
    let text = fs::read_to_string(live).unwrap();
    for line in ["reflex 1\n", "sharpener cas\n", "fg 1\n", "nr_scale 50\n", "nr_passes 3\n"] {
        assert!(text.contains(line), "{text}");
    }
    fs::remove_dir_all(state).unwrap();
    let shown = effective("x --temporal auto --neural-scale 75 --neural-passes 2", &Map::new()).rows;
    assert_eq!((shown["upscaler"].as_str(), shown["neural_rendering_scale"].as_str(),
                shown["neural_rendering_passes"].as_str()), ("auto", "75%", "2x"));
    let mode: Map = [("upscaler", "auto"), ("upscaler_mode", "performance")].map(|(k, v)| (k.into(), v.into())).into();
    let python = "add_argument('--dlss-output') 'temporal=auto'";
    assert!(upscaler_mode_arguments("x --temporal off --output-resolution 3840x2160", &mode, python)
        .contains(&"--dlss-output".to_owned()));
    assert!(upscaler_mode_arguments("x --temporal off --output-resolution 3840x2160", &mode,
        "add_argument('--dlss-output')").is_empty());
}

#[test]
fn the_frame_limit_follows_the_rate_the_session_started_with() {
    let state = std::env::temp_dir().join(format!("order-limit-{}", std::process::id()));
    let choice = |rate: Option<&str>| -> Map {
        rate.map(|rate| ("frame_rate".to_owned(), rate.to_owned())).into_iter().collect()
    };
    let install = rules::tests::full();
    // The script's rate, the choice at the start, the choice now, the live limit.
    for (script_rate, start, now, limit) in [
        (60, Some("120"), Some("120"), 120),
        (30, Some("60"), Some("60"), 60),
        (30, None, None, 30),
        (30, None, Some("60"), 30),
        (60, None, Some("30"), 30),
        (60, None, Some("120"), 60),
        (60, Some("40"), Some("40"), 40),
        (60, Some("120"), Some("60"), 60),
        (60, Some("120"), Some("30"), 30),
    ] {
        let script = format!("x order1886.py --temporal dlss --frame-rate {script_rate} --live-controls 1");
        let (_, extra) = start_arguments(&script, &choice(start), &install);
        let [_, live] = live_files(&script, &choice(now), engine_rate(&script, &extra), &state).unwrap();
        let text = fs::read_to_string(live).unwrap();
        assert!(text.contains(&format!("fps_limit {limit}\n")), "{script_rate} {start:?} {now:?}: {text}");
    }
    fs::remove_dir_all(state).unwrap();
}

#[test]
fn profiles_keep_their_own_changes() {
    let store = std::env::temp_dir().join(format!("order-profiles-{}.json", std::process::id()));
    let script = "x --frame-rate 60 --vsync 1";
    let one = |key: &str, value: &str| -> Map { [(key.to_owned(), value.to_owned())].into() };
    // The file from before profiles keeps its changes.
    fs::write(&store, r#"{"frame_rate":"120"}"#).unwrap();
    assert_eq!(Profiles::load(&store).names(), ["Default", "Profile 1"]);
    assert_eq!(changed(&store)["frame_rate"], "120");
    Profiles::select(&store, DEFAULT).unwrap();
    assert!(changed(&store).is_empty());
    // The release's own value on Default starts nothing; a real change starts a profile.
    save(&store, script, &one("vsync", "on")).unwrap();
    assert_eq!(Profiles::load(&store).active, DEFAULT);
    save(&store, script, &one("vsync", "off")).unwrap();
    assert_eq!(Profiles::load(&store).active, "Profile 2");
    Profiles::create(&store, Some("Sharp")).unwrap();
    save(&store, script, &one("upscaler_sharpening", "off")).unwrap();
    assert_eq!(Profiles::create(&store, Some("sharp")), Err("profile-duplicate".into()));
    Profiles::rename(&store, "Sharper").unwrap();
    Profiles::select(&store, "Profile 2").unwrap();
    assert_eq!(changed(&store), one("vsync", "off"));
    Profiles::select(&store, "Sharper").unwrap();
    Profiles::delete(&store).unwrap();
    assert_eq!(Profiles::load(&store).names(), ["Default", "Profile 1", "Profile 2"]);
    fs::remove_file(store).unwrap();
}
