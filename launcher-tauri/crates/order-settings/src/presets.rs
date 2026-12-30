//! The graphics presets, and what the screens read about the current configuration
//! (`order.graphics`). A preset is a list of steps, best first: the first that the estimate says
//! fits this PC is taken. Every value then passes the same rules as the player's own choices.

mod advice;

use std::collections::BTreeMap;

use serde::Serialize;

pub use advice::{Assessment, Override, assess};

use crate::{
    Install, Map, Rule, check, dlss_outputs, effective,
    estimate::{self, Basis, Factor, Machine, Model, Part, Picture, Range, Resource},
    script_values,
    support::{Support, gpu_support, weak_processor},
};

/// Every setting a preset decides. The others are the player's and are never touched.
pub const PRESET_KEYS: [&str; 44] = [
    "resolution", "frame_rate", "upscaler", "upscaler_mode", "render_width", "presentation_filter",
    "dlssPreset", "reflex", "frame_generation", "frame_warp", "fg_hudless", "sr_motion_repair",
    "neural_rendering", "neural_rendering_style", "neural_rendering_strength", "neural_rendering_detail",
    "neural_rendering_local_tone", "neural_rendering_skin_detail", "neural_rendering_auto_mask",
    "neural_rendering_preset", "neural_rendering_scale", "neural_rendering_passes",
    "ambient_occlusion", "ray_traced_ambient", "reflections", "ao_power", "ao_length", "ao_rays",
    "ao_specular", "ao_march", "ao_normals", "ao_passes", "ao_radius", "reflection_strength",
    "shadow_quality", "sr_mip_bias", "motion_blur", "depth_of_field", "anisotropic_filtering",
    "upscaler_sharpening", "upscaler_sharpener", "film_grain", "chromatic_aberration", "frames_queued",
];

/// The preset names a profile may keep.
/// `compatibility` is a name too (`is_name`), but only some PCs are offered it.
pub const IDS: [&str; 6] = ["max-fps", "performance", "balanced", "quality", "ultra", "custom"];

pub(crate) fn is_name(id: &str) -> bool {
    IDS.contains(&id) || id == COMPATIBILITY.id
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Mode {
    Native,
    Quality,
    Balanced,
    Performance,
    UltraPerformance,
}

impl Mode {
    pub fn value(self) -> &'static str {
        match self {
            Self::Native => "native",
            Self::Quality => "quality",
            Self::Balanced => "balanced",
            Self::Performance => "performance",
            Self::UltraPerformance => "ultra performance",
        }
    }
}

/// Ray-traced occlusion and reflections, reflections alone, or neither.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Effects {
    All,
    Reflections,
    None,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Step {
    pub mode: Mode,
    pub effects: Effects,
    pub neural: bool,
}

const fn step(mode: Mode, effects: Effects) -> Step {
    Step { mode, effects, neural: false }
}

const fn neural(mode: Mode) -> Step {
    Step { mode, effects: Effects::All, neural: true }
}

pub struct Preset {
    pub id: &'static str,
    pub label: &'static str,
    hint: &'static str,
    /// Typical GPU time without frame generation, in ms, that a step must stay within.
    target: f64,
    steps: &'static [Step],
}

/// Ultra Quality's "about 60": the reference card at about 18 ms (55 to 60 real frames a second,
/// DLSS Quality with neural rendering) showed next to no vibration of thin objects in testing, and
/// at 36 to 40 (DLAA with neural rendering) it did. So a smaller drawn size comes before a lower
/// rate.
const ABOUT_60: f64 = 19.0;

use Effects::{All, None as Plain, Reflections};
use Mode::{Balanced, Native, Performance, Quality, UltraPerformance};

pub const PRESETS: [Preset; 5] = [
    Preset {
        id: "max-fps", label: "Max FPS", target: 8.3,
        hint: "As many real frames as possible: a small drawn size, no ray tracing, no generated frames. \
               Whether the processor can feed 120 real frames is not known. If a button sequence in \
               chapter 6 or 9 gets stuck, set Frame rate to 30 and restart.",
        steps: &[step(Performance, Plain), step(UltraPerformance, Plain)],
    },
    Preset {
        id: "performance", label: "Performance", target: 10.0,
        hint: "Speed first, with reflections where the estimated time allows them.",
        steps: &[step(Balanced, Reflections), step(Performance, Reflections), step(Performance, Plain),
            step(UltraPerformance, Plain)],
    },
    Preset {
        id: "balanced", label: "Balanced", target: 13.0,
        hint: "Ray-traced occlusion and reflections at a lower drawn size.",
        steps: &[step(Quality, All), step(Balanced, All), step(Performance, All), step(Performance, Reflections),
            step(Performance, Plain)],
    },
    Preset {
        id: "quality", label: "Quality", target: 16.7,
        hint: "The sharpest picture this PC is estimated to keep smooth.",
        steps: &[step(Native, All), step(Quality, All), step(Balanced, All), step(Performance, All),
            step(Performance, Reflections), step(Performance, Plain)],
    },
    Preset {
        id: "ultra", label: "Ultra Quality", target: ABOUT_60,
        hint: "Ray tracing and DLSS 5 neural rendering where this PC can run them, at the largest drawn \
               size estimated to keep about 60 real frames a second.",
        steps: &[neural(Native), neural(Quality), neural(Balanced), neural(Performance), step(Native, All),
            step(Quality, All), step(Balanced, All), step(Performance, All), step(Performance, Reflections),
            step(Performance, Plain)],
    },
];

/// The lowest requirements: the game's own 30 frames, its own anti-aliasing and no NVIDIA
/// runtime. Offered only where `Context::offered` finds that the PC needs it.
pub const COMPATIBILITY: Preset = Preset {
    id: "compatibility", label: "Compatibility", target: 1000.0 / 30.0,
    hint: "Lowest requirements: 30 frames a second, the game's own anti-aliasing, the smallest drawn size, no \
           ray tracing and no NVIDIA libraries.",
    steps: &[step(Native, Plain)],
};

/// Below this much memory the presets leave the larger shadow maps off.
const LITTLE_RAM_MIB: u32 = 12 * 1024;
/// Below this much video memory Compatibility is offered beside the others.
const LITTLE_VRAM_MIB: u32 = 7500;
/// Below this many threads the presets keep to 30 frames a second without ray-traced occlusion
/// or generated frames (port HW07, CPU).
const FEW_THREADS: u32 = 8;

fn few_threads(machine: &Machine) -> bool {
    machine.threads > 0 && machine.threads < FEW_THREADS
}

/// What this PC and release can do.
#[derive(Clone, Copy, Debug)]
struct Capabilities {
    dlss: bool,
    /// Frame generation, on a display that can show it and a processor that is not weak: it
    /// multiplies only the real frames the processor feeds.
    generation: bool,
    neural: bool,
    /// The release's DLSS also reconstructs to 1920x1080.
    dlss_1080: bool,
}

fn capabilities(install: &Install, machine: &Machine) -> Capabilities {
    let card = gpu_support(machine);
    let dlss = install.dlss && card.sr == Support::Yes;
    Capabilities {
        dlss,
        generation: dlss && card.fg == Support::Yes && machine.refresh_hz >= 115 && !weak_processor(machine),
        neural: dlss && install.neural && card.nr == Support::Yes,
        dlss_1080: dlss && dlss_outputs(&install.python).contains(&"1920x1080"),
    }
}

/// The largest of the game's four picture sizes the display holds. Without a display (TV off)
/// the size the profile already asks for is kept.
fn output(machine: &Machine, asked: Option<&str>) -> (u32, u32) {
    const SIZES: [(u32, u32); 4] = [(3840, 2160), (2560, 1440), (1920, 1080), (1280, 720)];
    if machine.display_w == 0 {
        let named = |(w, h): &(u32, u32)| asked == Some(format!("{w}x{h}").as_str());
        return SIZES.into_iter().find(named).unwrap_or((1920, 1080));
    }
    SIZES
        .into_iter()
        .find(|(w, h)| machine.display_w >= *w && machine.display_h >= *h)
        .unwrap_or((1280, 720))
}

/// Below the screen's picture only these sizes have the DLSS modes. At 1920x1080 every mode
/// draws 1280 px, so a release that has it there gets one of them, Quality.
fn steps(preset: &Preset, out: u32, caps: Capabilities) -> Vec<Step> {
    let mut steps: Vec<Step> = Vec::new();
    for step in preset.steps {
        if step.neural && !caps.neural {
            continue;
        }
        let mode = match step.mode {
            Native => Native,
            _ if out > 1920 => step.mode,
            _ if out == 1920 && caps.dlss_1080 => Quality,
            _ => Native,
        };
        let step = Step { mode, ..*step };
        if !steps.contains(&step) {
            steps.push(step);
        }
    }
    steps
}

/// Whether GPU times of this spread keep `fps`. Heavy scenes cost more than the typical frame, so
/// this is judged halfway from typical to high.
fn holds(time: Range, fps: f64) -> bool {
    (time.typical + time.high) / 2.0 <= 1000.0 / fps
}

/// The settings a step writes; a key that is absent means the release's own value. `generate` is
/// frame generation 2x; no preset asks for more.
fn values(preset: &Preset, step: Step, caps: Capabilities, context: &Context, generate: bool) -> Map {
    let (machine, install) = (context.machine, context.install);
    let (out, height) = context.output;
    let below = caps.dlss && step.mode != Native;
    let mut map = Map::new();
    let mut put = |key: &str, value: &str| {
        map.insert(key.to_owned(), value.to_owned());
    };
    let on = |value: bool| if value { "1" } else { "0" };
    put("resolution", &format!("{out}x{height}"));
    let few = few_threads(machine);
    let fast = preset.id == "max-fps" && machine.refresh_hz >= 90;
    put("frame_rate", if few { "30" } else if fast { "120" } else { "60" });
    put("upscaler", if caps.dlss { "dlss" } else { "fsr" });
    if caps.dlss {
        put("upscaler_mode", step.mode.value());
        put("dlssPreset", "K");
    } else {
        let width = match step.mode {
            Native => out,
            Quality | Balanced => if out == 3840 { 2560 } else { out },
            Performance | UltraPerformance => if out >= 2560 { 1920 } else { out },
        };
        put("render_width", &width.to_string());
        if width == 1920 && out > 1920 {
            put("presentation_filter", "fsr1");
        }
    }
    put("reflex", if machine.nvidia { "on" } else { "off" });
    put("frame_generation", if generate && !few { "2x" } else { "off" });
    put("frame_warp", "off");
    put("fg_hudless", "0");
    put("sr_motion_repair", "0");
    put("neural_rendering", if step.neural { "on" } else { "off" });
    // 6 GB cards and smaller: neither the larger shadow maps nor ray-traced occlusion (port HW08).
    let little_card = machine.vram_mib > 0 && machine.vram_mib < LITTLE_VRAM_MIB;
    let rays = step.effects == All && !few && !little_card;
    put("ambient_occlusion", on(rays));
    put("ray_traced_ambient", on(rays));
    put("reflections", on(step.effects != Plain));
    let little_ram = machine.ram_mib > 0 && machine.ram_mib < LITTLE_RAM_MIB;
    let plain_shadows = little_ram || little_card || ["max-fps", "performance"].contains(&preset.id);
    put("shadow_quality", if plain_shadows { "original" } else { "high" });
    put("sr_mip_bias", on(below));
    let blur = if ["max-fps", "performance"].contains(&preset.id) || below {
        "off"
    } else if install.blur {
        "auto"
    } else {
        "high"
    };
    put("motion_blur", blur);
    put("depth_of_field", if below { "off" } else { "on" });
    put("anisotropic_filtering", "on");
    put("upscaler_sharpening", "off");
    put("film_grain", "on");
    put("chromatic_aberration", "on");
    put("frames_queued", "1");
    map
}

struct Context<'a> {
    script: &'a str,
    install: &'a Install,
    machine: &'a Machine,
    model: &'static Model,
    /// The player's settings that no preset touches.
    keep: Map,
    /// The picture size presets are built for.
    output: (u32, u32),
}

/// One evaluated configuration.
struct Shape {
    picture: Picture,
    rules: BTreeMap<String, Rule>,
    parts: Vec<Part>,
}

impl Context<'_> {
    fn new<'a>(script: &'a str, changed: &Map, install: &'a Install, machine: &'a Machine) -> Context<'a> {
        let keep = changed
            .iter()
            .filter(|(key, _)| !PRESET_KEYS.contains(&key.as_str()) && !["preset", "preset_base"].contains(&key.as_str()))
            .map(|(k, v)| (k.clone(), v.clone()))
            .collect();
        let asked = effective(script, changed).rows.remove("resolution");
        let output = output(machine, asked.as_deref());
        Context { script, install, machine, model: estimate::model(), keep, output }
    }

    fn shape(&self, changed: &Map, factor: Option<Factor>) -> Shape {
        let checked = check(self.script, changed, self.install);
        let mut parts = estimate::parts(&checked.picture, self.machine, factor, self.model);
        if checked.sent.get("frame_generator").is_some_and(|value| value == "fsr") {
            estimate::unmeasured_generation(&mut parts);
        }
        Shape { picture: checked.picture, rules: checked.rules, parts }
    }

    fn with(&self, map: &Map) -> Map {
        let mut all = self.keep.clone();
        all.extend(map.clone());
        all
    }

    /// GPU ms of one real frame, and whether the memory fits, for choosing a step.
    fn judge(&self, map: &Map, neural: bool) -> (Range, bool) {
        let factor = estimate::factor(self.machine, self.model)
            .unwrap_or_else(|| estimate::fallback_factor(self.machine, self.model));
        let shape = self.shape(&self.with(map), Some(factor));
        let time = estimate::frame_total(&shape.parts, self.model);
        let fits = self.machine.vram_mib == 0 || {
            let fixed = estimate::fixed_high(&shape.parts);
            let critical = estimate::budget(self.machine.vram_mib, self.model).critical;
            let content = shape.parts.iter().filter(|part| part.key == "game");
            let content = estimate::sum(content.map(|part| part.vram));
            fixed + content.low <= critical && (!neural || fixed + content.high <= critical)
        };
        (time, fits)
    }

    /// The first step that passes, with the frames it can be shown at.
    fn choose(&self, preset: &Preset) -> Map {
        let caps = capabilities(self.install, self.machine);
        let steps = steps(preset, self.output.0, caps);
        let values = |step, generate| values(preset, step, caps, self, generate);
        let mut chosen = None;
        for &step in &steps {
            let (alone, _) = self.judge(&values(step, false), step.neural);
            // Frames are generated only from 60 real ones: from 40 or fewer, thin objects vibrated
            // in testing when the camera moved.
            let generate = preset.id != "max-fps" && caps.generation
                && holds(self.judge(&values(step, true), step.neural).0, 60.0);
            let map = values(step, generate);
            let (_, fits) = self.judge(&map, step.neural);
            chosen = Some(map);
            if alone.typical <= preset.target && fits {
                break;
            }
        }
        chosen.expect("a preset has steps")
    }

    /// The preset's settings, without those a rule would not take.
    fn build(&self, preset: &Preset) -> Map {
        let map = if preset.id == COMPATIBILITY.id { self.compatibility() } else { self.choose(preset) };
        self.accepted(map)
    }

    fn accepted(&self, mut map: Map) -> Map {
        let rules = check(self.script, &self.with(&map), self.install).rules;
        map.retain(|key, value| {
            rules.get(key).is_none_or(|rule| !rule.locked && !rule.blocked.contains_key(value))
        });
        map
    }

    /// What the game gets for each preset key; `None` where a rule keeps it from the game.
    fn gets(&self, changed: &Map) -> Vec<Option<String>> {
        let rules = check(self.script, changed, self.install).rules;
        let values = effective(self.script, changed);
        let (rows, own) = script_values(self.script);
        PRESET_KEYS
            .iter()
            .map(|&key| {
                let shown = values.rows.get(key).or_else(|| values.own.get(key));
                match rules.get(key) {
                    Some(rule) if rule.value.is_some() => rule.value.clone(),
                    Some(rule) if rule.locked => None,
                    Some(rule) if shown.is_some_and(|v| rule.blocked.contains_key(v)) => {
                        rows.get(key).or_else(|| own.get(key)).cloned()
                    }
                    _ => shown.cloned(),
                }
            })
            .collect()
    }

    /// Whether the profile runs what the preset would.
    fn matches(&self, preset_map: &Map, current: &[Option<String>]) -> bool {
        let applied = self.gets(&self.with(preset_map));
        applied.iter().zip(current).all(|pair| match pair {
            (Some(a), Some(b)) => same(a, b),
            _ => true,
        })
    }
}

/// "2" and "2.0" are one value.
pub(crate) fn same(a: &str, b: &str) -> bool {
    a == b || matches!((a.parse::<f64>(), b.parse::<f64>()), (Ok(x), Ok(y)) if x == y)
}

/// The settings a preset writes on this PC, beside the player's other choices in `changed`.
pub fn build(id: &str, script: &str, changed: &Map, install: &Install, machine: &Machine) -> Option<Map> {
    let context = Context::new(script, changed, install, machine);
    let preset = context.offered().into_iter().find(|preset| preset.id == id)?;
    Some(context.build(preset))
}

#[derive(Serialize, Debug)]
pub struct Card {
    pub id: &'static str,
    pub label: &'static str,
    pub hint: String,
    /// Every preset key; "default" is the release's own value.
    pub values: Map,
    pub facts: Vec<(&'static str, String)>,
    /// MiB.
    pub vram: [f64; 2],
    /// GPU ms per real frame: low, typical, high.
    pub ms: Option<[f64; 3]>,
    pub same_as: Option<&'static str>,
    pub recommended: bool,
    /// How sure the figures are.
    pub confidence: &'static str,
}

#[derive(Serialize, Debug)]
pub struct Slice {
    pub key: &'static str,
    pub label: &'static str,
    /// Absent where the size is not known.
    pub low: Option<f64>,
    pub typical: Option<f64>,
    pub high: Option<f64>,
    pub basis: Basis,
}

#[derive(Serialize, Debug)]
pub struct Memory {
    pub low: f64,
    pub high: f64,
    /// What the game may use; 0 where unknown.
    pub budget: f64,
    /// The marker on the track.
    pub limit: f64,
    pub total: f64,
    /// "fits", "tight", "over" or "unknown".
    pub verdict: &'static str,
    pub parts: Vec<Slice>,
    pub notes: Vec<String>,
}

#[derive(Serialize, Debug)]
pub struct Frame {
    pub low: f64,
    pub typical: f64,
    pub high: f64,
    /// Real frames a second at most.
    pub cap: u32,
    /// Frames shown for each real one.
    pub times: u32,
    /// Real frames a second the GPU allows, never counting generated ones.
    pub fps: [f64; 2],
    pub verdict: &'static str,
    pub parts: Vec<Slice>,
    pub notes: Vec<String>,
}

/// One setting's cost line.
#[derive(Serialize, Default, Debug)]
pub struct Line {
    /// "has", "adds" (off now), "difference" (against a baseline) or "none" (the note says why).
    pub mode: &'static str,
    pub against: Option<&'static str>,
    pub vram: Option<[f64; 2]>,
    pub ram: Option<[f64; 2]>,
    pub ms: Option<[f64; 3]>,
    pub vram_level: Option<&'static str>,
    pub ram_level: Option<&'static str>,
    pub gpu_level: Option<&'static str>,
    pub cpu_level: Option<&'static str>,
    pub vram_basis: Option<Basis>,
    pub ram_basis: Option<Basis>,
    pub ms_basis: Option<Basis>,
    pub note: &'static str,
    /// "supported", "recommended", "expensive", "memory", "experimental", "missing-runtime",
    /// "unsupported" or "unknown"; only the features have one.
    pub state: Option<&'static str>,
    pub reason: String,
}

#[derive(Serialize, Debug)]
pub struct Graphics {
    pub active: &'static str,
    pub base: Option<&'static str>,
    pub machine: Machine,
    pub presets: Vec<Card>,
    pub vram: Memory,
    pub ram: Memory,
    pub frame: Option<Frame>,
    pub settings: BTreeMap<&'static str, Line>,
    /// What the profile holds now, for Undo: every preset key, or "default".
    pub stored: Map,
    pub recommended: &'static str,
    /// Saved choices that are not what runs.
    pub overrides: Vec<Override>,
    /// About the settings as they are now.
    pub warnings: Vec<String>,
}

fn named(id: &str) -> Option<&'static str> {
    IDS.into_iter().chain([COMPATIBILITY.id]).find(|known| *known == id)
}

/// The preset the profile is on, and the one a custom mix started from.
fn active(context: &Context, changed: &Map, built: &[(&'static str, Map)]) -> (&'static str, Option<&'static str>) {
    let stored = changed.get("preset").and_then(|id| named(id));
    let base = changed.get("preset_base").and_then(|id| named(id)).filter(|id| *id != "custom");
    // The release's own settings are nobody's preset.
    if changed.is_empty() {
        return ("custom", None);
    }
    if stored == Some("custom") {
        return ("custom", base);
    }
    // Without a display (TV off) what the presets would be cannot be judged: the last one is kept.
    if context.machine.refresh_hz == 0
        && let Some(stored) = stored
    {
        return (stored, None);
    }
    let current = context.gets(changed);
    let fits = |(_, map): &&(&str, Map)| context.matches(map, &current);
    let kept = built.iter().filter(|(id, _)| Some(*id) == stored).find(fits);
    match kept.or_else(|| built.iter().find(fits)) {
        Some((id, _)) => (id, None),
        None => ("custom", base.or(stored)),
    }
}

fn slices(parts: &[Part], cost: impl Fn(&Part) -> estimate::Cost, unknown: bool) -> Vec<Slice> {
    parts
        .iter()
        .filter_map(|part| match cost(part) {
            Some((range, basis)) => Some(Slice { key: part.key, label: part.label, low: Some(range.low),
                typical: Some(range.typical), high: Some(range.high), basis }),
            None if unknown && part.unknown && part.vram.is_none() && part.ms.is_none() => {
                Some(Slice { key: part.key, label: part.label, low: None, typical: None, high: None, basis: Basis::Unknown })
            }
            None => None,
        })
        .collect()
}

fn vram_meter(shape: &Shape, machine: &Machine, model: &Model) -> Memory {
    let budget = estimate::budget(machine.vram_mib, model);
    let known = machine.vram_mib > 0;
    let budget = if known { budget } else { estimate::Budget::default() };
    let total = estimate::vram_total(&shape.parts, budget);
    let fixed = estimate::fixed_high(&shape.parts);
    let content = estimate::sum(shape.parts.iter().filter(|part| part.key == "game").map(|part| part.vram));
    let verdict = if !known {
        "unknown"
    } else if fixed + content.low > budget.critical {
        "over"
    } else if total.high > budget.pressure {
        "tight"
    } else {
        "fits"
    };
    let mut notes = Vec::new();
    match verdict {
        "over" => notes.push("Needs more video memory than the game is given on this card.".to_owned()),
        "tight" => notes.push("The game may reload textures during play.".to_owned()),
        "unknown" => notes.push("The card's video memory is not known.".to_owned()),
        _ => {}
    }
    notes.push("Use grows with play time until the port releases textures; other programs reduce what is free.".to_owned());
    Memory {
        low: total.low, high: total.high, budget: budget.budget, limit: budget.critical,
        total: f64::from(machine.vram_mib), verdict, parts: slices(&shape.parts, |part| part.vram, true), notes,
    }
}

fn ram_meter(shape: &Shape, machine: &Machine, model: &Model) -> Memory {
    let total = estimate::sum(shape.parts.iter().map(|part| part.ram));
    let (ram, free) = (f64::from(machine.ram_mib), f64::from(machine.ram_free_mib));
    let verdict = if ram == 0.0 || free == 0.0 {
        "unknown"
    } else if total.high > free {
        "over"
    } else if total.high > free - model.ram.guard_mib {
        "tight"
    } else {
        "fits"
    };
    let mut notes = Vec::new();
    match verdict {
        "over" => notes.push("Needs more memory than is free now. Close other programs.".to_owned()),
        "tight" => notes.push("Little memory would be left free. Close other programs.".to_owned()),
        "unknown" => notes.push("The system memory is not known.".to_owned()),
        _ => {}
    }
    notes.push(format!("Of it the game's own memory is about {:.1} GB (calculated).",
        estimate::game_memory(&shape.picture, model) / 1024.0));
    notes.push("Frame generation, DLSS 5, DLSS, reflections and ray tracing: system memory not known separately; inside the total.".to_owned());
    notes.push(model.commit_note.clone());
    Memory {
        low: total.low, high: total.high, budget: ram, limit: free, total: ram, verdict,
        parts: slices(&shape.parts, |part| part.ram, false), notes,
    }
}

fn frame_meter(shape: &Shape, machine: &Machine, model: &Model) -> Frame {
    let total = estimate::frame_total(&shape.parts, model);
    let cap = shape.picture.cap;
    let budget = 1000.0 / f64::from(cap);
    let fps = [total.high, total.low].map(|ms| if ms > 0.0 { f64::from(cap).min(1000.0 / ms) } else { f64::from(cap) });
    let verdict = if total.typical > budget {
        "over"
    } else if total.high > budget {
        "tight"
    } else {
        "fits"
    };
    let mut notes = vec!["Estimate from recordings on an RTX 5080.".to_owned()];
    if let Some(ms) = estimate::measured_in_game(&shape.picture, machine, model) {
        notes.push(format!("These exact settings were measured in a heavy scene on this card: about {ms:.0} ms."));
    }
    if !estimate::is_reference(machine, model) {
        notes.push("Scaled with NVIDIA's DLSS table; not measured on your card.".to_owned());
    }
    if shape.parts.iter().any(|part| part.unknown && part.key == "upscaler") {
        notes.push("FSR's time is not known and is not counted.".to_owned());
    }
    if shape.picture.warp {
        notes.push("Frame Warp's time is not known and is not counted.".to_owned());
    }
    notes.push("GPU limit only: whether the processor keeps up is not known.".to_owned());
    Frame {
        low: total.low, typical: total.typical, high: total.high, cap, times: shape.picture.multiplier,
        fps, verdict, parts: slices(&shape.parts, |part| part.ms, false), notes,
    }
}

/// What a picture's parts of one setting add up to.
fn own_parts(shape: &Shape, key: &str) -> (estimate::Cost, estimate::Cost, estimate::Cost, bool) {
    let parts: Vec<&Part> = shape.parts.iter().filter(|part| part.key == key).collect();
    let total = |cost: fn(&Part) -> estimate::Cost| {
        parts.iter().filter_map(|part| cost(part)).reduce(|a, b| (a.0.add(b.0), a.1.max(b.1)))
    };
    (total(|part| part.vram), total(|part| part.ram), total(|part| part.ms), !parts.is_empty())
}

struct Scales {
    budget: f64,
    ram: f64,
    frame: f64,
    threads: u32,
    model: &'static Model,
}

fn line(mode: &'static str, vram: estimate::Cost, ram: estimate::Cost, ms: estimate::Cost, scales: &Scales) -> Line {
    let level = |resource, cost: estimate::Cost, of: f64| {
        cost.and_then(|(range, _)| estimate::level(resource, range.typical, of, scales.model))
    };
    Line {
        mode,
        vram: vram.map(|(r, _)| [r.low, r.high]),
        ram: ram.map(|(r, _)| [r.low, r.high]),
        ms: ms.map(|(r, _)| [r.low, r.typical, r.high]),
        vram_level: level(Resource::Vram, vram, scales.budget),
        ram_level: level(Resource::Ram, ram, scales.ram),
        gpu_level: level(Resource::Gpu, ms, scales.frame),
        vram_basis: vram.map(|c| c.1),
        ram_basis: ram.map(|c| c.1),
        ms_basis: ms.map(|c| c.1),
        cpu_level: Some("Low"),
        ..Line::default()
    }
}

fn difference(now: estimate::Cost, base: estimate::Cost) -> estimate::Cost {
    let basis = now.map(|c| c.1).max(base.map(|c| c.1))?;
    let (now, base) = (now.map_or_else(Range::default, |c| c.0), base.map_or_else(Range::default, |c| c.0));
    let (a, b) = (now.low - base.low, now.high - base.high);
    Some((Range { low: a.min(b), typical: now.typical - base.typical, high: a.max(b) }, basis))
}

/// The settings with a cost of their own: the choice that turns each one on.
const FEATURES: [(&str, &str); 9] = [
    ("upscaler", "dlss"), ("ambient_occlusion", "1"), ("ray_traced_ambient", "1"), ("reflections", "1"),
    ("shadow_quality", "high"), ("frame_generation", "2x"), ("fg_hudless", "1"), ("neural_rendering", "on"),
    ("frame_warp", "on"),
];

/// Settings that shape everything: the baseline each is compared with.
const BASELINES: [(&str, &str, &str); 8] = [
    ("upscaler_mode", "ultra performance", "Ultra performance"),
    ("resolution", "1920x1080", "1920x1080"),
    ("render_width", "1920", "1920 px"),
    ("aspect_ratio", "original", "Original framing"),
    ("ao_rays", "1", "1 ray"),
    ("neural_rendering_scale", "default", "100%"),
    ("neural_rendering_passes", "default", "1 pass"),
    ("dlssPreset", "K", "preset K"),
];

/// Real settings whose cost cannot be told from the recordings.
const NOT_MEASURED: [&str; 27] = [
    "anisotropic_filtering", "sr_mip_bias", "sr_motion_repair", "upscaler_sharpening", "upscaler_sharpener",
    "motion_blur", "depth_of_field", "film_grain", "chromatic_aberration", "neural_rendering_style",
    "neural_rendering_strength", "neural_rendering_detail", "neural_rendering_local_tone",
    "neural_rendering_skin_detail", "neural_rendering_auto_mask", "neural_rendering_preset", "ao_power",
    "ao_length", "ao_specular", "ao_march", "ao_normals", "ao_passes", "ao_radius", "reflection_strength",
    "frames_queued", "presentation_filter", "reflex",
];

/// Critical instead of the usual level where a cost is more than what is left for it.
fn headroom(lines: &mut BTreeMap<&'static str, Line>, context: &Context, shape: &Shape) {
    let (model, machine) = (context.model, context.machine);
    let used_vram = estimate::sum(shape.parts.iter().map(|part| part.vram)).typical;
    let used_ram = estimate::sum(shape.parts.iter().map(|part| part.ram)).typical;
    let used_ms = estimate::frame_total(&shape.parts, model).typical;
    let budget = estimate::budget(machine.vram_mib, model);
    let free_ram = f64::from(machine.ram_free_mib);
    let frame = 1000.0 / f64::from(shape.picture.cap);
    for line in lines.values_mut().filter(|line| matches!(line.mode, "has" | "adds")) {
        // What a setting that is on already uses is part of the total.
        let own = |value: f64| if line.mode == "has" { value } else { 0.0 };
        if let Some([low, high]) = line.vram
            && budget.critical > 0.0
        {
            let value = (low + high) / 2.0;
            let left = budget.critical - (used_vram - own(value));
            line.vram_level = advice::critical(Resource::Vram, value, budget.budget, left, model);
        }
        if let Some([low, high]) = line.ram
            && free_ram > 0.0
        {
            let value = (low + high) / 2.0;
            let left = free_ram - (used_ram - own(value));
            line.ram_level = advice::critical(Resource::Ram, value, f64::from(machine.ram_mib), left, model);
        }
        if let Some([_, typical, _]) = line.ms {
            let left = frame - (used_ms - own(typical));
            line.gpu_level = advice::critical(Resource::Gpu, typical, frame, left, model);
        }
    }
}

fn lines(context: &Context, changed: &Map, shape: &Shape, factor: Option<Factor>, recommended: &Map)
    -> BTreeMap<&'static str, Line> {
    let model = context.model;
    let scales = Scales {
        budget: estimate::budget(context.machine.vram_mib, model).budget,
        ram: f64::from(context.machine.ram_mib),
        frame: 1000.0 / f64::from(shape.picture.cap),
        threads: context.machine.threads,
        model,
    };
    let locked = |key: &str| shape.rules.get(key).is_some_and(|rule| rule.locked);
    let alternative = |pairs: &[(&str, &str)]| {
        let mut other = changed.clone();
        other.extend(pairs.iter().map(|(k, v)| ((*k).to_owned(), (*v).to_owned())));
        context.shape(&other, factor)
    };
    let mut lines = BTreeMap::new();
    for (key, choice) in FEATURES {
        let (vram, ram, ms, has) = own_parts(shape, key);
        if has {
            lines.insert(key, line("has", vram, ram, ms, &scales));
        } else if !locked(key) {
            // Occlusion without rays adds nothing where the release switches them live.
            let pairs: &[(&str, &str)] = if key == "ambient_occlusion" {
                &[("ambient_occlusion", "1"), ("ray_traced_ambient", "1")]
            } else {
                &[(key, choice)]
            };
            let (vram, ram, ms, adds) = own_parts(&alternative(pairs), key);
            if adds {
                lines.insert(key, line("adds", vram, ram, ms, &scales));
            }
        }
    }
    headroom(&mut lines, context, shape);
    let standing = advice::Standing {
        install: context.install, machine: context.machine, rules: &shape.rules, recommended,
    };
    for (key, choice) in FEATURES {
        // A feature with no cost line still says why it is not there.
        let line = lines.entry(key).or_insert_with(|| Line { mode: "none", ..Line::default() });
        let (state, reason) =
            advice::state(key, choice, &standing, line.vram_level, line.gpu_level, factor.is_some());
        line.state = Some(state);
        line.reason = reason;
    }
    if let Some(rays) = lines.get_mut("ray_traced_ambient") {
        rays.cpu_level = Some(if scales.threads > 0 && scales.threads < 12 { "High" } else { "Medium" });
    }
    let total = |shape: &Shape, cost: fn(&Part) -> estimate::Cost| {
        shape.parts.iter().filter_map(cost).reduce(|a, b| (a.0.add(b.0), a.1.max(b.1)))
    };
    let time = |shape: &Shape| {
        total(shape, |part| part.ms).map(|(_, basis)| (estimate::frame_total(&shape.parts, model), basis))
    };
    for (key, baseline, against) in BASELINES {
        let blocked = shape.rules.get(key).is_some_and(|rule| rule.blocked.contains_key(baseline));
        if locked(key) || blocked {
            continue;
        }
        let other = alternative(&[(key, baseline)]);
        let vram = difference(total(shape, |p| p.vram), total(&other, |p| p.vram));
        let ram = difference(total(shape, |p| p.ram), total(&other, |p| p.ram));
        let ms = difference(time(shape), time(&other));
        let mut entry = line("difference", vram, ram, ms, &scales);
        entry.against = Some(against);
        lines.insert(key, entry);
    }
    let engine = match shape.picture.cap {
        cap if cap > 60 => "High",
        cap if cap > 30 => "Medium",
        _ => "Low",
    };
    lines.insert("frame_rate", Line {
        mode: "none", cpu_level: Some(engine), note: "Sets how often the work is done each second.", ..Line::default()
    });
    for key in NOT_MEASURED {
        if !locked(key) {
            lines.insert(key, Line { mode: "none", cpu_level: Some("Low"), note: "Not measured.", ..Line::default() });
        }
    }
    // Depth of field under a drawn size below the screen's is the port's experimental path.
    if shape.picture.reconstructs
        && context.install.sr_dof
        && let Some(line) = lines.get_mut("depth_of_field")
    {
        line.state = Some("experimental");
        line.reason = "Under DLSS upscaling this has not been checked on screen.".into();
    }
    lines
}

fn gigabytes(mib: f64) -> String {
    format!("{:.1}", mib / 1024.0)
}

fn facts(shape: &Shape, memory: Range, time: Option<Range>) -> Vec<(&'static str, String)> {
    let p = &shape.picture;
    let size = |width| {
        let (w, h) = Picture::scene(width, p.full_frame);
        format!("{w} x {h}")
    };
    let picture = if p.reconstructs {
        format!("{}, DLSS to {}", size(p.drawn), size(p.output.0))
    } else if p.dlss {
        format!("{}, DLAA", size(p.drawn))
    } else if p.upscaling {
        format!("{}, FSR", size(p.drawn))
    } else {
        size(p.drawn)
    };
    let mut effects = Vec::new();
    if p.rays {
        effects.push("Ray-traced occlusion");
    }
    if p.reflections {
        effects.push("reflections");
    }
    if p.shadows_high {
        effects.push("high shadows");
    }
    let effects = if effects.is_empty() { "Original".to_owned() } else { effects.join(", ") };
    let frames = if p.multiplier > 1 {
        format!("Up to {} real + {} generated a second", p.cap, p.cap * (p.multiplier - 1))
    } else {
        format!("Up to {} real FPS", p.cap)
    };
    let mut facts = vec![
        ("Draws", picture),
        ("Effects", effects),
        ("Frames", frames),
        ("Neural rendering", if p.neural { "DLSS 5" } else { "Off" }.to_owned()),
        ("Video memory, estimated", format!("{}-{} GB", gigabytes(memory.low), gigabytes(memory.high))),
    ];
    facts.push(match time {
        Some(time) => ("GPU time, estimated", format!("{:.1}-{:.1} ms", time.low, time.high)),
        None => ("GPU time", "Not known for this GPU".to_owned()),
    });
    facts
}

fn card(context: &Context, changed: &Map, preset: &'static Preset, map: &Map, factor: Option<Factor>) -> Card {
    let shape = context.shape(&context.with(map), factor);
    let machine = context.machine;
    let budget = if machine.vram_mib > 0 {
        estimate::budget(machine.vram_mib, context.model)
    } else {
        estimate::Budget::default()
    };
    let memory = estimate::vram_total(&shape.parts, budget);
    let time = factor.map(|_| estimate::frame_total(&shape.parts, context.model));
    let mut hint = preset.hint.to_owned();
    let p = &shape.picture;
    let generation = capabilities(context.install, machine).generation && preset.id != "max-fps";
    if generation && p.multiplier > 1 {
        hint += " Frames are generated because 60 real frames a second are estimated to hold: in testing, \
                 generating from 40 or fewer made thin objects vibrate when the camera moved.";
    } else if generation && map.get("frame_generation").is_some_and(|value| value == "off") {
        hint += " Frame generation is off because 60 real frames a second are not estimated to hold with \
                 it: in testing, generating from 40 or fewer made thin objects vibrate when the camera \
                 moved.";
    }
    if p.cap == 60
        && let Some(time) = time
    {
        let budget = 1000.0 / 60.0;
        if time.typical > budget {
            hint += " 60 real frames a second may not hold here; thin objects can then vibrate when the \
                     camera moves.";
        } else if time.high > budget {
            hint += " In heavy scenes 60 real frames a second may not hold; thin objects can then vibrate \
                     when the camera moves.";
        }
    }
    if few_threads(machine) && preset.id != COMPATIBILITY.id {
        hint += " This processor has fewer than 8 threads, so the preset keeps to 30 frames a second without \
                 ray-traced occlusion or generated frames.";
    }
    if preset.id == "max-fps" && machine.refresh_hz < 90 && !few_threads(machine) {
        hint += " The cap stays at 60 for this display.";
    }
    if !p.dlss && preset.id != COMPATIBILITY.id {
        hint += " DLSS is not available here, so FSR smooths the drawn picture.";
    }
    for warning in advice::warnings(&shape, machine, context.model) {
        hint = hint + " " + &warning;
    }
    let confidence = advice::confidence(p, machine, factor, context.model);
    let mut facts = facts(&shape, memory, time);
    facts.push(("Confidence", confidence.to_owned()));
    facts.push(("Would change", advice::changes(context, changed, map)));
    let values = PRESET_KEYS
        .iter()
        .map(|&key| (key.to_owned(), map.get(key).cloned().unwrap_or_else(|| "default".into())))
        .collect();
    Card {
        id: preset.id,
        label: preset.label,
        hint,
        values,
        facts,
        vram: [memory.low, memory.high],
        ms: time.map(|t| [t.low, t.typical, t.high]),
        same_as: None,
        recommended: false,
        confidence,
    }
}

/// Everything the screens show about presets and cost.
pub fn graphics(script: &str, changed: &Map, install: &Install, machine: &Machine) -> Graphics {
    let context = Context::new(script, changed, install, machine);
    let model = context.model;
    let factor = estimate::factor(machine, model);
    let offered = context.offered();
    let built: Vec<(&'static str, Map)> = offered.iter().map(|preset| (preset.id, context.build(preset))).collect();
    let mut presets: Vec<Card> = offered
        .iter()
        .zip(&built)
        .map(|(&preset, (_, map))| card(&context, changed, preset, map, factor))
        .collect();
    let recommended = context.recommended(&built);
    if let Some(card) = presets.iter_mut().find(|card| card.id == recommended) {
        card.recommended = true;
        card.hint += " Recommended for this PC.";
    }
    if let Some(quality) = presets.iter().position(|card| card.id == "quality")
        && let Some(ultra) = presets.iter().position(|card| card.id == "ultra")
        && presets[quality].values == presets[ultra].values
    {
        presets[ultra].same_as = Some("quality");
        presets[ultra].hint += " On this PC this is the same as Quality.";
    }
    let (active, base) = active(&context, changed, &built);
    let shape = context.shape(changed, factor);
    let stored = PRESET_KEYS
        .iter()
        .copied()
        .chain(["preset", "preset_base"])
        .map(|key| (key.to_owned(), changed.get(key).cloned().unwrap_or_else(|| "default".into())))
        .collect();
    let recommended_values = built.iter().find(|(id, _)| *id == recommended).map(|(_, map)| map);
    Graphics {
        active,
        base,
        presets,
        vram: vram_meter(&shape, machine, model),
        ram: ram_meter(&shape, machine, model),
        frame: factor.map(|_| frame_meter(&shape, machine, model)),
        settings: lines(&context, changed, &shape, factor, recommended_values.unwrap_or(&Map::new())),
        recommended,
        overrides: advice::overrides(script, changed, install, machine),
        warnings: advice::warnings(&shape, machine, model),
        stored,
        machine: machine.clone(),
    }
}

#[cfg(test)]
mod tests {
    use std::{fs, path::PathBuf};

    use super::*;
    use crate::{
        Profiles, allowed, changed,
        estimate::tests::owner,
        rules::tests::full,
        save, supported,
    };

    /// The newest release's arguments that matter here.
    const SCRIPT: &str = "x --render-width 3840 --output-resolution 3840x2160 --presentation-filter linear \
        --display-mode borderless --frame-rate 60 --vsync 1 --anisotropy 16 --shadow-quality high \
        --ambient-occlusion 1 --reflections 1 --reflection-coverage 1 --temporal dlss --mailbox-pacing 1 \
        --ray-traced-ambient 1 --ray-tracing-switch 1 --live-controls 1 --motion-blur auto";

    /// The cards of the design's table, with the memory their drivers report.
    const CARDS: [(&str, &str, u32); 6] = [
        ("NVIDIA GeForce RTX 5080", "blackwell", 15977),
        ("NVIDIA GeForce RTX 5090", "blackwell", 31957),
        ("NVIDIA GeForce RTX 5070", "blackwell", 11983),
        ("NVIDIA GeForce RTX 4070 Ti", "ada", 12036),
        ("NVIDIA GeForce RTX 3070", "ampere", 8025),
        ("NVIDIA GeForce RTX 3060", "ampere", 12043),
    ];

    fn machine(gpu: &str, arch: &str, vram: u32, display: (u32, u32, u32)) -> Machine {
        Machine { gpu: gpu.into(), arch: arch.into(), vram_mib: vram, nvidia: gpu.contains("NVIDIA"),
            display_w: display.0, display_h: display.1, refresh_hz: display.2, ..owner() }
    }

    /// Cards and displays beyond the table: what cannot run DLSS, small and slow screens.
    fn everywhere() -> Vec<Machine> {
        let mut machines = Vec::new();
        let others = [
            ("NVIDIA GeForce GTX 1660 SUPER", "turing", 5991),
            ("NVIDIA GeForce RTX 2060", "turing", 5991),
            ("NVIDIA GeForce RTX 4060 Laptop GPU", "ada", 7957),
            ("NVIDIA GeForce RTX 9999", "unknown", 24000),
            ("AMD Radeon RX 7900 XTX", "unknown", 24000),
            ("Intel(R) UHD Graphics", "unknown", 128),
            ("", "", 0),
        ];
        let displays = [(3840, 2160, 120), (3840, 2160, 60), (2560, 1440, 144), (1920, 1080, 240),
            (1920, 1080, 60), (1280, 720, 60), (0, 0, 0)];
        for (gpu, arch, vram) in CARDS.into_iter().chain(others) {
            for display in displays {
                machines.push(machine(gpu, arch, vram, display));
            }
        }
        machines
    }

    fn map(pairs: &[(&str, &str)]) -> Map {
        pairs.iter().map(|(k, v)| ((*k).to_owned(), (*v).to_owned())).collect()
    }

    /// What the UI sends when a card is chosen.
    fn choose(found: &Graphics, id: &str) -> Map {
        let card = found.presets.iter().find(|card| card.id == id).expect("a card");
        let mut changes = card.values.clone();
        changes.insert("preset".into(), id.into());
        changes
    }

    fn store(name: &str) -> PathBuf {
        let path = std::env::temp_dir().join(format!("order-preset-{name}-{}.json", std::process::id()));
        let _ = fs::remove_file(&path);
        path
    }

    fn look(path: &std::path::Path, script: &str) -> Graphics {
        graphics(script, &changed(path), &full(), &owner())
    }

    fn apply(path: &std::path::Path, id: &str) {
        let found = look(path, SCRIPT);
        save(path, SCRIPT, &choose(&found, id)).unwrap();
    }

    fn shown(script: &str, values: &Map) -> Map {
        let values = effective(script, values);
        values.rows.into_iter().chain(values.own).collect()
    }

    /// Without generated frames: what the GPU does for one real frame.
    fn real_time(found: &Graphics, id: &str, machine: &Machine) -> f64 {
        let card = found.presets.iter().find(|card| card.id == id).expect("a card");
        let mut values = map(&[]);
        values.extend(card.values.iter().filter(|(_, v)| *v != "default").map(|(k, v)| (k.clone(), v.clone())));
        values.insert("frame_generation".into(), "off".into());
        let picture = check(SCRIPT, &values, &full()).picture;
        let model = estimate::model();
        let factor = estimate::factor(machine, model).expect("a listed card");
        estimate::frame_total(&estimate::parts(&picture, machine, Some(factor), model), model).typical
    }

    /// Id; mode, ray tracing, reflections, frames, neural, cap; GPU ms; video and system memory MiB.
    type Golden = (&'static str, [&'static str; 6], [f64; 3], [f64; 2], [f64; 2]);

    #[test]
    fn golden_presets() {
        let found = graphics(SCRIPT, &Map::new(), &full(), &owner());
        let rows: [Golden; 5] = [
            ("max-fps", ["performance", "0", "0", "off", "off", "120"], [1.93, 2.67, 3.50], [2171.0, 5868.0], [9407.0, 11007.0]),
            ("performance", ["balanced", "0", "1", "2x", "off", "60"], [4.76, 5.87, 7.48], [3021.0, 6718.0], [9495.0, 11095.0]),
            ("balanced", ["quality", "1", "1", "2x", "off", "60"], [6.52, 9.14, 11.68], [4086.0, 7783.0], [9875.0, 11475.0]),
            ("quality", ["native", "1", "1", "off", "off", "60"], [9.55, 14.67, 18.58], [4615.0, 8315.0], [10437.0, 12037.0]),
            ("ultra", ["quality", "1", "1", "off", "on", "60"], [15.15, 17.99, 20.17], [4142.0, 8106.0], [9875.0, 11475.0]),
        ];
        for (id, expected, ms, vram, ram) in rows {
            let card = found.presets.iter().find(|card| card.id == id).unwrap();
            let v = &card.values;
            let value = |key: &str, usual: &str| if v[key] == "default" { usual.to_owned() } else { v[key].clone() };
            let got = [v["upscaler_mode"].clone(), value("ray_traced_ambient", "0"), v["reflections"].clone(),
                v["frame_generation"].clone(), v["neural_rendering"].clone(), v["frame_rate"].clone()];
            assert_eq!(got, expected, "{id}");
            let time = card.ms.unwrap();
            assert!(time.iter().zip(ms).all(|(a, b)| (a - b).abs() <= 0.1), "{id} {time:?}");
            assert!(card.vram.iter().zip(vram).all(|(a, b)| (a - b).abs() <= 10.0), "{id} {:?}", card.vram);
            let applied = graphics(SCRIPT, &choose(&found, id).into_iter().filter(|(_, v)| v != "default").collect(), &full(), &owner());
            assert_eq!(applied.active, id);
            assert!((applied.ram.low - ram[0]).abs() <= 10.0 && (applied.ram.high - ram[1]).abs() <= 10.0,
                "{id} ram {} {}", applied.ram.low, applied.ram.high);
        }
        assert_eq!(found.active, "custom");
    }

    #[test]
    fn small_pcs_get_presets_they_can_hold() {
        let of = |machine: &Machine, install: &Install, id: &str| {
            let found = graphics(SCRIPT, &Map::new(), install, machine);
            found.presets.iter().find(|card| card.id == id).expect("a card").values.clone()
        };
        let row = |values: &Map, keys: [&str; 4]| keys.map(|key| values[key].clone());
        let keys = ["shadow_quality", "ambient_occlusion", "frame_rate", "frame_generation"];

        // 6 GB: neither the larger shadow maps nor ray-traced occlusion, on any preset.
        let small = machine("NVIDIA GeForce RTX 2060", "turing", 5991, (2560, 1440, 144));
        for id in ["balanced", "quality", "ultra"] {
            assert_eq!(row(&of(&small, &full(), id), keys)[..2], ["original", "0"], "{id}");
        }
        // Fewer than 8 threads: 30 frames, no ray-traced occlusion, no generated frames.
        let few = Machine { threads: 4, ..machine("NVIDIA GeForce RTX 5080", "blackwell", 15977, (2560, 1440, 144)) };
        for id in ["balanced", "quality", "ultra"] {
            assert_eq!(row(&of(&few, &full(), id), keys)[1..], ["0", "30", "off"], "{id}");
        }

        // A 1920x1080 screen has a mode below DLAA only where the release's DLSS has it.
        let screen = machine("NVIDIA GeForce RTX 3050", "ampere", 8025, (1920, 1080, 60));
        let mut newer = full();
        newer.python += "'dlss-output=1920x1080'";
        assert_eq!(of(&screen, &full(), "balanced")["upscaler_mode"], "native");
        assert_eq!(of(&screen, &newer, "balanced")["upscaler_mode"], "quality");
        let chosen = map(&[("resolution", "1920x1080"), ("upscaler", "dlss"), ("upscaler_mode", "performance")]);
        let (_, extra) = crate::rules::start_arguments(SCRIPT, &chosen, &newer);
        assert!(extra.join(" ").contains("--render-width 1280 --output-resolution 1920x1080 --dlss-output 1920x1080"),
            "{extra:?}");
        let (_, extra) = crate::rules::start_arguments(SCRIPT, &chosen, &full());
        assert!(!extra.join(" ").contains("--dlss-output 1920x1080"), "{extra:?}");
    }

    #[test]
    fn a_cap_that_heavy_scenes_miss_is_said() {
        let said = |machine: &Machine, words: &str| -> Vec<&str> {
            let found = graphics(SCRIPT, &Map::new(), &full(), machine);
            found.presets.iter().filter(|card| card.hint.contains(words)).map(|card| card.id).collect()
        };
        // Quality is 14.7 ms typical and 18.6 high; Ultra, with neural rendering, about 18.
        assert_eq!(said(&owner(), "In heavy scenes"), ["quality"]);
        assert_eq!(said(&owner(), "may not hold here"), ["ultra"]);
        assert_eq!(said(&owner(), "Frames are generated because"), ["performance", "balanced"]);
        assert_eq!(said(&owner(), "Frame generation is off because"), ["quality", "ultra"]);
        assert_eq!(said(&owner(), "40 or fewer"), ["performance", "balanced", "quality", "ultra"]);
        // At 60 Hz nothing is generated, so nothing is said of it.
        assert!(said(&Machine { refresh_hz: 60, ..owner() }, "40 or fewer").is_empty());
    }

    #[test]
    fn frames_are_generated_only_from_60_that_hold() {
        for machine in everywhere() {
            let found = graphics(SCRIPT, &Map::new(), &full(), &machine);
            for card in &found.presets {
                let at = format!("{} {}", card.id, machine.gpu);
                assert!(["off", "2x", "default"].contains(&card.values["frame_generation"].as_str()), "{at}");
                let rates: &[&str] = if card.id == "compatibility" { &["30"] } else { &["60", "120"] };
                assert!(rates.contains(&card.values["frame_rate"].as_str()), "{at}");
                if card.values["frame_generation"] == "2x"
                    && let Some([_, typical, high]) = card.ms
                {
                    assert!(holds(Range { low: 0.0, typical, high }, 60.0), "{at} {typical} {high}");
                }
            }
        }
    }

    /// The design's table of modes on other cards: Max FPS to Ultra, "+" where neural rendering runs.
    #[test]
    fn modes_on_other_cards() {
        let table = [
            (1, ["P", "B", "Q", "N", "N+"], ["P", "B", "Q", "N", "N+"]),
            (2, ["P", "B", "Q", "Q", "Q"], ["P", "B", "Q", "N", "Q+"]),
            (3, ["P", "B", "Q", "Q", "Q"], ["P", "B", "Q", "N", "N"]),
            (4, ["P", "B", "P", "B", "Q"], ["P", "B", "Q", "Q", "N"]),
            (5, ["U", "U", "P", "P", "P"], ["P", "B", "B", "Q", "Q"]),
        ];
        for (card, large, small) in table {
            let (gpu, arch, vram) = CARDS[card];
            for (display, expected) in [((3840, 2160, 120), large), ((2560, 1440, 144), small)] {
                let machine = machine(gpu, arch, vram, display);
                let found = graphics(SCRIPT, &Map::new(), &full(), &machine);
                let got: Vec<String> = found.presets.iter().map(|card| {
                    let mode = card.values["upscaler_mode"][..1].to_ascii_uppercase();
                    let neural = if card.values["neural_rendering"] == "on" { "+" } else { "" };
                    mode + neural
                }).collect();
                assert_eq!(got, expected, "{gpu} {display:?}");
            }
        }
    }

    #[test]
    fn every_preset_is_complete() {
        for machine in everywhere() {
            for preset in &PRESETS {
                let values = build(preset.id, SCRIPT, &Map::new(), &full(), &machine).unwrap();
                assert!(values.iter().all(|(k, v)| PRESET_KEYS.contains(&k.as_str()) && allowed(k, v)), "{values:?}");
                let checked = check(SCRIPT, &values, &full());
                for (key, value) in &values {
                    let rule = checked.rules.get(key);
                    assert!(rule.is_none_or(|rule| !rule.locked && !rule.blocked.contains_key(value)), "{key}");
                    let forced = rule.and_then(|rule| rule.value.as_ref()).unwrap_or(value);
                    assert!(checked.sent.get(key).is_none_or(|sent| sent == forced), "{} {key}", preset.id);
                }
                // What the preset leaves to the release is either never decided or ruled out.
                let decided = ["resolution", "frame_rate", "upscaler", "reflex", "neural_rendering", "ambient_occlusion",
                    "reflections", "shadow_quality", "anisotropic_filtering", "film_grain", "chromatic_aberration",
                    "frames_queued"];
                for key in decided {
                    let rule = checked.rules.get(key);
                    assert!(values.contains_key(key) || rule.is_some_and(|rule| rule.locked || !rule.blocked.is_empty()),
                        "{} {key} {}", preset.id, machine.gpu);
                }
            }
        }
    }

    #[test]
    fn presets_have_no_waste() {
        for machine in everywhere() {
            let found = graphics(SCRIPT, &Map::new(), &full(), &machine);
            // "RTX 9999" stands for a generation not yet known: it is not put on the lowest path.
            let rtx = machine.gpu.contains("RTX") && machine.nvidia;
            for card in found.presets.iter().filter(|card| card.id != "compatibility") {
                let is = |key: &str, value: &str| card.values[key] == value;
                let at = format!("{} {} {}x{}@{}", card.id, machine.gpu, machine.display_w, machine.display_h, machine.refresh_hz);
                let generates = ["2x", "3x", "4x"].iter().any(|n| is("frame_generation", n));
                assert!(!is("ray_traced_ambient", "1") || is("ambient_occlusion", "1"), "{at}");
                assert!(!generates || !is("frame_warp", "on"), "{at}");
                assert!(!generates || machine.refresh_hz >= 115 && rtx, "{at}");
                assert!(!generates || card.id != "max-fps", "{at}");
                assert!(!is("neural_rendering", "on") || rtx && machine.arch == "blackwell" && card.id == "ultra", "{at}");
                assert!(!is("frame_rate", "120") || card.id == "max-fps", "{at}");
                assert!(!is("frame_rate", "40") && !is("frame_generation", "3x") && !is("frame_generation", "4x"), "{at}");
                assert!(rtx || is("upscaler", "fsr") && is("upscaler_mode", "default") && is("dlssPreset", "default"), "{at}");
                assert!(!rtx || is("upscaler", "dlss"), "{at}");
                // No post effect the drawn size cannot have, and no mip bias without upscaling.
                let below = !is("upscaler_mode", "native") && !is("upscaler_mode", "default");
                assert!(!below || is("depth_of_field", "off"), "{at}");
                assert!(below || !is("sr_mip_bias", "1"), "{at}");
            }
        }
    }

    #[test]
    fn presets_rise_in_cost() {
        for (gpu, arch, vram) in CARDS {
            for display in [(3840, 2160, 120), (2560, 1440, 144)] {
                let machine = machine(gpu, arch, vram, display);
                let found = graphics(SCRIPT, &Map::new(), &full(), &machine);
                let times: Vec<f64> = PRESETS.iter().map(|preset| real_time(&found, preset.id, &machine)).collect();
                assert!(times.windows(2).all(|pair| pair[1] >= pair[0] - 1e-9), "{gpu} {display:?} {times:?}");
            }
        }
    }

    #[test]
    fn compatibility_is_offered_only_where_it_is_needed() {
        let ids = |machine: &Machine| -> Vec<&str> {
            graphics(SCRIPT, &Map::new(), &full(), machine).presets.iter().map(|card| card.id).collect()
        };
        assert_eq!(ids(&owner()), ["max-fps", "performance", "balanced", "quality", "ultra"]);
        assert_eq!(build("compatibility", SCRIPT, &Map::new(), &full(), &owner()), None);
        for machine in [
            machine("NVIDIA GeForce RTX 2060", "turing", 5991, (1920, 1080, 60)),
            machine("NVIDIA GeForce GTX 1660", "turing", 8025, (1920, 1080, 60)),
            Machine { ram_mib: 7680, ..owner() },
        ] {
            assert_eq!(ids(&machine)[0], "compatibility", "{machine:?}");
            let map = build("compatibility", SCRIPT, &Map::new(), &full(), &machine).unwrap();
            assert_eq!((map["frame_rate"].as_str(), map["upscaler"].as_str()), ("30", "off"));
            assert_eq!(map["render_width"], "1280");
            let checked = check(SCRIPT, &map, &full());
            assert!(map.iter().all(|(key, value)| allowed(key, value)
                && checked.rules.get(key).is_none_or(|rule| !rule.locked && !rule.blocked.contains_key(value))));
        }
        assert!(allowed("preset", "compatibility") && allowed("preset_base", "compatibility"));
    }

    #[test]
    fn a_weak_processor_and_little_memory_are_said_not_enforced() {
        let weak = Machine { physical_cores: Some(4), threads: 8, ..owner() };
        let found = graphics(SCRIPT, &Map::new(), &full(), &weak);
        let usual = graphics(SCRIPT, &Map::new(), &full(), &owner());
        assert!(found.presets.iter().all(|card| card.hint.contains("This processor may not feed")));
        assert!(found.presets.iter().all(|card| card.values["frame_generation"] != "2x"));
        assert!(usual.presets.iter().any(|card| card.values["frame_generation"] == "2x"));
        for (a, b) in found.presets.iter().zip(&usual.presets) {
            // Which of the three the rules keep follows from whether frames are generated.
            let rest = |values: &Map| {
                let mut values = values.clone();
                values.retain(|key, _| !["frame_generation", "fg_hudless", "frame_warp"].contains(&key.as_str()));
                values
            };
            assert_eq!(rest(&a.values), rest(&b.values), "{}", a.id);
        }
        assert!(usual.presets.iter().all(|card| !card.hint.contains("processor may not")));
        assert!(usual.warnings.is_empty());
        let little = Machine { ram_mib: 7680, ..owner() };
        let found = graphics(SCRIPT, &Map::new(), &full(), &little);
        assert!(found.warnings.iter().any(|warning| warning.contains("more memory than this PC has")));
        assert!(found.presets.iter().all(|card| card.values["shadow_quality"] == "original"));
    }

    #[test]
    fn a_dark_display_keeps_the_size_and_the_preset() {
        let path = store("tv");
        apply(&path, "balanced");
        let off = Machine { display_w: 0, display_h: 0, refresh_hz: 0, ..owner() };
        let found = graphics(SCRIPT, &changed(&path), &full(), &off);
        assert_eq!(found.active, "balanced");
        assert!(found.presets.iter().all(|card| card.values["resolution"] == "3840x2160"));
        assert!(found.warnings.iter().any(|warning| warning.starts_with("No display")));
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn saved_choices_and_what_runs_are_told_apart() {
        let older = machine("NVIDIA GeForce RTX 3080", "ampere", 10067, (3840, 2160, 120));
        let mine = map(&[("neural_rendering", "on"), ("frame_generation", "2x"), ("film_grain", "off")]);
        let found = graphics(SCRIPT, &mine, &full(), &older);
        let told: Vec<(&str, &str)> =
            found.overrides.iter().map(|o| (o.key.as_str(), o.effective.as_str())).collect();
        assert_eq!(told, [("frame_generation", "not on this card"), ("neural_rendering", "not on this card")]);
        assert_eq!(found.stored["neural_rendering"], "on", "the choice is kept");
        assert_eq!(found.settings["neural_rendering"].state, Some("unsupported"));
        assert!(found.settings["neural_rendering"].reason.contains("RTX 50"));
        assert!(graphics(SCRIPT, &mine, &full(), &owner()).overrides.is_empty());
    }

    #[test]
    fn features_stand_by_what_limits_them() {
        let state = |machine: &Machine, install: &Install, key: &str| {
            graphics(SCRIPT, &Map::new(), install, machine).settings[key].state.unwrap()
        };
        assert_eq!(state(&owner(), &full(), "reflections"), "recommended");
        // Neural rendering would take more time than a frame has left: expensive, still selectable.
        assert_eq!(state(&owner(), &full(), "neural_rendering"), "expensive");
        let found = graphics(SCRIPT, &Map::new(), &full(), &owner());
        assert_eq!(found.settings["neural_rendering"].gpu_level, Some("Critical"));
        assert!(!check(SCRIPT, &Map::new(), &full()).rules.get("neural_rendering").is_some_and(|rule| rule.locked));
        let none = Install { neural: false, ..full() };
        assert_eq!(state(&owner(), &none, "neural_rendering"), "missing-runtime");
        let older = machine("NVIDIA GeForce RTX 3060", "ampere", 12043, (3840, 2160, 120));
        assert_eq!(state(&older, &full(), "frame_generation"), "unsupported");
        let future = machine("NVIDIA GeForce RTX 6080", "unknown", 16000, (3840, 2160, 120));
        assert_eq!(state(&future, &full(), "neural_rendering"), "unknown");
        let found = graphics(SCRIPT, &Map::new(), &full(), &future);
        assert!(found.presets.iter().all(|card| card.values["upscaler"] == "dlss"));
    }

    #[test]
    fn custom_inherits_everything() {
        let path = store("custom");
        apply(&path, "quality");
        let quality = changed(&path);
        assert_eq!(quality["preset"], "quality");
        let found = look(&path, SCRIPT);
        assert_eq!((found.active, found.base), ("quality", None));
        let mut to_custom = choose(&found, "quality");
        to_custom.retain(|_, value| value != "default");
        to_custom.insert("preset".into(), "custom".into());
        to_custom.insert("preset_base".into(), "quality".into());
        save(&path, SCRIPT, &to_custom).unwrap();
        let custom = changed(&path);
        assert_eq!(shown(SCRIPT, &custom), shown(SCRIPT, &quality));
        let found = look(&path, SCRIPT);
        assert_eq!((found.active, found.base), ("custom", Some("quality")));
        save(&path, SCRIPT, &map(&[("film_grain", "off")])).unwrap();
        let edited = changed(&path);
        let differs: Vec<String> = shown(SCRIPT, &quality).iter()
            .filter(|(key, value)| shown(SCRIPT, &edited).get(*key) != Some(*value))
            .map(|(key, _)| key.clone()).collect();
        assert_eq!(differs, ["film_grain"]);
        assert_eq!((edited["preset"].as_str(), edited["preset_base"].as_str()), ("custom", "quality"));
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn an_edit_makes_custom() {
        let path = store("edit");
        apply(&path, "quality");
        assert_eq!(Profiles::load(&path).active, "Profile 1");
        // A value saved again, or a control, is no edit of the preset.
        let held = changed(&path);
        save(&path, SCRIPT, &map(&[("shadow_quality", "high"), ("frames_queued", "1")])).unwrap();
        assert_eq!(changed(&path), held);
        save(&path, SCRIPT, &map(&[("mouse_look", "0")])).unwrap();
        assert_eq!(changed(&path)["preset"], "quality");
        assert_eq!(look(&path, SCRIPT).active, "quality");
        save(&path, SCRIPT, &map(&[("shadow_quality", "original")])).unwrap();
        let found = changed(&path);
        assert_eq!((found["preset"].as_str(), found["preset_base"].as_str()), ("custom", "quality"));
        // Naming a preset again replaces the mix.
        apply(&path, "balanced");
        assert_eq!(look(&path, SCRIPT).active, "balanced");
        assert_eq!(changed(&path)["mouse_look"], "0");
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn undo_restores_the_stored_values() {
        let path = store("undo");
        let mine = map(&[("frame_generation", "2x"), ("frame_warp", "on"), ("motion_blur", "high"),
            ("reflex", "boost"), ("upscaler", "auto"), ("upscaler_sharpening", "0.5")]);
        Profiles::import(&path, "Old mix", mine.clone()).unwrap();
        let found = look(&path, SCRIPT);
        // A mix made before presets keeps its values and is Custom.
        assert_eq!((found.active, found.base), ("custom", None));
        assert_eq!(changed(&path), mine);
        let before = found.stored.clone();
        save(&path, SCRIPT, &choose(&found, "performance")).unwrap();
        assert_eq!(look(&path, SCRIPT).active, "performance");
        save(&path, SCRIPT, &before).unwrap();
        assert_eq!(changed(&path), mine);
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn another_release_keeps_the_preset() {
        let path = store("release");
        apply(&path, "quality");
        let other = "x --output-resolution 1920x1080 --frame-rate 30 --temporal off --shadow-quality original";
        let held = changed(&path);
        let (here, there) = (shown(SCRIPT, &held), shown(other, &held));
        for key in PRESET_KEYS.iter().filter(|key| held.contains_key(**key)) {
            assert_eq!(here.get(*key), there.get(*key), "{key}");
        }
        assert_eq!(look(&path, other).active, "quality");
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn old_files_load() {
        let found = graphics(SCRIPT, &Map::new(), &full(), &owner());
        let mut values = choose(&found, "balanced");
        values.retain(|key, value| value != "default" && key != "preset");
        assert_eq!(graphics(SCRIPT, &values, &full(), &owner()).active, "balanced");
        // An old in-game menu drops the two keys; the values still name the preset.
        values.insert("preset".into(), "quality".into());
        assert_eq!(graphics(SCRIPT, &values, &full(), &owner()).active, "balanced");
        assert!(!allowed("preset", "fastest") && !allowed("preset_base", "custom"));
        assert!(PRESET_KEYS.iter().all(|key| supported().settings.contains_key(*key)
            || supported().own.iter().any(|spec| spec.key == *key)));
    }

    #[test]
    fn unknown_gpu_has_no_time() {
        let machine = machine("NVIDIA GeForce RTX 9999", "blackwell", 24000, (3840, 2160, 120));
        let found = graphics(SCRIPT, &Map::new(), &full(), &machine);
        assert!(found.frame.is_none() && found.presets.len() == 5);
        assert!(found.presets.iter().all(|card| card.ms.is_none() && card.values["upscaler"] == "dlss"));
        assert!(found.settings.values().all(|line| line.ms.is_none()));
    }

    /// With ORDER1886_PROJECT and ORDER1886_PRESETS set: the command line of every preset on every
    /// simulated PC for real releases, to be checked with the releases' own validators.
    #[test]
    fn command_lines_of_presets_for_real_releases() {
        let (Some(project), Ok(out)) = (std::env::var_os("ORDER1886_PROJECT"), std::env::var("ORDER1886_PRESETS"))
        else {
            return;
        };
        let mut lines = String::new();
        for entry in fs::read_dir(std::path::Path::new(&project).join("releases")).unwrap().flatten() {
            let id = entry.file_name().into_string().unwrap();
            let Ok(script) = fs::read_to_string(entry.path().join(format!("Play-{id}.cmd"))) else { continue };
            let install = Install::read(&entry.path(), &script);
            let Some(call) = script.lines().find(|line| line.contains("order1886.py\"")) else { continue };
            for machine in everywhere() {
                for preset in &PRESETS {
                    let map = build(preset.id, &script, &Map::new(), &install, &machine).unwrap();
                    let (_, extra) = crate::start_arguments(&script, &map, &install);
                    lines += &format!("{id}\t{call} {}\n", extra.join(" "));
                }
            }
        }
        fs::write(out, lines).unwrap();
    }

    /// The design's limit: under 50 ms in a release build.
    #[test]
    #[ignore = "timing"]
    fn graphics_is_quick() {
        let started = std::time::Instant::now();
        for _ in 0..20 {
            graphics(SCRIPT, &Map::new(), &full(), &owner());
        }
        let each = started.elapsed().as_secs_f64() * 1000.0 / 20.0;
        println!("graphics(): {each:.2} ms");
        assert!(each < 50.0);
    }
}
