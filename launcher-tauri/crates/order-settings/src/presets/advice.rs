//! What the screens say beside the presets: which preset suits this PC, what is asked for but not
//! what runs, what to watch out for, how sure the figures are and how each feature stands.
//! Nothing here changes a value.

use std::collections::BTreeMap;

use serde::Serialize;

use super::{COMPATIBILITY, Context, LITTLE_VRAM_MIB, PRESET_KEYS, Preset, Shape, capabilities, same};
use crate::{
    Install, Libraries, Machine, Map, Rule, check,
    estimate::{self, Factor, Model, Picture, Resource},
    providers, script_values,
    support::{Support, gpu_support, newer_generation, weak_processor},
};

const ROOMY_VRAM_MIB: u32 = 11 * 1024;

/// Recorded runs committed 13.0 to 14.4 GiB (`order-model.json`, `commit_note`).
const COMMIT_NEEDED_MIB: u32 = 14 * 1024;

impl Context<'_> {
    /// The presets this PC is offered, the lightest first.
    pub(super) fn offered(&self) -> Vec<&'static Preset> {
        let little = |mib: u32, limit: u32| mib > 0 && mib < limit;
        let compatibility = !capabilities(self.install, self.machine).dlss
            || little(self.machine.vram_mib, LITTLE_VRAM_MIB)
            || little(self.machine.ram_mib, super::LITTLE_RAM_MIB);
        compatibility.then_some(&COMPATIBILITY).into_iter().chain(&super::PRESETS).collect()
    }

    pub(super) fn compatibility(&self) -> Map {
        let (width, height) = self.output;
        let (width, height) = if width > 1920 { (1920, 1080) } else { (width, height) };
        let size = format!("{width}x{height}");
        [
            ("resolution", size.as_str()),
            ("frame_rate", "30"),
            ("upscaler", "off"),
            ("render_width", "1280"),
            ("presentation_filter", if width > 1280 { "fsr1" } else { "linear" }),
            ("reflex", "off"),
            ("frame_generation", "off"),
            ("frame_warp", "off"),
            ("fg_hudless", "0"),
            ("sr_motion_repair", "0"),
            ("neural_rendering", "off"),
            ("ambient_occlusion", "0"),
            ("ray_traced_ambient", "0"),
            ("reflections", "0"),
            ("shadow_quality", "original"),
            ("sr_mip_bias", "0"),
            ("motion_blur", "off"),
            ("depth_of_field", "off"),
            ("anisotropic_filtering", "off"),
            ("upscaler_sharpening", "off"),
            ("film_grain", "on"),
            ("chromatic_aberration", "on"),
            ("frames_queued", "1"),
        ]
        .into_iter()
        .map(|(key, value)| (key.to_owned(), value.to_owned()))
        .collect()
    }

    /// The first preset from Quality downwards that holds its rate also in heavy scenes and fits
    /// the memory. Ultra Quality is a choice, never a recommendation.
    pub(super) fn recommended(&self, built: &[(&'static str, Map)]) -> &'static str {
        let of = |id: &str| built.iter().find(|(known, _)| *known == id);
        let lowest = if of(COMPATIBILITY.id).is_some() { COMPATIBILITY.id } else { "max-fps" };
        // A card nothing is known about is not judged by the stand-in figure. A coming
        // generation is, and one with much memory is not put on the lowest path.
        if estimate::factor(self.machine, self.model).is_none() && !newer_generation(self.machine) {
            return if self.machine.vram_mib >= ROOMY_VRAM_MIB { "performance" } else { lowest };
        }
        let suits = |id: &str, fps: f64| {
            of(id).is_some_and(|(_, map)| {
                let (time, fits) = self.judge(map, false);
                fits && time.high <= 1000.0 / fps
            })
        };
        ["quality", "balanced", "performance", "max-fps"]
            .into_iter()
            .find(|id| suits(id, 60.0))
            .unwrap_or(lowest)
    }
}

/// What to watch out for with these settings on this PC.
pub(super) fn warnings(shape: &Shape, machine: &Machine, model: &Model) -> Vec<String> {
    let mut found = Vec::new();
    let cap = shape.picture.cap;
    if weak_processor(machine) && cap >= 60 {
        found.push(format!("This processor may not feed {cap} real frames a second; the game's processor cost is not measured."));
    }
    if machine.vram_mib > 0 {
        let content = estimate::sum(shape.parts.iter().filter(|part| part.key == "game").map(|part| part.vram));
        if estimate::fixed_high(&shape.parts) + content.low > estimate::budget(machine.vram_mib, model).critical {
            found.push("Needs more video memory than the game is given on this card.".into());
        }
    }
    let ram = estimate::sum(shape.parts.iter().map(|part| part.ram));
    if machine.ram_mib > 0 && ram.high + model.ram.guard_mib > f64::from(machine.ram_mib) {
        found.push("The game is estimated to need more memory than this PC has beside Windows. Close other programs.".into());
    }
    if machine.commit_free_mib.is_some_and(|free| free < COMMIT_NEEDED_MIB) {
        found.push("Windows has little memory left to commit (page file); recorded runs peaked at 13-14 GB.".into());
    }
    if machine.display_w == 0 {
        found.push("No display was detected: sizes follow the current Resolution and no frames are generated.".into());
    }
    found
}

/// How sure the figures for this PC are.
pub(super) fn confidence(picture: &Picture, machine: &Machine, factor: Option<Factor>, model: &Model) -> &'static str {
    match factor {
        None => "Unknown: GPU time is not known for this card",
        Some(_) if estimate::measured_in_game(picture, machine, model).is_some() => "Measured with these settings on this card",
        Some(factor) if factor.reference => "Good: estimated from recordings on this card model",
        Some(factor) if factor.official => "Fair: scaled from an RTX 5080, not measured on this card",
        Some(_) => "Low: scaled from an RTX 5080 through an interpolated or laptop factor",
    }
}

fn label(key: &str) -> String {
    let named = match key {
        "dlssPreset" => "DLSS preset".to_owned(),
        "fg_hudless" => "Clean HUD pictures".to_owned(),
        "sr_mip_bias" => "Sharper textures".to_owned(),
        _ => key.replace('_', " "),
    };
    let mut letters = named.chars();
    letters.next().map(|first| first.to_uppercase().chain(letters).collect()).unwrap_or_default()
}

/// What choosing the preset would change of what the game gets now.
pub(super) fn changes(context: &Context, changed: &Map, map: &Map) -> String {
    let before = context.gets(changed);
    let after = context.gets(&context.with(map));
    let found: Vec<String> = PRESET_KEYS
        .iter()
        .zip(before.iter().zip(&after))
        .filter_map(|(key, pair)| match pair {
            (Some(a), Some(b)) if !same(a, b) => Some(format!("{} {a} to {b}", label(key))),
            _ => None,
        })
        .collect();
    if found.is_empty() { "Nothing".into() } else { found.join("; ") }
}

/// A saved choice that is not what runs.
#[derive(Serialize, Debug, PartialEq)]
pub struct Override {
    pub key: String,
    pub label: String,
    pub requested: String,
    pub effective: String,
    pub reason: String,
}

/// Why this card cannot run the choice, if it cannot.
fn card_refuses(key: &str, value: &str, install: &Install, machine: &Machine) -> Option<&'static str> {
    let card = gpu_support(machine);
    if key == "neural_rendering" && install.community_neural() {
        return None;
    }
    if key == "frame_generation" && matches!(value, "3x" | "4x") && install.unlocks() {
        return None;
    }
    let support = match (key, value) {
        ("upscaler", "dlss") => card.sr,
        ("frame_generation", "2x") => card.fg,
        ("frame_generation", "3x" | "4x") => card.mfg,
        ("neural_rendering", "on") => card.nr,
        _ => return None,
    };
    match support {
        Support::No(why) if !machine.gpu.is_empty() => Some(why),
        _ => None,
    }
}

/// Saved choices beside what the rules and the card give the game. The store keeps the choice.
pub(super) fn overrides(script: &str, changed: &Map, install: &Install, machine: &Machine) -> Vec<Override> {
    let rules = check(script, changed, install).rules;
    let (mut base, own) = script_values(script);
    base.extend(own);
    let release = |key: &str| base.get(key).cloned().unwrap_or_else(|| "the release's own".into());
    changed
        .iter()
        .filter(|(key, _)| !["preset", "preset_base", "dlss5"].contains(&key.as_str()))
        .filter_map(|(key, requested)| {
            let ruled = rules.get(key).and_then(|rule| match &rule.value {
                Some(value) => Some((value.clone(), rule.note.clone())),
                None => match rule.blocked.get(requested) {
                    Some(why) => Some((release(key), why.clone())),
                    None => rule.locked.then(|| ("not used".to_owned(), rule.note.clone())),
                },
            });
            let found = ruled.or_else(|| {
                card_refuses(key, requested, install, machine).map(|why| ("not on this card".to_owned(), why.to_owned()))
            });
            let (effective, reason) = found.filter(|(effective, _)| !same(effective, requested))?;
            Some(Override { key: key.clone(), label: label(key), requested: requested.clone(), effective, reason })
        })
        .collect()
}

pub(super) struct Standing<'a> {
    pub install: &'a Install,
    pub machine: &'a Machine,
    pub rules: &'a BTreeMap<String, Rule>,
    /// The values of the recommended preset.
    pub recommended: &'a Map,
}

/// How a feature stands on this PC (the states of the assignment's section 16), from the
/// strongest: a real limitation, then what the figures say. `vram` and `gpu` are its cost levels.
pub(super) fn state(
    key: &str,
    choice: &str,
    standing: &Standing,
    vram: Option<&str>,
    gpu: Option<&str>,
    timed: bool,
) -> (&'static str, String) {
    let card = gpu_support(standing.machine);
    let support = match key {
        "upscaler" | "frame_warp" => Some(card.sr),
        "frame_generation" | "fg_hudless" => Some(card.fg),
        "neural_rendering" => Some(card.nr),
        _ => None,
    };
    if key == "neural_rendering" && standing.install.community_neural() {
        return ("experimental", "Community openNR library: not from NVIDIA, not checked on this card.".into());
    }
    if let Some(Support::No(why)) = support {
        return ("unsupported", why.into());
    }
    let missing = match key {
        "upscaler" | "frame_generation" if !standing.install.dlss => Some("DLSS is not installed with this release."),
        "neural_rendering" if !standing.install.neural => Some("NVIDIA's neural rendering library (nvngx_dlssnr.dll) isn't downloaded yet. Download it under System > Runtimes."),
        "frame_warp" if !standing.install.warp => Some("NVIDIA's Frame Warp library (nvngx_latewarp.dll) isn't added yet. Import your copy under System > Runtimes."),
        _ => None,
    };
    if let Some(why) = missing {
        return ("missing-runtime", why.into());
    }
    if let Some(rule) = standing.rules.get(key)
        && (rule.locked || rule.blocked.contains_key(choice))
    {
        let why = rule.blocked.get(choice).cloned().unwrap_or_else(|| rule.note.clone());
        return ("unsupported", why);
    }
    if let Some(Support::Unknown(why)) = support {
        return ("unknown", why.into());
    }
    let grave = |level: Option<&str>| matches!(level, Some("High" | "Critical"));
    if vram == Some("Critical") {
        ("memory", "More video memory than is left for it; the game may reload textures or fail to start.".into())
    } else if grave(gpu) {
        ("expensive", "Takes a large part of each frame's time.".into())
    } else if grave(vram) {
        ("memory", "Takes a large part of the video memory.".into())
    } else if standing.recommended.get(key).is_some_and(|value| value == choice) {
        ("recommended", "Part of the recommended preset.".into())
    } else if !timed {
        ("unknown", "Its time on this card is not known.".into())
    } else {
        ("supported", String::new())
    }
}

/// Critical: not Low, and more than what is left of the budget after everything else.
pub(super) fn critical(resource: Resource, value: f64, of: f64, left: f64, model: &Model) -> Option<&'static str> {
    let level = estimate::level(resource, value, of, model)?;
    Some(if level != "Low" && value > left { "Critical" } else { level })
}

/// Everything found for one PC, without the screens' lines: for the hardware matrix.
#[derive(Serialize, Debug)]
pub struct Assessment {
    pub capabilities: BTreeMap<&'static str, String>,
    pub providers: BTreeMap<&'static str, &'static str>,
    pub offered: Vec<&'static str>,
    pub recommended: &'static str,
    /// The recommended preset's values that differ from the release's own.
    pub settings: Map,
    /// MiB.
    pub vram_mib: [u32; 2],
    pub ram_mib: [u32; 2],
    /// GPU time of a real frame: typical and heavy.
    pub gpu_ms: Option<[f64; 2]>,
    pub bottleneck: &'static str,
    pub fallbacks: Vec<&'static str>,
    pub unavailable: BTreeMap<&'static str, String>,
    pub overrides: Vec<Override>,
    pub warnings: Vec<String>,
    pub confidence: &'static str,
    pub validation: Vec<&'static str>,
}

/// The recommendation for a PC beside the choices `changed`.
pub fn assess(script: &str, changed: &Map, install: &Install, machine: &Machine) -> Assessment {
    let context = Context::new(script, changed, install, machine);
    let model = context.model;
    let built: Vec<(&'static str, Map)> =
        context.offered().into_iter().map(|preset| (preset.id, context.build(preset))).collect();
    let recommended = context.recommended(&built);
    let map = built.iter().find(|(id, _)| *id == recommended).map(|(_, map)| map.clone()).unwrap_or_default();
    let factor = estimate::factor(machine, model);
    let shape = context.shape(&context.with(&map), factor);
    let budget = if machine.vram_mib > 0 { estimate::budget(machine.vram_mib, model) } else { Default::default() };
    let memory = estimate::vram_total(&shape.parts, budget);
    let ram = estimate::sum(shape.parts.iter().map(|part| part.ram));
    let time = factor.map(|_| estimate::frame_total(&shape.parts, model));
    let card = gpu_support(machine);
    let caps = capabilities(install, machine);

    let found = |present: bool, file: &str| present.then(|| file.to_owned());
    let libraries = Libraries {
        sr: found(install.dlss, "nvngx_dlss.dll"),
        fg: found(install.dlss, "nvngx_dlssg.dll"),
        nr: found(install.neural, "nvngx_dlssnr.dll"),
        warp: found(install.warp, "nvngx_latewarp.dll"),
        fsr3: None,
        nr_compat: found(install.community_nr, "nvngx_dlssnr.dll"),
    };
    let files = providers(&libraries, machine);

    let mut unavailable = BTreeMap::new();
    for (name, support, file) in [
        ("DLSS", card.sr, install.dlss),
        ("Frame generation", card.fg, install.dlss),
        ("Frame generation 3x/4x", card.mfg, install.dlss),
        ("DLSS 5 neural rendering", card.nr, install.neural),
    ] {
        if name == "DLSS 5 neural rendering" && install.community_neural()
            || name == "Frame generation 3x/4x" && install.unlocks()
        {
            continue;
        }
        match support {
            Support::No(why) => {
                unavailable.insert(name, why.to_owned());
            }
            _ if !file => {
                unavailable.insert(name, "Its NVIDIA library is not installed for this release.".to_owned());
            }
            _ => {}
        }
    }
    let mut fallbacks = Vec::new();
    if !caps.dlss {
        fallbacks.push("FSR or the game's own anti-aliasing in place of DLSS");
    }
    if card.fg != Support::Yes || !install.dlss {
        fallbacks.push("no generated frames");
    }
    if !caps.neural {
        fallbacks.push("neural rendering off");
    }
    let target = 1000.0 / f64::from(shape.picture.cap);
    let content = estimate::sum(shape.parts.iter().filter(|part| part.key == "game").map(|part| part.vram));
    let bottleneck = if machine.vram_mib > 0 && estimate::fixed_high(&shape.parts) + content.low > budget.critical {
        "video memory"
    } else if machine.ram_mib > 0 && ram.low + model.ram.guard_mib > f64::from(machine.ram_mib) {
        "system memory"
    } else if weak_processor(machine) {
        "processor (not modelled)"
    } else {
        match time {
            None => "unknown",
            Some(time) if time.high > target => "GPU",
            Some(_) => "frame rate limit",
        }
    };
    let mut validation = Vec::new();
    if !estimate::is_reference(machine, model) {
        validation.push("performance, memory and feature start on this card");
    }
    if weak_processor(machine) || machine.physical_cores.is_none() {
        validation.push("processor limit");
    }
    if machine.ram_mib < 24 * 1024 {
        validation.push("behaviour with this much system memory");
    }
    if validation.is_empty() {
        validation.push("this build on the recorded PC");
    }
    let settings = map.into_iter().collect();
    Assessment {
        capabilities: [("sr", card.sr), ("fg", card.fg), ("mfg", card.mfg), ("nr", card.nr)]
            .into_iter()
            .map(|(name, support)| (name, support.word()))
            .collect(),
        providers: [("sr", files.sr.state), ("fg", files.fg.state), ("nr", files.nr.state), ("frame_warp", files.frame_warp.state)]
            .into_iter()
            .collect(),
        offered: built.iter().map(|(id, _)| *id).collect(),
        recommended,
        settings,
        vram_mib: [memory.low.round() as u32, memory.high.round() as u32],
        ram_mib: [ram.low.round() as u32, ram.high.round() as u32],
        gpu_ms: time.map(|t| [(t.typical * 10.0).round() / 10.0, (t.high * 10.0).round() / 10.0]),
        bottleneck,
        fallbacks,
        unavailable,
        overrides: overrides(script, changed, install, machine),
        warnings: warnings(&shape, machine, model),
        confidence: confidence(&shape.picture, machine, factor, model),
        validation,
    }
}
