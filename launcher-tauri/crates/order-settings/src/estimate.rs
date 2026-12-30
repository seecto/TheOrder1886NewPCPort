//! What a configuration costs: video memory, system RAM and GPU time, as a list of parts whose
//! sums are the totals. Every constant is in `order-model.json`, with its source. A number is
//! labelled by how it was found, and one that cannot be found statically is absent, never zero.

use std::{collections::BTreeMap, sync::OnceLock};

use serde::{Deserialize, Serialize};

/// 1 MB of NVIDIA's and the port's formulas, in MiB.
const MB: f64 = 1_000_000.0 / 1_048_576.0;

#[derive(Deserialize)]
struct PerDrawn {
    mb_per_drawn_mpx: f64,
}

#[derive(Deserialize)]
struct Targets {
    mib: [f64; 3],
    base_px: f64,
    base_mib: f64,
}

#[derive(Deserialize)]
struct Mib {
    mib: f64,
}

#[derive(Deserialize)]
struct UpscalerImages {
    drawn_mb_per_mpx: f64,
    output_mb_per_mpx: f64,
}

#[derive(Deserialize)]
struct DlssMemory {
    mpx: [f64; 3],
    #[serde(rename = "K")]
    k: [f64; 3],
    #[serde(rename = "L")]
    l: [f64; 3],
    #[serde(rename = "M")]
    m: [f64; 3],
}

#[derive(Deserialize)]
struct FramegenMemory {
    win_mpx: [f64; 3],
    dlssg_mb: [f64; 3],
    port_mib: f64,
    port_at_mpx: f64,
    extra_mb_per_win_mpx: f64,
}

#[derive(Deserialize)]
struct HudlessMemory {
    win_mb_per_mpx: f64,
    image_output_mb_per_mpx: f64,
    image_win_mb_per_mpx: f64,
}

#[derive(Deserialize)]
struct WarpMemory {
    drawn_mb_per_mpx: f64,
    win_mb_per_mpx: f64,
}

#[derive(Deserialize)]
struct Swapchain {
    mb_per_win_mpx: f64,
    images: f64,
    images_from_3x: f64,
}

#[derive(Deserialize)]
struct NeuralMemory {
    low: f64,
    high: f64,
    pass_low: f64,
    pass_high: f64,
}

#[derive(Deserialize)]
struct Upload {
    base_mib: f64,
    needs_heap_mib: f64,
    at_3840_mib: f64,
    at_2560_mib: f64,
}

#[derive(Deserialize)]
struct Span {
    low: f64,
    high: f64,
}

#[derive(Deserialize)]
struct Budgets {
    heap_share: f64,
    reserve_part: f64,
    reserve_max: f64,
    trigger_max: f64,
    pressure_trigger: f64,
    pressure_free: f64,
    pressure_part: f64,
    pressure_min: f64,
    pressure_max: f64,
    critical_trigger: f64,
    critical_free: f64,
    critical_part: f64,
    critical_min: f64,
    critical_max: f64,
}

#[derive(Deserialize)]
pub struct Ram {
    pub game_mib: f64,
    process_low: f64,
    process_high: f64,
    pub guard_mib: f64,
    step_mib: f64,
}

#[derive(Deserialize)]
struct GpuTime {
    raster: [f64; 3],
    compute: [f64; 3],
    fixed: [f64; 3],
    shadow_passes: [f64; 3],
    upscale_copy: [f64; 3],
    dlss_base: f64,
    dlss_per_drawn_mpx: f64,
    dlss_low: f64,
    dlss_high: f64,
    ao: [f64; 3],
    rays: [f64; 3],
    rays_counted: f64,
    per_extra_ray: f64,
    scene_build: [f64; 3],
    reflections: [f64; 3],
    neural: [f64; 3],
    total_high_share: f64,
}

#[derive(Deserialize)]
struct FramegenTime {
    win_mpx: [f64; 3],
    official_2x: [f64; 3],
    official_3x: [f64; 3],
    official_4x: [f64; 3],
    measured_at_mpx: f64,
    measured_2x: [f64; 3],
    measured_3x: [f64; 3],
    share_of_official: f64,
    low_share: f64,
}

#[derive(Deserialize)]
struct GpuFactor {
    official: BTreeMap<String, f64>,
    interpolated: BTreeMap<String, f64>,
    laptop: f64,
    widen_official: f64,
    widen_interpolated: f64,
    older_rt_high: f64,
    framegen_official: BTreeMap<String, f64>,
    preset_time_official: BTreeMap<String, BTreeMap<String, f64>>,
    preset_time_newer: BTreeMap<String, f64>,
    preset_time_older: BTreeMap<String, f64>,
}

/// The one configuration whose whole GPU time was read in game.
#[derive(Deserialize)]
struct InGame {
    drawn: u32,
    output: u32,
    ms: f64,
}

#[derive(Deserialize)]
struct Levels {
    vram: [f64; 2],
    ram: [f64; 2],
    gpu: [f64; 2],
}

#[derive(Deserialize)]
struct Reference {
    gpu: String,
    drawn_mpx: f64,
}

#[derive(Deserialize)]
pub struct Model {
    reference: Reference,
    targets: Targets,
    shadows_high: Mib,
    upscaler_images: UpscalerImages,
    dlss_memory: DlssMemory,
    reflections_memory: PerDrawn,
    ambient_memory: PerDrawn,
    framegen_memory: FramegenMemory,
    hudless_memory: HudlessMemory,
    warp_memory: WarpMemory,
    swapchain: Swapchain,
    neural_memory: NeuralMemory,
    upload: Upload,
    game_content: Span,
    budget: Budgets,
    pub ram: Ram,
    pub commit_note: String,
    gpu_time: GpuTime,
    neural_in_game: InGame,
    framegen_time: FramegenTime,
    gpu_factor: GpuFactor,
    unknown_gpu_factor_by_vram: Vec<(u32, f64)>,
    levels: Levels,
}

pub fn model() -> &'static Model {
    static MODEL: OnceLock<Model> = OnceLock::new();
    MODEL.get_or_init(|| serde_json::from_str(include_str!("../order-model.json")).expect("order-model.json"))
}

/// The player's PC, as far as Windows tells; 0 and empty are unknown.
#[derive(Clone, Default, Serialize, Debug)]
pub struct Machine {
    pub gpu: String,
    pub nvidia: bool,
    pub arch: String,
    pub vram_mib: u32,
    pub display_w: u32,
    pub display_h: u32,
    pub refresh_hz: u32,
    pub ram_mib: u32,
    pub ram_free_mib: u32,
    pub threads: u32,
    /// Absent where Windows does not tell it.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub physical_cores: Option<u32>,
    /// Memory Windows can still commit (RAM and page file).
    #[serde(skip_serializing_if = "Option::is_none")]
    pub commit_free_mib: Option<u32>,
    /// NVIDIA's driver version such as "621.14"; absent where it is not reported.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub driver: Option<String>,
    /// Name and architecture of every NVIDIA card, the render card among them.
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub nvidia_cards: Vec<(String, String)>,
}

/// The shape of what the game would draw, after every rule (`rules::check`).
#[derive(Clone, Default, Debug, PartialEq)]
pub struct Picture {
    /// The window's picture.
    pub output: (u32, u32),
    /// The width of the frame the game draws.
    pub drawn: u32,
    /// 16:9 framing instead of the cinematic 2.4:1.
    pub full_frame: bool,
    pub dlss: bool,
    pub upscaling: bool,
    /// DLSS draws below the screen and rebuilds it.
    pub reconstructs: bool,
    pub dlss_preset: String,
    /// Presented frames for each real one: 1 is no frame generation.
    pub multiplier: u32,
    pub hudless: bool,
    pub warp: bool,
    pub neural: bool,
    /// Model size as a part of the picture, 1.0 is 100%.
    pub neural_scale: f64,
    pub neural_passes: u32,
    pub ambient: bool,
    pub rays: bool,
    pub ray_count: f64,
    pub reflections: bool,
    pub shadows_high: bool,
    /// Real frames a second at most.
    pub cap: u32,
}

impl Picture {
    /// The scene inside a frame of this width: letterboxed, or the whole frame for 16:9.
    pub fn scene(width: u32, full_frame: bool) -> (u32, u32) {
        let w = f64::from(width);
        let height = if full_frame { (w * 9.0 / 16.0 / 8.0).round() * 8.0 } else { (w / 2.4).round() };
        (width, height as u32)
    }

    fn pixels(width: u32, full_frame: bool) -> f64 {
        let (w, h) = Self::scene(width, full_frame);
        f64::from(w) * f64::from(h)
    }

    /// Drawn scene, in megapixels.
    pub fn s(&self) -> f64 {
        Self::pixels(self.drawn, self.full_frame) / 1e6
    }

    /// Reconstructed scene.
    pub fn o(&self) -> f64 {
        if self.reconstructs { Self::pixels(self.output.0, self.full_frame) / 1e6 } else { self.s() }
    }

    /// The window's picture.
    pub fn win(&self) -> f64 {
        f64::from(self.output.0) * f64::from(self.output.1) / 1e6
    }
}

#[derive(Clone, Copy, Default, Serialize, Debug, PartialEq)]
pub struct Range {
    pub low: f64,
    pub typical: f64,
    pub high: f64,
}

impl Range {
    pub fn exact(value: f64) -> Self {
        Self { low: value, typical: value, high: value }
    }

    fn span(low: f64, high: f64) -> Self {
        Self { low, typical: (low + high) / 2.0, high }
    }

    fn of(values: [f64; 3]) -> Self {
        Self { low: values[0], typical: values[1], high: values[2] }
    }

    fn times(self, by: f64) -> Self {
        Self { low: self.low * by, typical: self.typical * by, high: self.high * by }
    }

    pub fn add(self, other: Self) -> Self {
        Self { low: self.low + other.low, typical: self.typical + other.typical, high: self.high + other.high }
    }
}

/// How a number was found, the weakest last.
#[derive(Clone, Copy, Serialize, Debug, PartialEq, Eq, PartialOrd, Ord)]
#[serde(rename_all = "lowercase")]
pub enum Basis {
    Calculated,
    Official,
    Measured,
    Estimated,
    Unknown,
}

pub type Cost = Option<(Range, Basis)>;

/// One thing that uses memory or time. A value of `None` with `uses` set is a use that is real
/// but not known.
#[derive(Clone, Serialize, Debug)]
pub struct Part {
    /// The setting row it belongs to; "game" for what no setting owns.
    pub key: &'static str,
    pub label: &'static str,
    pub vram: Cost,
    pub ram: Cost,
    pub ms: Cost,
    /// Real cost of unknown size.
    pub unknown: bool,
}

impl Part {
    fn new(key: &'static str, label: &'static str) -> Self {
        Self { key, label, vram: None, ram: None, ms: None, unknown: false }
    }
}

/// How a GPU compares with the reference.
#[derive(Clone, Copy, Debug)]
pub struct Factor {
    pub by: f64,
    /// The reference card itself: no widening.
    pub(crate) reference: bool,
    pub(crate) official: bool,
    /// Turing and Ampere trace rays much slower than the DLSS table says.
    older: bool,
    framegen: f64,
    l: f64,
    m: f64,
}

/// The longest name of the table that the adapter's name carries ("4070 TI SUPER" before
/// "4070 TI"), as `RTX <name>` followed by no further digit.
fn find<'a>(table: impl Iterator<Item = &'a String>, name: &str) -> Option<&'a String> {
    table
        .filter(|key| {
            name.split_once(&format!("RTX {key}"))
                .is_some_and(|(_, rest)| !rest.starts_with(|c: char| c.is_ascii_digit()))
        })
        .max_by_key(|key| key.len())
}

pub fn factor(machine: &Machine, model: &Model) -> Option<Factor> {
    let table = &model.gpu_factor;
    let name = machine.gpu.to_ascii_uppercase();
    if !machine.nvidia {
        return None;
    }
    let key = find(table.official.keys().chain(table.interpolated.keys()), &name)?;
    let laptop = ["LAPTOP", "MAX-Q", "MOBILE"].iter().any(|word| name.contains(word));
    let official = !laptop && table.official.contains_key(key);
    let desktop = table.official.get(key).or_else(|| table.interpolated.get(key))?;
    let by = desktop * if laptop { table.laptop } else { 1.0 };
    let older = matches!(machine.arch.as_str(), "turing" | "ampere");
    let generic = if older { &table.preset_time_older } else { &table.preset_time_newer };
    let own = table.preset_time_official.get(key).filter(|_| !laptop);
    let preset = |name: &str| own.and_then(|own| own.get(name)).or_else(|| generic.get(name)).copied().unwrap_or(1.0);
    Some(Factor {
        by,
        reference: !laptop && *key == model.reference.gpu,
        official,
        older,
        framegen: table.framegen_official.get(key).copied().filter(|_| !laptop).unwrap_or(by),
        l: preset("L"),
        m: preset("M"),
    })
}

/// Whether this is the card the recordings were made on.
pub fn is_reference(machine: &Machine, model: &Model) -> bool {
    factor(machine, model).is_some_and(|factor| factor.reference)
}

/// The in-game GPU time of one real frame, only for exactly the settings and card it was read at.
pub fn measured_in_game(picture: &Picture, machine: &Machine, model: &Model) -> Option<f64> {
    let found = &model.neural_in_game;
    let same = picture.output.0 == found.output
        && picture.drawn == found.drawn
        && !picture.full_frame
        && picture.reconstructs
        && !matches!(picture.dlss_preset.as_str(), "L" | "M")
        && picture.multiplier == 1
        && !picture.warp
        && picture.neural
        && picture.neural_scale == 1.0
        && picture.neural_passes == 1
        && picture.ambient
        && picture.rays
        && picture.ray_count == model.gpu_time.rays_counted
        && picture.reflections
        && picture.shadows_high;
    (same && is_reference(machine, model)).then_some(found.ms)
}

/// A stand-in for choosing a preset on a card the table does not list; never shown.
pub fn fallback_factor(machine: &Machine, model: &Model) -> Factor {
    // A coming generation that does not report its memory is not taken for the slowest card.
    let unreported = machine.vram_mib == 0 && crate::support::newer_generation(machine);
    let vram = if unreported { 11_000 } else { machine.vram_mib };
    let by = model
        .unknown_gpu_factor_by_vram
        .iter()
        .find(|(least, _)| vram >= *least)
        .map_or(5.0, |row| row.1);
    Factor { by, reference: false, official: false, older: false, framegen: by, l: 1.65, m: 1.38 }
}

/// Memory the game is given: the budget, where the port starts to release textures, and where
/// it releases hard.
#[derive(Clone, Copy, Debug, Default, Serialize)]
pub struct Budget {
    pub budget: f64,
    pub pressure: f64,
    pub critical: f64,
}

pub fn budget(vram_mib: u32, model: &Model) -> Budget {
    let b = &model.budget;
    let heap = b.heap_share * f64::from(vram_mib);
    let budget = heap - (heap / b.reserve_part).min(b.reserve_max);
    let trigger = budget.min(b.trigger_max);
    let line = |keep: f64, free: f64, part: f64, low: f64, high: f64| {
        (budget - keep * trigger).min(budget - free).max((budget / part).clamp(low, high))
    };
    Budget {
        budget,
        pressure: line(b.pressure_trigger, b.pressure_free, b.pressure_part, b.pressure_min, b.pressure_max),
        critical: line(b.critical_trigger, b.critical_free, b.critical_part, b.critical_min, b.critical_max),
    }
}

/// Linear between the listed sizes and beyond the ends along the last step.
fn between(at: f64, sizes: [f64; 3], values: [f64; 3]) -> f64 {
    let i = usize::from(at > sizes[1]);
    values[i] + (values[i + 1] - values[i]) * (at - sizes[i]) / (sizes[i + 1] - sizes[i])
}

/// The game's render targets for a drawn scene, in MiB (`order1886_resolution.py`).
pub fn render_targets(picture: &Picture, model: &Model) -> f64 {
    let t = &model.targets;
    let ratio = (Picture::pixels(picture.drawn, picture.full_frame) / t.base_px).max(1.0);
    t.mib.iter().map(|part| (part * ratio).ceil()).sum()
}

/// System memory the larger render targets add to the game's own.
pub fn growth(picture: &Picture, model: &Model) -> f64 {
    let step = model.ram.step_mib;
    ((render_targets(picture, model) - model.targets.base_mib) / step).ceil().max(0.0) * step
}

/// The game's own memory, in MiB.
pub fn game_memory(picture: &Picture, model: &Model) -> f64 {
    let shadows = if picture.shadows_high { model.shadows_high.mib } else { 0.0 };
    model.ram.game_mib + growth(picture, model) + shadows
}

/// `recorded`: the work is of the shape the recordings were made at, so on the reference card
/// the figure is a measurement; any other shape is scaled or derived from them.
fn gpu_time(values: Range, factor: Factor, rt: bool, recorded: bool, model: &Model) -> (Range, Basis) {
    if factor.reference {
        return (values, if recorded { Basis::Measured } else { Basis::Estimated });
    }
    let table = &model.gpu_factor;
    let widen = if factor.official { table.widen_official } else { table.widen_interpolated };
    let mut range = values.times(factor.by);
    range.low /= widen;
    range.high *= widen * if rt && factor.older { table.older_rt_high } else { 1.0 };
    (range, Basis::Estimated)
}

/// DLSS Frame Generation's time on the reference card.
fn framegen_time(multiplier: u32, win: f64, model: &Model) -> Range {
    let t = &model.framegen_time;
    let (official, measured) = match multiplier {
        2 => (t.official_2x, Some(t.measured_2x)),
        3 => (t.official_3x, Some(t.measured_3x)),
        _ => (t.official_4x, None),
    };
    match measured {
        Some(measured) if win >= t.measured_at_mpx => Range::of(measured),
        _ => {
            let high = between(win, t.win_mpx, official).max(0.0);
            let typical = high * t.share_of_official;
            Range { low: typical * t.low_share, typical, high }
        }
    }
}

/// The figures for generated frames are DLSS's. AMD FSR 3's are not measured: the same setting is
/// then shown as a cost of unknown size.
pub fn unmeasured_generation(parts: &mut [Part]) {
    for part in parts.iter_mut().filter(|part| part.key == "frame_generation") {
        *part = Part { unknown: true, ..Part::new("frame_generation", "Frame generation (AMD FSR 3, not measured)") };
    }
}

/// Everything the picture uses. `factor` scales the reference card's times; without one there
/// are no times.
pub fn parts(picture: &Picture, machine: &Machine, factor: Option<Factor>, model: &Model) -> Vec<Part> {
    let (s, o, win) = (picture.s(), picture.o(), picture.win());
    let q = s / model.reference.drawn_mpx;
    let t = &model.gpu_time;
    let exact = |mib: f64| Some((Range::exact(mib), Basis::Calculated));
    let mb = |mb: f64| exact(mb * MB);
    // The recordings were made with 3840 drawn in the original framing.
    let shape = picture.drawn == 3840 && !picture.full_frame;
    let time = |values: Range, rt: bool, recorded: bool| {
        factor.map(|factor| gpu_time(values, factor, rt, recorded, model))
    };
    let mut parts = Vec::new();
    let mut add = |part: Part| parts.push(part);

    // What the game itself needs, whatever is chosen.
    for (key, label, values, scale) in [
        ("game", "Scene drawing", t.raster, q),
        ("game", "Game compute", t.compute, q),
        ("game", "Passes of fixed size", t.fixed, 1.0),
        ("game", "Shadow-map passes", t.shadow_passes, 1.0),
    ] {
        add(Part { ms: time(Range::of(values).times(scale), false, shape), ..Part::new(key, label) });
    }
    let targets = render_targets(picture, model);
    add(Part { vram: exact(targets), ..Part::new("upscaler_mode", "Game render targets") });
    add(Part {
        ram: Some((Range { low: model.ram.process_low, high: model.ram.process_high,
            typical: (model.ram.process_low + model.ram.process_high) / 2.0 }, Basis::Estimated)),
        ..Part::new("game", "Game and port in memory")
    });
    let grown = growth(picture, model);
    if grown > 0.0 {
        add(Part { ram: exact(grown), ..Part::new("upscaler_mode", "Larger render targets") });
    }
    if picture.shadows_high {
        let mib = model.shadows_high.mib;
        add(Part { vram: exact(mib), ram: exact(mib), ..Part::new("shadow_quality", "High shadow maps") });
    }

    if picture.upscaling {
        let u = &model.upscaler_images;
        add(Part {
            vram: mb(u.drawn_mb_per_mpx * s + u.output_mb_per_mpx * o),
            ms: time(Range::of(t.upscale_copy).times(q), false, shape),
            ..Part::new("upscaler", "Upscaler images")
        });
        if picture.dlss {
            let m = &model.dlss_memory;
            let (sizes, ratio) = match picture.dlss_preset.as_str() {
                "L" => (m.l, factor.map_or(1.0, |f| f.l)),
                "M" => (m.m, factor.map_or(1.0, |f| f.m)),
                _ => (m.k, 1.0),
            };
            let typical = (t.dlss_base + t.dlss_per_drawn_mpx * s) * ratio;
            let range = Range { low: typical * t.dlss_low, typical, high: typical * t.dlss_high };
            // NVIDIA lists three output sizes; between them the figure is interpolated.
            let listed = m.mpx.iter().any(|mpx| (o - mpx).abs() < 0.001);
            let basis = if listed { Basis::Official } else { Basis::Estimated };
            // Presets L and M are NVIDIA's ratio on top of the recorded K.
            let recorded = shape && picture.output.0 == 3840 && !matches!(picture.dlss_preset.as_str(), "L" | "M");
            add(Part {
                vram: Some((Range::exact(between(o, m.mpx, sizes) * MB), basis)),
                ms: time(range, false, recorded),
                ..Part::new("upscaler", "DLSS")
            });
        } else {
            add(Part { unknown: true, ..Part::new("upscaler", "FSR's own memory and time") });
        }
    }
    if picture.reflections {
        add(Part {
            vram: mb(model.reflections_memory.mb_per_drawn_mpx * s),
            ms: time(Range::of(t.reflections).times(q), false, shape),
            ..Part::new("reflections", "Reflections")
        });
    }
    if picture.ambient {
        add(Part {
            vram: mb(model.ambient_memory.mb_per_drawn_mpx * s),
            ms: time(Range::of(t.ao).times(q), false, shape),
            ..Part::new("ambient_occlusion", "Ambient occlusion")
        });
    }
    if picture.rays {
        let extra = (picture.ray_count - t.rays_counted) * t.per_extra_ray;
        let [low, typical, high] = t.rays;
        let rays = Range { low: (low + extra).max(0.0), typical: typical + extra, high: high + extra };
        let recorded = shape && picture.ray_count == t.rays_counted;
        add(Part { ms: time(rays.times(q), true, recorded), ..Part::new("ray_traced_ambient", "Occlusion rays") });
        add(Part { ms: time(Range::of(t.scene_build), true, shape), ..Part::new("ray_traced_ambient", "Ray-tracing scene build") });
        add(Part { unknown: true, ..Part::new("ray_traced_ambient", "Ray-tracing scene memory (inside game textures and buffers)") });
    }
    let heavy = picture.multiplier >= 3;
    let images = if heavy { model.swapchain.images_from_3x } else { model.swapchain.images };
    if picture.multiplier > 1 {
        let g = &model.framegen_memory;
        let mib = between(win, g.win_mpx, g.dlssg_mb).max(0.0) * MB
            + g.port_mib * win / g.port_at_mpx
            + g.extra_mb_per_win_mpx * win * f64::from(picture.multiplier - 2) * MB;
        let ms = factor.map(|factor| {
            let values = framegen_time(picture.multiplier, win, model);
            // Recorded for 2x and 3x at 4K; the rest is derived from NVIDIA's table.
            let recorded = shape && picture.multiplier <= 3 && win >= model.framegen_time.measured_at_mpx;
            gpu_time(values, Factor { by: factor.framegen, ..factor }, false, recorded, model)
        });
        add(Part {
            vram: Some((Range::exact(mib), Basis::Estimated)),
            ms,
            ..Part::new("frame_generation", "Frame generation")
        });
    }
    // The pictures without the interface, which frame generation and Frame Warp can take.
    let h = &model.hudless_memory;
    let hudless = h.win_mb_per_mpx * win + images * (h.image_output_mb_per_mpx * o + h.image_win_mb_per_mpx * win);
    if picture.hudless && picture.multiplier > 1 {
        add(Part { vram: mb(hudless), ..Part::new("fg_hudless", "Clean HUD pictures") });
    }
    if picture.warp {
        let w = &model.warp_memory;
        add(Part {
            vram: mb(w.drawn_mb_per_mpx * s + w.win_mb_per_mpx * win + hudless),
            unknown: true,
            ..Part::new("frame_warp", "Frame Warp (NVIDIA's own part not known)")
        });
    }
    if picture.neural {
        let n = &model.neural_memory;
        let extra = f64::from(picture.neural_passes.saturating_sub(1));
        let memory = Range::span(n.low + extra * n.pass_low, n.high + extra * n.pass_high);
        let size = picture.neural_scale;
        let passes = f64::from(picture.neural_passes) * o / model.reference.drawn_mpx;
        let [low, typical, high] = t.neural;
        let ms = Range { low: low * size * size, typical: typical * size * size, high: high * size }.times(passes);
        // Recorded on the reference card with one pass at full size on a 3840x1600 picture.
        let recorded = is_reference(machine, model) && (o - model.reference.drawn_mpx).abs() < 0.001
            && !picture.full_frame && picture.neural_passes == 1 && size == 1.0;
        add(Part {
            vram: Some((memory, if recorded { Basis::Measured } else { Basis::Estimated })),
            ms: time(ms, false, false),
            ..Part::new("neural_rendering", "Neural rendering")
        });
    }
    let chain = &model.swapchain;
    add(Part { vram: mb(chain.mb_per_win_mpx * win * images), ..Part::new("resolution", "Screen images") });
    let u = &model.upload;
    let mut upload = u.base_mib;
    if machine.nvidia && model.budget.heap_share * f64::from(machine.vram_mib) >= u.needs_heap_mib {
        upload += match picture.drawn {
            3840 => u.at_3840_mib,
            2560 => u.at_2560_mib,
            _ => 0.0,
        };
    }
    add(Part { vram: exact(upload), ..Part::new("render_width", "Upload buffers") });
    let content = Range::span(model.game_content.low, model.game_content.high);
    add(Part { vram: Some((content, Basis::Estimated)), ..Part::new("game", "Game textures and buffers") });
    parts
}

/// Video memory: the sum of the parts. The port releases textures under pressure, so the top is
/// held at the critical line unless the fixed parts alone are higher.
pub fn vram_total(parts: &[Part], budget: Budget) -> Range {
    let sum = sum(parts.iter().map(|part| part.vram));
    let high = if budget.critical > 0.0 {
        sum.high.min(budget.critical.max(sum.low))
    } else {
        sum.high
    };
    Range { low: sum.low, typical: (sum.low + high) / 2.0, high }
}

/// The parts but the game's content.
pub fn fixed_high(parts: &[Part]) -> f64 {
    sum(parts.iter().filter(|part| part.key != "game").map(|part| part.vram)).high
}

pub fn sum(costs: impl Iterator<Item = Cost>) -> Range {
    costs.flatten().fold(Range::default(), |total, (range, _)| total.add(range))
}

/// GPU time of one real frame: the passes do not all peak together.
pub fn frame_total(parts: &[Part], model: &Model) -> Range {
    let sum = sum(parts.iter().map(|part| part.ms));
    let high = sum.typical + model.gpu_time.total_high_share * (sum.high - sum.typical);
    Range { low: sum.low, typical: sum.typical, high }
}

#[derive(Clone, Copy, Debug)]
pub enum Resource {
    Vram,
    Ram,
    Gpu,
}

/// Low, Medium or High: a share of the budget, of the installed RAM or of the frame's time.
pub fn level(resource: Resource, value: f64, of: f64, model: &Model) -> Option<&'static str> {
    if of <= 0.0 {
        return None;
    }
    let [medium, high] = match resource {
        Resource::Vram => model.levels.vram,
        Resource::Ram => model.levels.ram,
        Resource::Gpu => model.levels.gpu,
    };
    let share = value.abs() * 100.0 / of;
    Some(if share < medium { "Low" } else if share <= high { "Medium" } else { "High" })
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    pub(crate) fn owner() -> Machine {
        Machine {
            gpu: "NVIDIA GeForce RTX 5080".into(), nvidia: true, arch: "blackwell".into(), vram_mib: 15977,
            display_w: 3840, display_h: 2160, refresh_hz: 120, ram_mib: 32256, ram_free_mib: 20480, threads: 24,
            physical_cores: Some(12), commit_free_mib: None, driver: None, nvidia_cards: Vec::new(),
        }
    }

    fn picture(drawn: u32) -> Picture {
        Picture {
            output: (3840, 2160), drawn, dlss: true, upscaling: true, reconstructs: drawn < 3840,
            dlss_preset: "K".into(), multiplier: 1, neural_scale: 1.0, neural_passes: 1, ray_count: 2.0,
            cap: 60, ..Picture::default()
        }
    }

    fn everything(drawn: u32) -> Picture {
        Picture { ambient: true, rays: true, reflections: true, shadows_high: true, ..picture(drawn) }
    }

    fn of(picture: &Picture) -> Vec<Part> {
        let (machine, model) = (owner(), model());
        parts(picture, &machine, factor(&machine, model), model)
    }

    #[test]
    fn growth_matches_the_port() {
        for (drawn, grown) in [(1920, 0.0), (2224, 88.0), (2560, 200.0), (3840, 762.0)] {
            assert_eq!(growth(&picture(drawn), model()), grown, "{drawn}");
        }
        assert_eq!(game_memory(&everything(3840), model()), 6086.0);
    }

    #[test]
    fn budget_matches_the_log() {
        // DXGI's figures for cards of 16303, 12282 and 8188 MiB.
        let found = budget(15977, model());
        assert!((found.pressure - 9269.0).abs() <= 5.0, "{found:?}");
        assert!((found.critical - 12546.0).abs() <= 5.0, "{found:?}");
        for (vram, budget_mib, pressure, critical) in [(12036, 10435.0, 5520.0, 8797.0), (8025, 6684.0, 2674.0, 5348.0)] {
            let found = budget(vram, model());
            assert!((found.budget - budget_mib).abs() <= 2.0, "{vram} {found:?}");
            assert!((found.pressure - pressure).abs() <= 2.0, "{vram} {found:?}");
            assert!((found.critical - critical).abs() <= 2.0, "{vram} {found:?}");
        }
    }

    #[test]
    fn recorded_vram_lies_inside() {
        let total = |picture: &Picture| {
            let parts = of(picture);
            let sum = sum(parts.iter().map(|part| part.vram));
            (sum.low, sum.high)
        };
        // The calculated spans of the spec, and the recorded runs inside them.
        let near = |found: (f64, f64), low: f64, high: f64| {
            assert!((found.0 - low).abs() <= 5.0 && (found.1 - high).abs() <= 5.0, "{found:?}");
        };
        let dlaa = total(&everything(3840));
        near(dlaa, 4616.0, 8316.0);
        assert!(dlaa.0 <= 4654.0 && dlaa.1 >= 8300.0);
        let neural = total(&Picture { multiplier: 2, neural: true, ..everything(3840) });
        assert!((neural.1 - 9942.0).abs() <= 5.0 && neural.1 >= 9932.0, "{neural:?}");
        let quality = total(&Picture { multiplier: 3, ..everything(2560) });
        near(quality, 4211.0, 7911.0);
        assert!(quality.0 <= 5306.0 && quality.1 >= 7583.0);
    }

    #[test]
    fn recorded_gpu_time_lies_inside() {
        let found = frame_total(&of(&everything(3840)), model());
        // 15.4 and 19.5 with the sun shadows the port no longer has (.73 ms, high 1.09).
        assert!((found.typical - 14.67).abs() <= 0.1, "{found:?}");
        assert!((found.high - 18.55).abs() <= 0.2, "{found:?}");
        assert!(found.low <= 10.2 && found.high >= 14.2);
        let neural = frame_total(&of(&Picture { multiplier: 2, neural: true, ..everything(3840) }), model());
        assert!(neural.high >= 25.3, "{neural:?}");
    }

    #[test]
    fn neural_rendering_is_calibrated_to_the_game() {
        let (machine, model) = (owner(), model());
        let shape = Picture { neural: true, ..everything(2560) };
        let found = frame_total(&of(&shape), model);
        let measured = measured_in_game(&shape, &machine, model).expect("the measured shape");
        assert!((found.typical - measured).abs() <= 0.1, "{found:?}");
        // With DLAA the card ran 36 to 40 real frames a second.
        let dlaa = frame_total(&of(&Picture { neural: true, ..everything(3840) }), model);
        assert!((25.0..=27.8).contains(&dlaa.typical), "{dlaa:?}");
        for other in [
            Picture { multiplier: 2, ..shape.clone() },
            Picture { neural: false, ..shape.clone() },
            Picture { drawn: 3840, reconstructs: false, ..shape.clone() },
            Picture { rays: false, ..shape.clone() },
            Picture { neural_passes: 2, ..shape.clone() },
        ] {
            assert!(measured_in_game(&other, &machine, model).is_none(), "{other:?}");
        }
        let other = Machine { gpu: "NVIDIA GeForce RTX 5090".into(), ..owner() };
        assert!(measured_in_game(&shape, &other, model).is_none());
    }

    #[test]
    fn measured_only_at_the_recorded_shape() {
        let measured = |picture: &Picture| -> Vec<&'static str> {
            of(picture).iter()
                .filter(|part| [part.vram, part.ms].into_iter().flatten().any(|cost| cost.1 == Basis::Measured))
                .map(|part| part.label)
                .collect()
        };
        let base = Picture { multiplier: 2, neural: true, ..everything(3840) };
        let recorded = measured(&base);
        assert_eq!(recorded, ["Scene drawing", "Game compute", "Passes of fixed size", "Shadow-map passes",
            "Upscaler images", "DLSS", "Reflections", "Ambient occlusion", "Occlusion rays",
            "Ray-tracing scene build", "Frame generation", "Neural rendering"]);
        let without = |names: &[&str]| -> Vec<&str> {
            recorded.iter().copied().filter(|name| !names.contains(name)).collect()
        };
        assert_eq!(measured(&Picture { multiplier: 3, ..base.clone() }), recorded);
        assert_eq!(measured(&Picture { multiplier: 4, ..base.clone() }), without(&["Frame generation"]));
        assert_eq!(measured(&Picture { ray_count: 1.0, ..base.clone() }), without(&["Occlusion rays"]));
        assert_eq!(measured(&Picture { dlss_preset: "M".into(), ..base.clone() }), without(&["DLSS"]));
        // NR's memory stands for one pass at full size only.
        for other in [Picture { neural_passes: 2, ..base.clone() }, Picture { neural_scale: 0.5, ..base.clone() }] {
            assert_eq!(measured(&other), without(&["Neural rendering"]));
        }
        // Another drawn size or framing is scaled from the recordings. NR still works on 3840x1600.
        let quality = Picture { multiplier: 2, neural: true, ..everything(2560) };
        assert_eq!(measured(&quality), ["Neural rendering"]);
        assert!(measured(&Picture { full_frame: true, ..base.clone() }).is_empty());
        // NVIDIA's table is official at the sizes it lists, and estimated between them.
        let dlss = |picture: &Picture| of(picture).iter().find(|part| part.label == "DLSS").unwrap().vram.unwrap().1;
        assert_eq!(dlss(&base), Basis::Estimated);
        assert_eq!(dlss(&Picture { full_frame: true, ..base.clone() }), Basis::Official);
        // Another card has no measurement of its own.
        let machine = Machine { gpu: "NVIDIA GeForce RTX 5090".into(), ..owner() };
        let found = parts(&base, &machine, factor(&machine, model()), model());
        assert!(found.iter().flat_map(|part| [part.vram, part.ms]).flatten().all(|cost| cost.1 != Basis::Measured));
    }

    #[test]
    fn parts_add_up() {
        let picture = Picture { multiplier: 3, hudless: true, neural: true, ..everything(2560) };
        let found = of(&picture);
        let big = Budget { budget: 1e6, pressure: 1e6, critical: 1e6 };
        let by_hand: f64 = found.iter().filter_map(|part| part.vram).map(|(range, _)| range.high).sum();
        assert_eq!(vram_total(&found, big).high, by_hand);
        let ms: f64 = found.iter().filter_map(|part| part.ms).map(|(range, _)| range.typical).sum();
        assert_eq!(frame_total(&found, model()).typical, ms);
        assert!(found.iter().any(|part| part.key == "neural_rendering"));
        assert!(!of(&everything(2560)).iter().any(|part| part.key == "neural_rendering"));
        // Capped where the port would release textures.
        let small = budget(8188, model());
        assert!(vram_total(&found, small).high < by_hand);
    }

    #[test]
    fn unknown_gpu_has_no_time() {
        for (gpu, nvidia) in [("AMD Radeon RX 9070 XT", false), ("NVIDIA RTX A4000", true), ("NVIDIA GeForce GTX 1660", true)] {
            let machine = Machine { gpu: gpu.into(), nvidia, ..owner() };
            assert!(factor(&machine, model()).is_none(), "{gpu}");
            let found = parts(&everything(3840), &machine, factor(&machine, model()), model());
            assert!(found.iter().all(|part| part.ms.is_none()), "{gpu}");
        }
    }

    #[test]
    fn the_longest_gpu_name_wins_and_laptops_are_slower() {
        let by = |gpu: &str| factor(&Machine { gpu: gpu.into(), ..owner() }, model()).map(|f| f.by);
        assert_eq!(by("NVIDIA GeForce RTX 4070 Ti SUPER"), Some(1.3));
        assert_eq!(by("NVIDIA GeForce RTX 4070 Ti"), Some(1.5));
        assert_eq!(by("NVIDIA GeForce RTX 4070"), Some(1.95));
        assert_eq!(by("NVIDIA GeForce RTX 5070 Ti"), Some(1.2));
        assert_eq!(by("NVIDIA GeForce RTX 5080 Laptop GPU"), Some(1.5));
    }
}
