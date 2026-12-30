//! Which settings work together, in this one place. The launcher draws each rule, and only
//! what passes them reaches the game; the player's stored choices are never changed.
//! "port" below is the release's own code (`order1886.py` and the runtime).

use std::{
    collections::BTreeMap,
    fs,
    path::{Path, PathBuf},
};

use serde::Serialize;

use crate::{
    GpuSupport, Libraries, Managed, Map, NEURAL_ROWS, Support, UPSCALER_MODES, arguments, declares,
    estimate::Picture, extra_arguments, known, render_width, script_values, supported,
    upscaler_mode_arguments, width, dlss_outputs,
};

/// What a release has installed.
#[derive(Default)]
pub struct Install {
    /// The release's `order1886.py`.
    pub python: String,
    /// DLSS sits beside the runtime, so Auto means DLSS (port: `resolve_temporal`).
    pub dlss: bool,
    /// The neural rendering library is in the folder `ORDER1886_NR_DIR` names.
    pub neural: bool,
    /// The same for Frame Warp's library.
    pub warp: bool,
    /// Frame Warp's library is where the release read it before a managed neural rendering folder
    /// took that place, and the release cannot be told the two apart.
    pub warp_displaced: bool,
    /// The release scales motion blur: it takes `--motion-blur` and its build receipt says
    /// `motion_blur_scaling` (R03.12 or later).
    pub blur: bool,
    /// The same for depth of field under DLSS Super Resolution (`experimental_sr_dof`).
    pub sr_dof: bool,
    /// What the card can run at all; `None` where it is not known, and then nothing is held back.
    pub card: Option<GpuSupport>,
    /// The community openNR library is in the folder `ORDER1886_NR_COMPAT_DIR` names, for a
    /// release that takes it. Whether the card runs it is `card`'s to say.
    pub community_nr: bool,
    /// The DLSS preset the DLSS INT8 package of this start uses ("M" or "L"), for a release that
    /// takes it.
    pub int8_preset: Option<&'static str>,
    /// The community MFG Unlocker is chosen (or named by `ORDER1886_MFG_UNLOCKER_DIR`), for a
    /// release that takes it.
    pub mfg_unlocker: bool,
}

impl Install {
    /// The community package the port does not load the MFG Unlocker beside, if one is in use.
    pub fn unlocker_conflict(&self) -> Option<&'static str> {
        let int8 = self.int8_preset.is_some() && !matches!(self.card.map(|card| card.int8), Some(Support::No(_)));
        if self.community_neural() {
            Some("openNR")
        } else {
            int8.then_some("DLSS INT8")
        }
    }

    /// The MFG Unlocker gives this start 3x and 4x.
    pub fn unlocks(&self) -> bool {
        self.mfg_unlocker
            && !matches!(self.card.map(|card| card.unlocker), Some(Support::No(_)))
            && self.unlocker_conflict().is_none()
    }

    /// The community openNR library gives this start neural rendering.
    pub fn community_neural(&self) -> bool {
        self.community_nr && !matches!(self.card.map(|card| card.nr_compat), Some(Support::No(_)))
    }
}

/// The preset of the DLSS INT8 mode a start names, from the chosen package else the launcher's own
/// environment (port: `order_int8::Preset`).
fn int8_preset(managed: &Managed) -> Option<&'static str> {
    let environment = || {
        std::env::var_os("ORDER1886_DLSS_INT8_DIR")?;
        std::env::var("ORDER1886_DLSS_INT8_MODE").ok()
    };
    let mode = match managed.int8_mode {
        Some(mode) => mode.to_owned(),
        None => environment()?,
    };
    ["M", "L"].into_iter().find(|preset| mode.starts_with(preset))
}

/// The folder of the community openNR library: the chosen managed one, else the launcher's own
/// environment, which the game inherits.
fn compat_folder(managed: &Managed) -> Option<PathBuf> {
    let environment = || std::env::var_os("ORDER1886_NR_COMPAT_DIR").filter(|folder| !folder.is_empty());
    managed.nr_compat.clone().or_else(|| environment().map(PathBuf::from))
}

/// The folder of the community MFG Unlocker, found as `compat_folder` finds openNR's.
fn unlocker_folder(managed: &Managed) -> Option<PathBuf> {
    let environment = || std::env::var_os("ORDER1886_MFG_UNLOCKER_DIR").filter(|folder| !folder.is_empty());
    let folder = managed.mfg.clone().or_else(|| environment().map(PathBuf::from))?;
    folder.join("MFGUnlocker.dll").is_file().then_some(folder)
}

/// The folder of the runtimes that do not ship with a release: the chosen managed one, else what
/// its script sets, else the launcher's own environment. A script that sets it only when it is
/// unset gives way to the environment.
pub(crate) fn neural_folder(script: &str, managed: &Managed) -> Option<String> {
    if let Some(folder) = &managed.neural {
        return Some(folder.display().to_string());
    }
    let set = |prefix: &str| {
        script.lines().find_map(|line| line.trim().strip_prefix(prefix)?.strip_suffix('"')).map(str::to_owned)
    };
    let environment = || std::env::var("ORDER1886_NR_DIR").ok().filter(|folder| !folder.is_empty());
    set("set \"ORDER1886_NR_DIR=")
        .or_else(environment)
        .or_else(|| set("if not defined ORDER1886_NR_DIR set \"ORDER1886_NR_DIR="))
        .filter(|folder| !folder.is_empty())
}

impl Libraries {
    /// The runtime files a release would find, for the hardware list.
    pub fn read(release: &Path, script: &str) -> Self {
        Self::read_managed(release, script, &Managed::default())
    }

    /// As `read`, with the chosen runtimes this release takes (`Managed::for_release`).
    pub fn read_managed(release: &Path, script: &str, managed: &Managed) -> Self {
        let out = crate::layout::engine_dir(release);
        let dlss = managed.dlss.as_deref().unwrap_or(&out);
        let neural = neural_folder(script, managed);
        let warp = managed.warp.clone().or_else(|| neural.as_deref().map(Into::into));
        let file = |folder: &Path, name: &str| {
            let path = folder.join(name);
            path.is_file().then(|| path.display().to_string())
        };
        Self {
            sr: file(dlss, "nvngx_dlss.dll"),
            fg: file(dlss, "nvngx_dlssg.dll"),
            nr: neural.as_deref().and_then(|folder| file(Path::new(folder), "nvngx_dlssnr.dll")),
            warp: warp.and_then(|folder| file(&folder, "nvngx_latewarp.dll")),
            fsr3: file(&out, "order1886_fsr3.dll"),
            nr_compat: compat_folder(managed).and_then(|folder| file(&folder, "nvngx_dlssnr.dll")),
        }
    }
}

impl Install {
    pub fn read(release: &Path, script: &str) -> Self {
        Self::read_managed(release, script, &Managed::default())
    }

    /// As `read`, with the chosen runtimes this release takes (`Managed::for_release`).
    pub fn read_managed(release: &Path, script: &str, managed: &Managed) -> Self {
        let out = crate::layout::engine_dir(release);
        let files = Libraries::read_managed(release, script, managed);
        let python = fs::read_to_string(crate::layout::port_script(release)).unwrap_or_default();
        let receipt: serde_json::Value = fs::read_to_string(out.join("runtime-build.json"))
            .ok()
            .and_then(|text| serde_json::from_str(&text).ok())
            .unwrap_or_default();
        let built = |feature: &str, argument: &str| receipt[feature] == true && declares(&python, argument);
        let own = || neural_folder(script, &Managed::default());
        let warp_displaced = managed.neural.is_some()
            && files.warp.is_none()
            && own().is_some_and(|folder| Path::new(&folder).join("nvngx_latewarp.dll").is_file());
        Self {
            blur: built("motion_blur_scaling", "motion-blur"),
            sr_dof: built("experimental_sr_dof", "experimental-sr-dof"),
            community_nr: python.contains("ORDER1886_NR_COMPAT_DIR") && files.nr_compat.is_some(),
            mfg_unlocker: python.contains("ORDER1886_MFG_UNLOCKER_DIR") && unlocker_folder(managed).is_some(),
            int8_preset: int8_preset(managed).filter(|_| python.contains("ORDER1886_DLSS_INT8_DIR")),
            python,
            dlss: out.join("order1886_dlss.dll").is_file() && files.sr.is_some(),
            neural: files.nr.is_some(),
            warp: files.warp.is_some(),
            warp_displaced,
            card: None,
        }
    }
}

/// How one setting stands.
#[derive(Serialize, Default, Debug)]
pub struct Rule {
    /// What the game gets where that is not the player's own choice.
    pub value: Option<String>,
    /// The control cannot be used. Without a `value` the stored choice is kept and not sent.
    pub locked: bool,
    /// Why, and which setting to change.
    pub note: String,
    /// Single choices that cannot be picked, with the reason.
    pub blocked: BTreeMap<String, String>,
}

#[derive(Default)]
pub struct Checked {
    pub rules: BTreeMap<String, Rule>,
    /// The player's changes as the game can take them: a combination it accepts.
    pub sent: Map,
    /// What the game would draw with them, for the estimates.
    pub picture: Picture,
}

/// The game argument behind a setting; neural and own settings are looked up.
const ARGUMENTS: [(&str, &str); 20] = [
    ("display_mode", "display-mode"),
    ("vsync", "vsync"),
    ("frame_rate", "frame-rate"),
    ("resolution", "output-resolution"),
    ("upscaler", "temporal"),
    ("upscaler_mode", "dlss-output"),
    ("dlssPreset", "dlss-preset"),
    ("reflex", "reflex"),
    ("upscaler_sharpener", "sharpener"),
    ("upscaler_sharpening", "sharpness"),
    ("anisotropic_filtering", "anisotropy"),
    ("perf_overlay", "show-fps"),
    ("motion_blur", "disable-effects"),
    ("depth_of_field", "disable-effects"),
    ("film_grain", "disable-effects"),
    ("chromatic_aberration", "disable-effects"),
    ("frame_generation", "frame-generation"),
    ("frame_warp", "frame-warp"),
    ("frame_warp_reach", "frame-warp-reach"),
    ("neural_rendering", "neural-rendering"),
];

const NEWER_RELEASE: &str = "Pick a newer version at the bottom left.";
const BELOW_DLAA: &str = "Off with an upscaling mode below DLAA. Set Upscaling mode to DLAA (Native) to use it.";

/// The launcher's rows that nothing carries to the game: what the port does instead, and the reason
/// shown. The stored choice is kept. Each row is also in `order-supported.json`.
pub(crate) const NOT_SENT: [(&str, &str, &str); 8] = [
    // The unlocker is chosen as a runtime, not by this switch.
    ("useMfgUnlocker", "off",
        "Not supported yet as a switch: for 3x and 4x on RTX 40 choose MFG Unlocker under System > Runtimes."),
    // No `--system-language` is passed: its default, 1, is what `runtime_services.c` answers.
    ("gameLanguage", "en-US",
        "Not supported yet: no language is sent to the game. It starts in English (US)."),
    // `FindPresentMode` (`vk_swapchain.cpp`); the release passes `--mailbox-pacing 1`.
    ("allowTearing", "off",
        "Not supported yet: this is not sent to the game. It shows its picture with Mailbox or VSync, which do not tear."),
    // `vk_instance.cpp` creates a graphics and a sparse queue, no compute queue.
    ("asyncCompute", "off",
        "Not supported yet: the port has no separate compute queue. Compute work runs on the graphics queue."),
    // `runtime_pad.c` sends no trigger effect.
    ("dsTriggers", "off", "Not supported yet: the port sends no adaptive trigger effects."),
    ("dsTriggerStrength", "off", "Not supported yet: the port sends no adaptive trigger effects."),
    // `scePadSetVibration` is plain `SDL_RumbleGamepad`, at the port's own 100%.
    ("dsHaptics", "off",
        "Detailed DualSense haptics are not supported yet. Ordinary vibration is always on; its strength is not adjustable yet."),
    // `pad_light_bar` in `runtime_pad.c` ignores the colour.
    ("dsLightbar", "off",
        "Not supported yet: the port ignores the game's light bar colours, so the controller keeps its own."),
];

struct Work<'a> {
    install: &'a Install,
    want: Map,
    rules: BTreeMap<String, Rule>,
}

impl Work<'_> {
    fn get(&self, key: &str) -> &str {
        let forced = self.rules.get(key).and_then(|rule| rule.value.as_deref());
        forced.or_else(|| self.want.get(key).map(String::as_str)).unwrap_or("")
    }

    fn rule(&mut self, key: &str) -> &mut Rule {
        self.rules.entry(key.to_owned()).or_default()
    }

    fn locked(&self, key: &str) -> bool {
        self.rules.get(key).is_some_and(|rule| rule.locked)
    }

    /// The stored choice stays and is not sent. The first reason stands.
    fn pause(&mut self, key: &str, note: &str) {
        let rule = self.rule(key);
        if !rule.locked {
            rule.locked = true;
            rule.note = note.into();
        }
    }

    /// Locked to what the game gets.
    fn force(&mut self, key: &str, value: &str, note: &str) {
        if !self.locked(key) {
            self.pause(key, note);
            self.rule(key).value = Some(value.into());
        }
    }

    fn block(&mut self, key: &str, choice: &str, reason: &str) {
        self.rule(key).blocked.entry(choice.into()).or_insert_with(|| reason.into());
    }

    fn note(&mut self, key: &str, note: &str) {
        let rule = self.rule(key);
        if rule.note.is_empty() {
            rule.note = note.into();
        }
    }

    /// Whether the player's choice for a row can be used as it is.
    fn usable(&self, key: &str) -> bool {
        let choice = self.want.get(key).map(String::as_str).unwrap_or("");
        !self.locked(key) && !self.rules.get(key).is_some_and(|rule| rule.blocked.contains_key(choice))
    }

    fn knows(&self, argument: &str) -> bool {
        declares(&self.install.python, argument)
    }
}

/// Apply every rule to what the release's script and the player ask for.
pub fn check(script: &str, changed: &Map, install: &Install) -> Checked {
    let (mut base, own) = script_values(script);
    base.extend(own);
    let mut want = base.clone();
    want.extend(changed.clone());
    // The DLSS 5 selector is another face of the neural rendering switch.
    let dlss5 = if want.get("neural_rendering").is_some_and(|v| v == "on") { "builtin" } else { "off" };
    want.insert("dlss5".into(), dlss5.into());
    let mut work = Work { install, want, rules: BTreeMap::new() };

    // A release that does not take the argument (port: argparse in `order1886.py`).
    if !install.python.is_empty() {
        let missing = format!("This release does not have this setting. {NEWER_RELEASE}");
        let own = &supported().own;
        let pairs = ARGUMENTS
            .iter()
            .map(|(key, arg)| ((*key).to_owned(), *arg))
            .chain(NEURAL_ROWS.iter().map(|row| (row.0.to_owned(), row.1)))
            .chain(own.iter().filter_map(|spec| Some((spec.key.clone(), spec.arg.as_deref()?))));
        // The features further down say this in their own words.
        let features = ["upscaler_mode", "frame_generation", "frame_warp", "neural_rendering"];
        for (key, arg) in pairs {
            if !features.contains(&key.as_str()) && !work.knows(arg) {
                work.pause(&key, &missing);
            }
        }
        // Choices newer than their argument (port: each release lists them).
        for (key, choice, name, release) in [
            ("upscaler", "auto", "temporal=auto", "R03.5"),
            ("dlssPreset", "auto", "dlss-preset=auto", "R03.5"),
            ("reflex", "auto", "reflex=auto", "R03.5"),
            ("upscaler_sharpener", "cas", "sharpener=cas", "R03.5"),
            ("frame_generation", "3x", "frame-generation=2", "R03.5"),
            ("frame_generation", "4x", "frame-generation=3", "R03.5"),
        ] {
            if !install.python.contains(&format!("'{name}'")) {
                work.block(key, choice, &format!("Needs release {release} or later. {NEWER_RELEASE}"));
            }
        }
    }

    // Motion blur levels need a release that scales the amount; older ones have off and on.
    if !install.blur {
        for choice in ["low", "medium", "auto"] {
            work.block("motion_blur", choice, &format!("Needs release R03.12 or later. {NEWER_RELEASE}"));
        }
        if !["", "off", "high"].contains(&work.get("motion_blur")) {
            work.rule("motion_blur").value = Some("high".into());
        }
    }

    // Upscaler. Auto is DLSS where its libraries are (port: `resolve_temporal`).
    if !install.dlss {
        work.block("upscaler", "dlss", "DLSS is not installed with this release.");
    }
    let upscaler = if work.usable("upscaler") {
        work.get("upscaler").to_owned()
    } else {
        base.get("upscaler").cloned().unwrap_or_default()
    };
    let dlss = upscaler == "dlss" || upscaler == "auto" && install.dlss;
    let upscaling = upscaler != "off";

    // Only DLSS has presets (port: `runtime_environment`; DLSS guide, render presets).
    if !dlss {
        work.pause("dlssPreset", "Only DLSS uses a preset. Set Upscaling to DLSS.");
    } else if let Some(preset) = install.int8_preset.filter(|_| {
        !matches!(install.card.map(|card| card.int8), Some(Support::No(_)))
    }) {
        work.note("dlssPreset", &format!(
            "DLSS INT8 (community, experimental) is in use: the game uses preset {preset}. Stop using it under System > Runtimes to use this choice."));
    }

    // Upscaling mode (port: `dlss_output_size`).
    let output = work.get("resolution").to_owned();
    let wide = width(&output).unwrap_or(1920);
    let modes = UPSCALER_MODES.map(|row| row.0);
    if !work.knows("dlss-output") {
        work.pause("upscaler_mode", &format!("This release has no upscaling modes (R03.0-sr or later). {NEWER_RELEASE}"));
    } else if !upscaling {
        work.pause("upscaler_mode", "There is nothing to upscale with. Set Upscaling to DLSS to pick a mode.");
    } else {
        let why = if !dlss {
            Some("Modes below DLAA (Native) need DLSS. Set Upscaling to DLSS.")
        } else if !dlss_outputs(&install.python).contains(&output.as_str()) {
            Some(if dlss_outputs(&install.python).contains(&"1920x1080") {
                "Modes below DLAA (Native) need a 1920x1080 or larger picture. Set Resolution to one."
            } else {
                "Modes below DLAA (Native) need a 2560x1440 or 3840x2160 picture. Set Resolution to one of them."
            })
        } else {
            None
        };
        if let Some(why) = why {
            for mode in modes {
                work.block("upscaler_mode", mode, why);
            }
        }
    }
    let mode = work.get("upscaler_mode").to_owned();
    let applied = changed.contains_key("upscaler_mode") && work.usable("upscaler_mode");
    let script_output = arguments(script).get("dlss-output").is_some_and(|v| *v != "off");
    // DLSS drawing below the screen's size.
    let reconstructs = if applied { modes.contains(&mode.as_str()) } else { script_output && dlss };
    if !applied && !work.locked("upscaler_mode") && changed.contains_key("upscaler_mode") {
        let why = work.rules["upscaler_mode"].blocked.get(&mode).cloned().unwrap_or_default();
        work.note("upscaler_mode", &format!("Your saved mode is not used now. {why}"));
    } else if applied && mode == "ultra performance" && wide == 2560 {
        work.note("upscaler_mode", "At 2560x1440 this draws the same as Performance: the game draws 1280 px at least.");
    } else if applied && wide == 1920 && ["balanced", "performance", "ultra performance"].contains(&mode.as_str()) {
        work.note("upscaler_mode", "At 1920x1080 this draws the same as Quality: the game draws 1280 px at least.");
    }

    // The width the game draws (port: `order1886_resolution.py`).
    let drawn: u32 = if applied {
        UPSCALER_MODES.iter().find(|row| row.0 == mode).map_or(wide, |row| render_width(wide, row.1))
    } else if !changed.contains_key("render_width") && changed.contains_key("resolution") {
        wide
    } else {
        work.get("render_width").parse().unwrap_or(1920)
    };
    if applied {
        work.force("render_width", &drawn.to_string(),
            "Set by Upscaling mode. Reset Upscaling mode to choose a width here.");
    }

    // Under a mode below Native the port turns both off (`DLSS_OUTPUT_DISABLES`): the motion blur
    // pass reads pixels of the render size. Depth of field has an experimental path from R03.12.
    if reconstructs {
        let blur = if install.blur { "Not supported yet with DLSS upscaling; use DLAA or native." } else { BELOW_DLAA };
        work.force("motion_blur", "off", blur);
        if install.sr_dof {
            work.note("depth_of_field",
                "Experimental with DLSS upscaling: not checked on screen yet. Set it to Off if cutscenes or aiming look wrong.");
        } else {
            work.force("depth_of_field", "off", BELOW_DLAA);
        }
    } else {
        // Port: `order_output_chain.cpp`, mip bias only while DLSS reconstructs a larger picture.
        work.pause("sr_mip_bias",
            "Only used when DLSS upscales. Set Upscaling to DLSS and Upscaling mode to Quality or lower.");
    }
    // Port: `vk_order_resolve.cpp`, part of what the upscaler receives.
    if !upscaling {
        work.pause("sr_motion_repair", "It repairs what DLSS or FSR receive. Set Upscaling to DLSS or FSR.");
    }

    // Releases before the second generator take a frame count, not a kind.
    let has_fsr = install.python.contains("'fg-provider=fsr'");
    if !has_fsr {
        work.force("frame_generator", "dlss",
            "Only DLSS frame generation is supported yet. Other types are not supported yet.");
    }
    let fsr = has_fsr && work.get("frame_generator") == "fsr";

    for (key, value, note) in NOT_SENT {
        work.force(key, value, note);
    }
    // `FindPresentMode` (`vk_swapchain.cpp`): mailbox pacing picks the mode whatever VSync says.
    if arguments(script).get("mailbox-pacing") == Some(&"1") {
        work.force("vsync", "on",
            "Not adjustable yet. The port always uses Mailbox presentation: no tearing, and the game does not wait for the display, chosen for steady frame pacing.");
    }
    // The launcher's Aspect ratio row is not wired: it shows what The Order's Framing gives the game
    // (port: `--aspect-ratio`, a verified patch of the prepared image).
    let framing = if work.locked("aspect_ratio") { base.get("aspect_ratio") } else { work.want.get("aspect_ratio") };
    let framing = framing.cloned().unwrap_or_else(|| "original".into());
    let why = work.rules.get("aspect_ratio").map(|rule| rule.note.clone());
    let why = why.unwrap_or_else(|| "Set it with Framing under Display. 16:9 is experimental.".into());
    work.force("aspectRatio", &framing, &why);

    // Frame generation (port: `frame_generation_environment`; DLSS-FG guide, requirements). AMD's
    // generator is only ever the player's own choice, and makes one frame.
    let card = install.card;
    if has_fsr {
        let lacks = card.is_some_and(|card| matches!(card.fg, Support::No(_)));
        let start = if lacks { "This card cannot run DLSS Frame Generation. " } else { "" };
        work.note("frame_generator", &format!(
            "{start}FSR is AMD FSR 3 Frame Generation (experimental, not DLSS): 2x only, set at start."));
    }
    if !work.knows("frame-generation") {
        work.force("frame_generation", "off", &format!("This release has no frame generation (R03.3 or later). {NEWER_RELEASE}"));
    } else if fsr {
        if !upscaling {
            work.force("frame_generation", "off", "AMD FSR 3 Frame Generation needs DLSS or FSR. Set Upscaling to one of them.");
        } else {
            for choice in ["3x", "4x"] {
                work.block("frame_generation", choice, "AMD FSR 3 makes one frame: 2x only.");
            }
            if ["3x", "4x"].contains(&work.get("frame_generation")) {
                work.rule("frame_generation").value = Some("2x".into());
                work.note("frame_generation", "AMD FSR 3 makes one frame: 2x is used.");
            }
        }
    } else if !dlss {
        work.force("frame_generation", "off", "DLSS Frame Generation needs DLSS. Set Upscaling to DLSS.");
    } else if let Some(card) = card {
        let other = if has_fsr { " Set Frame generator to FSR for AMD FSR 3 (2x)." } else { "" };
        // The MFG Unlocker: what a release that takes it offers an RTX 40 for 3x and 4x.
        let takes = install.python.contains("ORDER1886_MFG_UNLOCKER_DIR") && card.unlocker == Support::Yes;
        let unlocker = match install.unlocker_conflict().filter(|_| takes) {
            Some(with) => format!(
                " MFG Unlocker is not used together with {with}: stop using it under System > Runtimes."),
            None if takes => " On this card there is MFG Unlocker (community) under System > Runtimes.".into(),
            None => String::new(),
        };
        for (choice, support) in [("2x", card.fg), ("3x", card.mfg), ("4x", card.mfg)] {
            let Support::No(why) = support else { continue };
            if choice == "2x" {
                work.block("frame_generation", choice, &format!("{why}{other}"));
            } else if !install.unlocks() {
                work.block("frame_generation", choice, &format!("{why}{unlocker}{other}"));
            } else if work.get("frame_generation") == choice {
                work.note("frame_generation",
                    "3x and 4x use the community MFG Unlocker (experimental). The game asks for them only when the unlocker's log shows that it patched DLSS Frame Generation; otherwise it stays at 2x.");
            }
        }
        if let Some(why) = work.rules.get("frame_generation").and_then(|rule| rule.blocked.get(work.get("frame_generation"))) {
            let why = format!("Your saved choice is not used now. {why}");
            work.note("frame_generation", &why);
        }
    }
    let chosen = work.get("frame_generation");
    let refused = work.rules.get("frame_generation").is_some_and(|rule| rule.blocked.contains_key(chosen));
    let generating = !work.locked("frame_generation") && !refused && !["", "off"].contains(&chosen);
    if !generating {
        let first = if work.locked("frame_generation") { " Set Upscaling to DLSS first." } else { "" };
        work.pause("fg_hudless", &format!("Only used by frame generation. Set Frame generation to 2x or higher.{first}"));
    }

    // Frame Warp (port: `frame_warp_environment`; `vk_order_warp.cpp` skips generated frames).
    if !work.knows("frame-warp") {
        work.force("frame_warp", "off", &format!("This release has no Frame Warp (R03.6 or later). {NEWER_RELEASE}"));
    } else if !dlss {
        work.force("frame_warp", "off", "Frame Warp needs DLSS. Set Upscaling to DLSS.");
    } else if install.warp_displaced {
        work.force("frame_warp", "off",
            "Off with the launcher's neural rendering version: this release reads Frame Warp's library from the same folder. To use Frame Warp, press Stop using for neural rendering under System > Runtimes.");
    } else if !install.warp {
        work.force("frame_warp", "off", "NVIDIA's Frame Warp library (nvngx_latewarp.dll), included with the game, is missing from its bin folder. Restore it, or add your own copy under System > Runtimes.");
    } else if generating {
        work.force("frame_warp", "off",
            "Frame Warp does not run while frames are generated. Set Frame generation to Off to use it.");
    }
    let warping = !work.locked("frame_warp") && work.get("frame_warp") == "on";
    if warping {
        work.note("frame_generation", "Choosing 2x or higher here turns Frame Warp off.");
    } else if !work.locked("frame_warp") {
        work.note("frame_warp", "Turning this on also turns Reflex on.");
    }
    if !warping {
        let why = work.rules.get("frame_warp").filter(|rule| rule.locked).map(|rule| rule.note.clone());
        work.pause("frame_warp_reach", &why.unwrap_or_else(|| "Turn Reflex Frame Warp on first.".into()));
    }

    // The runtime turns Reflex on with either (port: `ReflexMode` in `ps4_settings.h`).
    if generating || warping {
        let by = if generating { "Frame generation" } else { "Reflex Frame Warp" };
        let why = format!("Reflex stays on with {by}. Set {by} to Off to turn Reflex off.");
        work.block("reflex", "off", &why);
        work.note("reflex", &why);
        if work.get("reflex") == "off" {
            work.rule("reflex").value = Some("on".into());
        }
    }

    // DLSS 5 neural rendering (port: `neural_environment`). A card that cannot run it is told so
    // before anything about files.
    // The community openNR library stands in where NVIDIA's own does not run.
    let community = install.community_neural();
    let unsupported = match card.map(|card| card.nr) {
        Some(Support::No(why)) if !community => Some(why),
        _ => None,
    };
    // For a release that takes openNR, say what it would take to have it here.
    let open = card.filter(|_| install.python.contains("ORDER1886_NR_COMPAT_DIR")).map(|card| card.nr_compat);
    let why = if !work.knows("neural-rendering") {
        Some(format!("This release has no neural rendering (R03.2 or later). {NEWER_RELEASE}"))
    } else if let Some(why) = unsupported {
        Some(match open {
            Some(Support::Yes) => {
                format!("{why} For this card there is openNR (community, experimental) under System > Runtimes.")
            }
            Some(Support::No(open)) if install.community_nr => format!("{why} {open}"),
            _ => why.into(),
        })
    } else if !dlss {
        Some("DLSS 5 neural rendering needs DLSS. Set Upscaling to DLSS.".into())
    } else if !install.neural && !community {
        Some("NVIDIA's neural rendering library (nvngx_dlssnr.dll) isn't downloaded yet. Download it under System > Runtimes.".into())
    } else {
        None
    };
    if let Some(why) = &why {
        work.force("neural_rendering", "off", why);
        work.force("dlss5", "off", why);
    } else if community {
        work.note("neural_rendering",
            "Uses the community openNR library: experimental, not from NVIDIA and not checked on this card.");
    }
    if why.is_some() || work.get("neural_rendering") != "on" {
        let note = why.unwrap_or_else(|| "Turn Neural Rendering on first.".into());
        for row in NEURAL_ROWS {
            work.pause(row.0, &note);
        }
    }

    // Ambient occlusion (port: `validate_ray_tracing_switch`, `order_rt_switch.h`, `vk_order_ao.cpp`).
    let sliders = ["ao_power", "ao_length", "ao_rays", "ao_specular", "ao_march", "ao_normals", "ao_passes", "ao_radius"];
    let live_switch = arguments(script).get("ray-tracing-switch") == Some(&"1");
    if work.get("ambient_occlusion") != "1" {
        work.force("ray_traced_ambient", "0", "Needs ambient occlusion. Set Ambient occlusion to On.");
        for key in sliders {
            work.pause(key, "Turn Ambient occlusion on first.");
        }
    } else if work.get("ray_traced_ambient") != "1" {
        if live_switch {
            let why = "With Ray-traced occlusion off, this release adds no occlusion. Set Ray-traced occlusion to On.";
            work.note("ambient_occlusion", why);
            for key in sliders {
                work.pause(key, why);
            }
        } else {
            for key in ["ao_length", "ao_rays", "ao_march"] {
                work.pause(key, "Only used by ray-traced occlusion. Set Ray-traced occlusion to On.");
            }
        }
    }
    if work.get("reflections") != "1" {
        work.pause("reflection_strength", "Turn Screen-space reflections on first.");
    }

    // The output pass (port: `FsrPassRuns` in `ps4_graphics.h`, `write_runtime_config`).
    let filter = if drawn == 1920 { work.get("presentation_filter") } else { "linear" };
    let sharpens = reconstructs || drawn == wide || drawn < wide && filter == "fsr1";
    if !sharpens {
        let fix = if drawn > wide {
            format!("Set Render width to {wide} px or Resolution higher.")
        } else {
            "Set Upscaling mode to DLAA (Native), or use a 1920 px Render width with Output filter FSR 1.".into()
        };
        work.pause("upscaler_sharpening",
            &format!("No effect: the game draws {drawn} px wide for a {wide} px screen. {fix}"));
    }
    if !sharpens {
        let why = work.rules["upscaler_sharpening"].note.clone();
        work.pause("upscaler_sharpener", &why);
    } else if work.get("upscaler_sharpening") == "off" {
        work.pause("upscaler_sharpener", "Sharpness is off. Raise Sharpness to choose a filter.");
    }
    if reconstructs {
        work.pause("presentation_filter",
            "Not used: DLSS already scales to the screen. Set Upscaling mode to DLAA (Native) to use it.");
    } else if drawn != 1920 || wide <= 1920 {
        work.pause("presentation_filter",
            "Only used when the game draws 1920 px wide for a larger screen. Set Render width to 1920 px and Resolution to 2560x1440 or 3840x2160.");
    }

    // Port: `window.cpp`, both act on the captured mouse only.
    if work.get("aspect_ratio") == "16:9" {
        work.pause("bar_fill", "The 16:9 picture has no bars to fill.");
    }
    if work.get("mouse_look") != "1" {
        for key in ["mouse_sensitivity", "mouse_invert_y"] {
            work.pause(key, "Turn Mouse camera on first.");
        }
    }

    let picture = picture(script, &work, &base, Outcome { dlss, upscaling, output, wide, drawn, reconstructs, generating, warping });
    let mut sent = changed.clone();
    // The profile's note of its preset; no release takes it.
    sent.remove("preset");
    sent.remove("preset_base");
    // AMD's generator without an upscaler would be refused by the game.
    if fsr && !upscaling {
        sent.remove("frame_generator");
    }
    for (key, rule) in &work.rules {
        // Mirrors of another row: nothing to send.
        if key == "dlss5" || key == "aspectRatio" {
            continue;
        }
        if let Some(value) = &rule.value {
            if base.get(key) == Some(value) {
                sent.remove(key);
            } else {
                sent.insert(key.clone(), value.clone());
            }
        } else if rule.locked || changed.get(key).is_some_and(|v| rule.blocked.contains_key(v)) {
            sent.remove(key);
        }
    }
    Checked { rules: work.rules, sent, picture }
}

/// What `check` settled about the picture.
struct Outcome {
    dlss: bool,
    upscaling: bool,
    output: String,
    wide: u32,
    drawn: u32,
    reconstructs: bool,
    generating: bool,
    warping: bool,
}

/// The configuration the game gets, in the estimator's terms.
fn picture(script: &str, work: &Work<'_>, base: &Map, found: Outcome) -> Picture {
    // What a row holds for the game: forced, else the release's own where the player's choice is
    // not used, else the player's.
    let actual = |key: &str| -> &str {
        let own = || base.get(key).map(String::as_str).unwrap_or("");
        match work.rules.get(key).and_then(|rule| rule.value.as_deref()) {
            Some(value) => value,
            None if work.locked(key) || !work.usable(key) => own(),
            None => work.want.get(key).map(String::as_str).unwrap_or(""),
        }
    };
    let is = |key: &str, value: &str| actual(key) == value;
    let Outcome { dlss, upscaling, output, wide, drawn, reconstructs, generating, warping } = found;
    let height = output.split_once('x').and_then(|(_, h)| h.parse().ok()).unwrap_or(wide * 9 / 16);
    let multiplier = match actual("frame_generation") {
        "2x" if generating => 2,
        "3x" if generating => 3,
        "4x" if generating => 4,
        _ => 1,
    };
    let neural = !work.locked("neural_rendering") && is("neural_rendering", "on");
    let number = |key: &str, usual: u32| -> u32 {
        actual(key).trim_end_matches(['%', 'x']).parse().unwrap_or(usual)
    };
    let occlusion = is("ambient_occlusion", "1");
    let rays = occlusion && is("ray_traced_ambient", "1");
    let engine: u32 = arguments(script).get("frame-rate").and_then(|v| v.parse().ok()).unwrap_or(30);
    let cap = match actual("frame_rate") {
        "30" => 30,
        "60" => 60,
        "40" => 40,
        "120" => 120,
        other => other.parse().ok().filter(|cap| *cap > 0).unwrap_or(if engine > 0 { engine } else { 120 }),
    };
    Picture {
        output: (wide, height),
        drawn,
        full_frame: is("aspect_ratio", "16:9"),
        dlss,
        upscaling,
        reconstructs,
        dlss_preset: actual("dlssPreset").to_owned(),
        multiplier,
        hudless: generating && is("fg_hudless", "1"),
        warp: warping,
        neural,
        neural_scale: f64::from(number("neural_rendering_scale", 100)) / 100.0,
        neural_passes: number("neural_rendering_passes", 1),
        ambient: occlusion,
        rays,
        ray_count: actual("ao_rays").parse::<f64>().unwrap_or(2.0).round().max(1.0),
        reflections: is("reflections", "1"),
        shadows_high: is("shadow_quality", "high"),
        cap,
    }
}

/// What a start adds to the release's script, and the choices it was made from.
pub fn start_arguments(script: &str, changed: &Map, install: &Install) -> (Map, Vec<String>) {
    let sent = check(script, changed, install).sent;
    let mut extra = known(extra_arguments(&sent), &install.python);
    extra.extend(upscaler_mode_arguments(script, &sent, &install.python));
    guard(script, &mut extra, install);
    post_effects(script, &mut extra, &sent, install);
    (sent, extra)
}

/// Motion blur and depth of field under DLSS Super Resolution, decided on the whole command line
/// once everything else is settled (port: `post_effect_selection` in `order1886.py`). The last of
/// a repeated argument wins, and the one flag without a value goes at the end.
fn post_effects(script: &str, extra: &mut Vec<String>, sent: &Map, install: &Install) {
    let line = format!("{script} {}", extra.join(" "));
    let args = arguments(&line);
    let upscales = args.get("dlss-output").is_some_and(|v| *v != "off");
    let given = args.get("disable-effects").copied().unwrap_or("");
    let mut off: Vec<&str> = given.split(',').filter(|name| !name.is_empty() && *name != "\"\"").collect();
    let before = off.clone();
    let mut mode = args.get("motion-blur").copied();
    let mut add: Vec<String> = Vec::new();
    if upscales && mode.is_some_and(|mode| mode != "off") {
        mode = Some("off");
        add.extend(["--motion-blur".into(), "off".into()]);
    }
    // A mode that draws the blur never travels with the blur on the off list.
    if mode.is_some_and(|mode| mode != "off") {
        off.retain(|name| *name != "motion_blur");
    }
    let focus = upscales && install.sr_dof && sent.get("depth_of_field").is_none_or(|v| v != "off");
    if focus {
        off.retain(|name| *name != "depth_of_field");
    }
    if off != before {
        let list = if off.is_empty() { "\"\"".into() } else { off.join(",") };
        add.extend(["--disable-effects".into(), list]);
    }
    if focus {
        add.push("--experimental-sr-dof".into());
    }
    extra.extend(add);
}

/// The last look at the whole command line: nothing `order1886.py` refuses may leave here, not
/// even a release script's own argument that a change no longer goes with.
fn guard(script: &str, extra: &mut Vec<String>, install: &Install) {
    let line = format!("{script} {}", extra.join(" "));
    let args = arguments(&line);
    let get = |name: &str, default: &'static str| args.get(name).copied().unwrap_or(default);
    let temporal = match get("temporal", "off") {
        "auto" if install.dlss => "dlss",
        "auto" => "fsr3",
        other => other,
    };
    let dlss = temporal == "dlss";
    // AMD's generator also takes what FSR upscaled, one frame at a time.
    let fsr = get("fg-provider", "dlss") == "fsr";
    let mut off = Vec::new();
    let output = get("dlss-output", "off");
    if output != "off" {
        let drawn: u32 = get("render-width", "1920").parse().unwrap_or(1920);
        if !dlss || output != get("output-resolution", "1920x1080") || width(output).is_none_or(|w| w <= drawn) {
            off.push(("--dlss-output", "off"));
        }
    }
    if get("neural-rendering", "0") != "0" && !(dlss && (install.neural || install.community_neural())) {
        off.push(("--neural-rendering", "0"));
    }
    if get("frame-generation", "0") != "0" && !(dlss || fsr && temporal == "fsr3") {
        off.push(("--frame-generation", "0"));
    } else if fsr && !["0", "1"].contains(&get("frame-generation", "0")) {
        off.push(("--frame-generation", "1"));
    }
    if fsr && !(dlss || temporal == "fsr3") {
        off.push(("--fg-provider", "dlss"));
    }
    if get("frame-warp", "0") != "0" && !(dlss && install.warp) {
        off.push(("--frame-warp", "0"));
    }
    if get("ambient-occlusion", "0") == "0" {
        for (name, arg) in [("ray-traced-ambient", "--ray-traced-ambient"), ("ray-tracing-switch", "--ray-tracing-switch")] {
            if get(name, "0") != "0" {
                off.push((arg, "0"));
            }
        }
    }
    if get("reflections", "0") == "0" && get("reflection-coverage", "0") != "0" {
        off.push(("--reflection-coverage", "0"));
    }
    extra.extend(off.into_iter().flat_map(|(name, value)| [name.to_owned(), value.to_owned()]));
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::allowed;

    const SCRIPT: &str = "x --render-width 3840 --output-resolution 3840x2160 --presentation-filter linear \
        --frame-rate 60 --ambient-occlusion 1 --reflections 1 --temporal dlss --live-controls 1 \
        --ray-traced-ambient 1 --ray-tracing-switch 1 --reflection-coverage 1";

    /// A release that takes everything.
    pub(crate) fn full() -> Install {
        let own = &supported().own;
        let names = ARGUMENTS
            .iter()
            .map(|row| row.1)
            .chain(NEURAL_ROWS.iter().map(|row| row.1))
            .chain(own.iter().filter_map(|spec| spec.arg.as_deref()));
        let mut python: String = names.map(|name| format!("add_argument('--{name}')\n")).collect();
        python += "('temporal=auto', 'dlss-preset=auto', 'reflex=auto', 'sharpener=cas', \
            'frame-generation=2', 'frame-generation=3')";
        python += "add_argument('--motion-blur') add_argument('--experimental-sr-dof')";
        Install { python, dlss: true, neural: true, warp: true, blur: true, sr_dof: true, ..Install::default() }
    }

    fn map(pairs: &[(&str, &str)]) -> Map {
        let map: Map = pairs.iter().map(|(k, v)| ((*k).to_owned(), (*v).to_owned())).collect();
        assert!(map.iter().all(|(k, v)| allowed(k, v)), "{map:?}");
        map
    }

    fn run(pairs: &[(&str, &str)]) -> Checked {
        check(SCRIPT, &map(pairs), &full())
    }

    fn locked(checked: &Checked, key: &str) -> bool {
        checked.rules.get(key).is_some_and(|rule| rule.locked)
    }

    #[test]
    fn frame_warp_gives_way_to_frame_generation_and_keeps_the_choice() {
        let both = run(&[("frame_generation", "2x"), ("frame_warp", "on"), ("frame_warp_reach", "3.0")]);
        assert_eq!(both.sent, map(&[("frame_generation", "2x"), ("reflex", "on")]));
        assert_eq!(both.rules["frame_warp"].value.as_deref(), Some("off"));
        assert!(both.rules["frame_warp"].note.contains("Set Frame generation to Off"));
        assert!(locked(&both, "frame_warp_reach") && locked(&both, "frame_warp"));
        let warp = run(&[("frame_warp", "on")]);
        assert_eq!(warp.sent, map(&[("frame_warp", "on"), ("reflex", "on")]));
        assert!(warp.rules["reflex"].blocked.contains_key("off"));
        let boost = run(&[("frame_warp", "on"), ("reflex", "boost")]);
        assert_eq!(boost.sent["reflex"], "boost");
    }

    #[test]
    fn without_dlss_everything_that_needs_it_is_off() {
        for upscaler in ["off", "fsr"] {
            let found = run(&[("upscaler", upscaler), ("frame_generation", "4x"), ("frame_warp", "on"),
                ("neural_rendering", "on"), ("dlssPreset", "M"), ("upscaler_mode", "performance")]);
            assert_eq!(found.sent, map(&[("upscaler", upscaler)]));
            for key in ["frame_generation", "frame_warp", "neural_rendering", "dlss5", "dlssPreset",
                "neural_rendering_strength", "fg_hudless", "sr_mip_bias"] {
                assert!(locked(&found, key) && !found.rules[key].note.is_empty(), "{upscaler} {key}");
            }
        }
        assert!(locked(&run(&[("upscaler", "off")]), "sr_motion_repair"));
        assert!(!locked(&run(&[("upscaler", "fsr")]), "sr_motion_repair"));
    }

    #[test]
    fn modes_need_dlss_and_a_large_picture() {
        let small = run(&[("resolution", "1920x1080"), ("upscaler_mode", "performance")]);
        assert_eq!(small.sent, map(&[("resolution", "1920x1080")]));
        assert!(small.rules["upscaler_mode"].note.contains("Set Resolution"));
        let fast = run(&[("upscaler_mode", "performance"), ("render_width", "2560")]);
        assert_eq!(fast.rules["render_width"].value.as_deref(), Some("1920"));
        assert_eq!(fast.rules["motion_blur"].value.as_deref(), Some("off"));
        assert!(!locked(&fast, "sr_mip_bias") && locked(&fast, "presentation_filter"));
        let native = run(&[("upscaler_mode", "native")]);
        assert!(!locked(&native, "motion_blur") && locked(&native, "sr_mip_bias"));
    }

    #[test]
    fn what_has_no_effect_is_paused() {
        let dry = run(&[("ambient_occlusion", "0"), ("ao_power", "2.0"), ("reflections", "0")]);
        assert_eq!(dry.rules["ray_traced_ambient"].value.as_deref(), Some("0"));
        assert!(locked(&dry, "ao_power") && locked(&dry, "reflection_strength"));
        assert!(!dry.sent.contains_key("ao_power"));
        assert!(locked(&run(&[("ray_traced_ambient", "0")]), "ao_power"));
        assert!(locked(&run(&[]), "upscaler_sharpener"));
        assert!(!locked(&run(&[("upscaler_sharpening", "0.5")]), "upscaler_sharpener"));
        let narrow = run(&[("render_width", "2560"), ("upscaler_sharpening", "0.5")]);
        assert!(locked(&narrow, "upscaler_sharpening") && !narrow.sent.contains_key("upscaler_sharpening"));
        let fsr1 = run(&[("render_width", "1920"), ("presentation_filter", "fsr1")]);
        assert!(!locked(&fsr1, "upscaler_sharpening") && !locked(&fsr1, "presentation_filter"));
        assert!(locked(&run(&[("mouse_look", "0")]), "mouse_sensitivity"));
        let nr = run(&[("neural_rendering_scale", "50%")]);
        assert!(locked(&nr, "neural_rendering_scale") && !nr.sent.contains_key("neural_rendering_scale"));
        assert!(!locked(&run(&[("neural_rendering", "on")]), "neural_rendering_scale"));
    }

    #[test]
    fn the_only_generator_shows_as_dlss_and_is_never_sent() {
        for pairs in [&[][..], &[("upscaler", "off")], &[("frame_generator", "dlss"), ("frame_generation", "2x")]] {
            let found = run(pairs);
            assert_eq!(found.rules["frame_generator"].value.as_deref(), Some("dlss"));
            assert!(locked(&found, "frame_generator") && !found.sent.contains_key("frame_generator"));
            assert!(found.rules["frame_generator"].note.contains("not supported yet"));
        }
        assert!(allowed("frame_generator", "fsr") && !allowed("frame_generator", "xess"));
        // A release without the second generator drops a saved choice of it.
        let old = run(&[("frame_generator", "fsr"), ("frame_generation", "2x")]);
        assert_eq!(old.rules["frame_generator"].value.as_deref(), Some("dlss"));
        assert_eq!(old.sent, map(&[("frame_generation", "2x"), ("reflex", "on")]));
    }

    /// A release that also has AMD's generator.
    fn with_fsr() -> Install {
        let mut install = full();
        install.python += "('fg-provider=fsr') add_argument('--fg-provider')";
        install
    }

    fn card(name: &str, arch: &str) -> Option<GpuSupport> {
        let machine = crate::Machine { gpu: name.into(), nvidia: true, arch: arch.into(), ..Default::default() };
        Some(crate::gpu_support(&machine))
    }

    #[test]
    fn the_community_opennr_library_gives_neural_rendering_on_rtx_20_to_40_only() {
        let on = map(&[("neural_rendering", "on")]);
        let found = |name: &str, arch: &str, driver: Option<&str>, community_nr: bool| {
            let machine = crate::Machine {
                gpu: name.into(), nvidia: true, arch: arch.into(), driver: driver.map(Into::into),
                ..Default::default()
            };
            let mut install = full();
            install.python += "ORDER1886_NR_COMPAT_DIR";
            (install.neural, install.community_nr) = (false, community_nr);
            install.card = Some(crate::gpu_support(&machine));
            check(SCRIPT, &on, &install)
        };
        for (name, arch) in [("RTX 2060", "turing"), ("RTX 3080", "ampere"), ("RTX 4090", "ada")] {
            let with = found(name, arch, Some("621.14"), true);
            assert_eq!(with.sent, on, "{name}");
            let mut install = full();
            (install.neural, install.community_nr) = (false, true);
            install.python += "ORDER1886_NR_COMPAT_DIR";
            let line = start_arguments(SCRIPT, &on, &install).1.join(" ");
            assert_eq!(arguments(&line).get("neural-rendering"), Some(&"1"), "{name}: {line}");
            assert!(with.picture.neural && with.rules["neural_rendering"].note.contains("community openNR"));
            let without = found(name, arch, None, false);
            assert!(locked(&without, "neural_rendering") && without.sent.is_empty(), "{name}");
            assert!(without.rules["neural_rendering"].note.contains("openNR (community, experimental)"), "{name}");
            let old = found(name, arch, Some("610.62"), true);
            assert!(locked(&old, "neural_rendering"), "{name}");
            assert!(old.rules["neural_rendering"].note.contains("610.88 or newer"), "{name}");
        }
        // RTX 50 does not take it: without NVIDIA's own library there is nothing.
        let fifty = found("RTX 5080", "blackwell", Some("621.14"), true);
        assert!(fifty.rules["neural_rendering"].note.contains("nvngx_dlssnr.dll"));
        for (name, arch) in [("GeForce GTX 1660", "turing"), ("RTX 9999", "unknown")] {
            assert!(locked(&found(name, arch, None, true), "neural_rendering"), "{name}");
        }
        // The port's test switch puts it on any RTX card.
        let forced = card("RTX 5080", "blackwell").map(|c| c.forced(|name| name == "ORDER1886_NR_COMPAT_FORCE"));
        let install = Install { neural: false, community_nr: true, card: forced, ..full() };
        assert_eq!(check(SCRIPT, &on, &install).sent, on);
    }

    #[test]
    fn automatic_presets_never_select_the_community_library() {
        let install = Install { neural: false, community_nr: true, ..full() };
        for (gpu, arch) in [("RTX 3080", "ampere"), ("RTX 4090", "ada")] {
            let machine = crate::Machine {
                gpu: format!("NVIDIA GeForce {gpu}"), nvidia: true, arch: arch.into(), vram_mib: 24576,
                display_w: 3840, display_h: 2160, refresh_hz: 120, ram_mib: 65536, threads: 24,
                ..Default::default()
            };
            let found = crate::graphics(SCRIPT, &Map::new(), &install, &machine);
            assert!(found.presets.iter().all(|preset| preset.values["neural_rendering"] != "on"), "{gpu}");
            // The player's own choice stands and is not reported as refused.
            let mine = map(&[("neural_rendering", "on")]);
            let found = crate::graphics(SCRIPT, &mine, &install, &machine);
            assert!(found.overrides.is_empty(), "{gpu}: {:?}", found.overrides);
            assert_eq!(found.settings["neural_rendering"].state, Some("experimental"));
        }
    }

    #[test]
    fn amds_generator_is_passed_only_when_chosen_and_makes_one_frame() {
        let install = with_fsr();
        // Offered, not chosen: nothing changes and nothing is sent.
        let plain = start_arguments(SCRIPT, &Map::new(), &install);
        assert_eq!(plain, start_arguments(SCRIPT, &Map::new(), &full()));
        assert!(!check(SCRIPT, &Map::new(), &install).rules["frame_generator"].locked);
        for upscaler in ["dlss", "fsr"] {
            let changed = map(&[("upscaler", upscaler), ("frame_generator", "fsr"), ("frame_generation", "2x")]);
            let (sent, extra) = start_arguments(SCRIPT, &changed, &install);
            assert_eq!((sent["frame_generator"].as_str(), sent["frame_generation"].as_str()), ("fsr", "2x"));
            let line = extra.join(" ");
            assert_eq!(arguments(&line).get("fg-provider"), Some(&"fsr"), "{upscaler}: {line}");
            assert_eq!(arguments(&line).get("frame-generation"), Some(&"1"), "{upscaler}: {line}");
        }
        // More than one generated frame is DLSS's alone.
        let three = check(SCRIPT, &map(&[("frame_generator", "fsr"), ("frame_generation", "4x")]), &install);
        assert_eq!(three.sent["frame_generation"], "2x");
        assert!(three.rules["frame_generation"].blocked.contains_key("3x"));
        assert_eq!(three.picture.multiplier, 2);
        // Without an upscaler there is nothing to generate from, and the game would refuse the name.
        let off = start_arguments(SCRIPT, &map(&[("upscaler", "off"), ("frame_generator", "fsr"),
            ("frame_generation", "2x")]), &install);
        assert!(!off.1.iter().any(|word| word == "--fg-provider"), "{:?}", off.1);
        // FSR upscaling with the DLSS generator still has no frame generation.
        let dlss = check(SCRIPT, &map(&[("upscaler", "fsr"), ("frame_generation", "2x")]), &install);
        assert_eq!(dlss.rules["frame_generation"].value.as_deref(), Some("off"));
    }

    #[test]
    fn a_card_is_held_back_only_where_it_cannot_run_the_feature() {
        let both = map(&[("neural_rendering", "on"), ("frame_generation", "2x")]);
        for (name, arch) in [("NVIDIA GeForce RTX 2070", "turing"), ("NVIDIA GeForce RTX 3080", "ampere"),
            ("NVIDIA GeForce RTX 4090", "ada")] {
            let install = Install { card: card(name, arch), ..with_fsr() };
            let found = check(SCRIPT, &both, &install);
            assert_eq!(found.rules["neural_rendering"].value.as_deref(), Some("off"), "{name}");
            assert!(found.rules["neural_rendering"].note.starts_with("Needs GeForce RTX 50"), "{name}");
            assert!(!found.sent.contains_key("neural_rendering") && !found.picture.neural, "{name}");
            let blocked = &found.rules["frame_generation"].blocked;
            assert_eq!(blocked.contains_key("2x"), arch != "ada", "{name}");
            assert!(blocked.contains_key("3x"), "{name}");
            assert_eq!(found.picture.multiplier, if arch == "ada" { 2 } else { 1 }, "{name}");
            // The player can still choose AMD's generator.
            let mut fsr = both.clone();
            fsr.insert("frame_generator".into(), "fsr".into());
            assert_eq!(check(SCRIPT, &fsr, &install).picture.multiplier, 2, "{name}");
        }
        // Blackwell, a newer card and an unrecognised one are left alone.
        let free = check(SCRIPT, &both, &full());
        for install in [
            Install { card: card("NVIDIA GeForce RTX 5080", "blackwell"), ..full() },
            Install { card: card("NVIDIA GeForce RTX 6090", "unknown"), ..full() },
            Install { card: card("NVIDIA RTX A6000", "unknown"), ..full() },
        ] {
            let found = check(SCRIPT, &both, &install);
            assert_eq!(found.sent, free.sent);
            assert!(!locked(&found, "neural_rendering"));
        }
    }

    #[test]
    fn what_the_port_does_not_take_shows_the_truth_and_is_never_sent() {
        let found = run(&[]);
        for (key, value, _) in NOT_SENT {
            assert!(allowed(key, value), "{key}");
            assert_eq!(found.rules[key].value.as_deref(), Some(value), "{key}");
            assert!(locked(&found, key) && found.rules[key].note.contains("supported yet"), "{key}");
            assert!(!found.sent.contains_key(key), "{key}");
            assert_eq!(crate::script_values(SCRIPT).0[key], value, "{key}");
        }
    }

    #[test]
    fn the_aspect_ratio_row_follows_the_order_tab() {
        let as_released = run(&[]);
        assert_eq!(as_released.rules["aspectRatio"].value.as_deref(), Some("original"));
        assert!(locked(&as_released, "aspectRatio") && as_released.rules["aspectRatio"].note.contains("Framing"));
        let wide = run(&[("aspect_ratio", "16:9")]);
        assert_eq!(wide.rules["aspectRatio"].value.as_deref(), Some("16:9"));
        assert_eq!(wide.sent, map(&[("aspect_ratio", "16:9")]));
        // A release that cannot change it runs its own.
        let old = Install { python: "add_argument('--vsync')".into(), dlss: true, ..Install::default() };
        let found = check(SCRIPT, &map(&[("aspect_ratio", "16:9")]), &old);
        assert_eq!(found.rules["aspectRatio"].value.as_deref(), Some("original"));
        assert!(found.rules["aspectRatio"].note.contains("does not have this setting"));
    }

    /// Sharpness raised from the release's "off": the filter is free again.
    #[test]
    fn a_sharpness_value_frees_the_filter() {
        assert_eq!(run(&[]).rules["upscaler_sharpener"].note, "Sharpness is off. Raise Sharpness to choose a filter.");
        for value in ["0.1", "0.2", "1"] {
            let found = run(&[("upscaler_mode", "quality"), ("upscaler_sharpening", value)]);
            assert!(!locked(&found, "upscaler_sharpener") && !locked(&found, "upscaler_sharpening"), "{value}");
        }
    }

    #[test]
    fn an_older_release_locks_what_it_lacks() {
        let old = Install { python: "add_argument('--temporal') add_argument('--vsync')".into(), dlss: true,
            ..Install::default() };
        let changed = map(&[("frame_warp", "on"), ("frame_generation", "3x"), ("neural_rendering", "on"),
            ("reflex", "auto"), ("shadow_quality", "high"), ("vsync", "off")]);
        let found = check(SCRIPT, &changed, &old);
        assert_eq!(found.sent, map(&[("vsync", "off")]));
        assert!(found.rules["frame_warp"].note.contains("R03.6"));
        assert!(locked(&found, "shadow_quality") && locked(&found, "reflex"));
    }

    #[test]
    fn a_script_argument_that_no_longer_fits_is_switched_off() {
        let script = format!("{SCRIPT} --dlss-output 3840x2160 --render-width 1920 --frame-generation 1");
        let (_, extra) = start_arguments(&script, &map(&[("upscaler", "fsr")]), &full());
        let extra = extra.join(" ");
        for part in ["--dlss-output off", "--frame-generation 0"] {
            assert!(extra.contains(part), "{extra}");
        }
    }

    fn line(script: &str, pairs: &[(&str, &str)], install: &Install) -> (Map, String) {
        let (sent, extra) = start_arguments(script, &map(pairs), install);
        (sent, extra.join(" "))
    }

    /// The last value of an argument on the whole command line, as `argparse` takes it.
    fn last(script: &str, extra: &str, name: &str) -> String {
        arguments(&format!("{script} {extra}")).get(name).copied().unwrap_or("").to_owned()
    }

    #[test]
    fn motion_blur_levels_reach_the_game_natively_and_are_off_under_upscaling() {
        let script = format!("{SCRIPT} --motion-blur auto");
        assert_eq!(crate::script_values(&script).0["motion_blur"], "auto");
        assert_eq!(line(&script, &[], &full()).1, "");
        for mode in ["off", "low", "medium", "high"] {
            for fg in ["off", "2x", "4x"] {
                let (_, extra) = line(&script, &[("motion_blur", mode), ("frame_generation", fg)], &full());
                assert_eq!(last(&script, &extra, "motion-blur"), mode, "{extra}");
                assert_eq!(last(&script, &extra, "disable-effects").contains("motion_blur"), mode == "off", "{extra}");
            }
        }
        for mode in ["off", "low", "medium", "high", "auto"] {
            let (_, extra) = line(&script, &[("motion_blur", mode), ("upscaler_mode", "quality")], &full());
            assert_eq!(last(&script, &extra, "motion-blur"), "off", "{extra}");
            assert!(last(&script, &extra, "disable-effects").contains("motion_blur"), "{extra}");
        }
        let found = check(&script, &map(&[("upscaler_mode", "quality"), ("motion_blur", "low")]), &full());
        assert!(locked(&found, "motion_blur") && found.rules["motion_blur"].note.contains("use DLAA or native"));
    }

    #[test]
    fn depth_of_field_under_upscaling_is_experimental_and_follows_the_choice() {
        let script = format!("{SCRIPT} --motion-blur auto");
        for fg in ["off", "2x", "4x"] {
            let chosen = [("upscaler_mode", "performance"), ("frame_generation", fg), ("film_grain", "off")];
            let (_, extra) = line(&script, &chosen, &full());
            assert!(extra.ends_with("--experimental-sr-dof"), "{extra}");
            assert_eq!(last(&script, &extra, "disable-effects"), "motion_blur,film_grain", "{extra}");
            assert_eq!(last(&script, &extra, "dlss-output"), "3840x2160", "{extra}");
        }
        let (_, extra) = line(&script, &[("upscaler_mode", "quality"), ("depth_of_field", "off")], &full());
        assert!(!extra.contains("experimental"), "{extra}");
        assert!(last(&script, &extra, "disable-effects").contains("depth_of_field"), "{extra}");
        assert!(!line(&script, &[("upscaler_mode", "native")], &full()).1.contains("experimental"));
        let found = check(&script, &map(&[("upscaler_mode", "quality")]), &full());
        assert!(!locked(&found, "depth_of_field") && found.rules["depth_of_field"].note.contains("Experimental"));
    }

    #[test]
    fn releases_without_the_levels_keep_off_and_on_and_the_old_locks() {
        let old = Install { blur: false, sr_dof: false, ..full() };
        for mode in ["low", "medium", "auto"] {
            let found = check(SCRIPT, &map(&[("motion_blur", mode)]), &old);
            assert_eq!(found.rules["motion_blur"].value.as_deref(), Some("high"));
            assert!(!locked(&found, "motion_blur") && !found.sent.contains_key("motion_blur"));
        }
        let python = old.python.replace("add_argument('--motion-blur') add_argument('--experimental-sr-dof')", "");
        let old = Install { python, ..old };
        let (_, extra) = line(SCRIPT, &[("motion_blur", "off")], &old);
        assert_eq!(extra, "--disable-effects motion_blur");
        let (_, extra) = line(SCRIPT, &[("upscaler_mode", "quality")], &old);
        assert!(!extra.contains("experimental") && !extra.contains("--motion-blur"), "{extra}");
        assert_eq!(last(SCRIPT, &extra, "disable-effects"), "motion_blur,depth_of_field", "{extra}");
    }

    #[test]
    fn vsync_is_locked_on_where_mailbox_pacing_decides_presentation() {
        let paced = format!("{SCRIPT} --vsync 1 --mailbox-pacing 1");
        let found = check(&paced, &map(&[("vsync", "off")]), &full());
        assert_eq!(found.rules["vsync"].value.as_deref(), Some("on"));
        assert!(locked(&found, "vsync") && found.rules["vsync"].note.contains("Mailbox"));
        assert!(!found.sent.contains_key("vsync"));
        assert!(!locked(&run(&[("vsync", "off")]), "vsync"));
    }

    /// With ORDER1886_PROJECT and ORDER1886_SWEEP set: the command lines of many random
    /// choices for real releases, to be checked with the releases' own validators.
    #[test]
    fn command_lines_for_real_releases() {
        let (Some(project), Ok(out)) = (std::env::var_os("ORDER1886_PROJECT"), std::env::var("ORDER1886_SWEEP"))
        else {
            return;
        };
        let list = supported();
        let mut keys: Vec<(String, Vec<String>)> = list.settings.clone().into_iter().collect();
        for spec in &list.own {
            let choices = match &spec.choices {
                Some(choices) => choices.iter().map(|(v, _)| v.clone()).collect(),
                None => vec![spec.min.unwrap_or(0.0).to_string(), spec.max.unwrap_or(1.0).to_string()],
            };
            keys.push((spec.key.clone(), choices));
        }
        let mut seed = 0x2545_f491_4f6c_dd1d_u64;
        let mut next = move |n: usize| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            (seed % n as u64) as usize
        };
        let mut lines = String::new();
        let releases = Path::new(&project).join("releases");
        for entry in fs::read_dir(releases).unwrap().flatten() {
            let id = entry.file_name().into_string().unwrap();
            let Ok(script) = fs::read_to_string(entry.path().join(format!("Play-{id}.cmd"))) else { continue };
            let install = Install::read(&entry.path(), &script);
            let Some(call) = script.lines().find(|line| line.contains("order1886.py\"")) else { continue };
            for _ in 0..600 {
                let mut changed = Map::new();
                for (key, choices) in &keys {
                    if next(3) == 0 {
                        changed.insert(key.clone(), choices[next(choices.len())].clone());
                    }
                }
                let (_, extra) = start_arguments(&script, &changed, &install);
                lines += &format!("{id}\t{call} {}\n", extra.join(" "));
            }
        }
        fs::write(out, lines).unwrap();
    }
}
