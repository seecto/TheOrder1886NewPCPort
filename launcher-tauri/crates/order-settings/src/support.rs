//! Which NVIDIA features a card can run at all. This is capability, not speed: cost never makes a
//! feature unsupported. Sources: NVIDIA-COMPATIBILITY-MATRIX.md and DLSS5-AND-OPENNR.md in the
//! project's engineering notes; nothing here was run on a card other than the RTX 5080.

use crate::Machine;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Support {
    Yes,
    No(&'static str),
    /// Missing evidence; the reason names it.
    Unknown(&'static str),
}

impl Support {
    pub fn word(self) -> String {
        match self {
            Self::Yes => "yes".into(),
            Self::No(why) => format!("no: {why}"),
            Self::Unknown(why) => format!("unknown: {why}"),
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub struct GpuSupport {
    /// DLSS Super Resolution and DLAA.
    pub sr: Support,
    /// DLSS Frame Generation 2x.
    pub fg: Support,
    /// Frame Generation 3x and 4x.
    pub mfg: Support,
    /// DLSS 5 neural rendering.
    pub nr: Support,
    /// The community openNR library's neural rendering.
    pub nr_compat: Support,
    /// The community DLSS INT8 package.
    pub int8: Support,
    /// The community MFG Unlocker, for 3x and 4x on RTX 40.
    pub unlocker: Support,
    /// The reported driver is too old for openNR, which no test switch changes.
    old_driver: bool,
    /// An NVIDIA card without RTX is in the PC: no test switch opens DLSS INT8 then.
    int8_never: bool,
}

impl GpuSupport {
    /// The port's test switches (`ORDER1886_NR_COMPAT_FORCE`, `ORDER1886_DLSS_INT8_FORCE`) let a
    /// community package run on any RTX card (DLSS INT8: only where every NVIDIA card is RTX).
    /// `set` says whether a variable is "1".
    pub fn forced(mut self, set: impl Fn(&str) -> bool) -> Self {
        if !matches!(self.sr, Support::No(_)) {
            let generation = [Support::No(OPEN_NR_50), Support::No(OPEN_NR_CARDS)];
            if set("ORDER1886_NR_COMPAT_FORCE") && !self.old_driver && generation.contains(&self.nr_compat) {
                self.nr_compat = Support::Yes;
            }
            if set("ORDER1886_DLSS_INT8_FORCE") && !self.int8_never {
                self.int8 = Support::Yes;
            }
        }
        self
    }
}

const NOT_RTX: &str = "DLSS needs a GeForce RTX card.";
const NOT_SEEN: &str = "This card's generation is not recognised; the game asks the driver at start.";
const NR_50: &str = "Needs GeForce RTX 50; NVIDIA has not released a runtime for this card.";
const NR_NEWER: &str = "Only ever run on RTX 50; the game asks the driver at start.";
const OPEN_NR_50: &str = "RTX 50 runs NVIDIA's own neural rendering library; openNR is for RTX 20, 30 and 40.";
const OPEN_NR_CARDS: &str = "openNR is for GeForce RTX 20, 30 and 40.";
const OPEN_NR_UNSEEN: &str = "openNR is not used: this card's generation is not recognised.";
const OPEN_NR_DRIVER: &str = "openNR needs NVIDIA driver 610.88 or newer.";
const UNLOCKER_CARDS: &str = "MFG Unlocker here is for GeForce RTX 40.";
pub(crate) const UNLOCKER_EVERY_CARD: &str = "MFG Unlocker needs every NVIDIA card in this PC to be a GeForce RTX 40.";
const INT8_CARDS: &str = "DLSS INT8 is for GeForce RTX 20 and 30.";
pub(crate) const INT8_EVERY_CARD: &str = "DLSS INT8 needs every NVIDIA card in this PC to be a GeForce RTX 20 or 30.";
/// The oldest driver the port loads openNR with.
const OPEN_NR_DRIVER_FROM: (u32, u32) = (610, 88);

/// A driver version such as "621.14". A driver that is not reported holds nothing back: the game
/// asks it at start.
fn older_than(driver: Option<&str>, least: (u32, u32)) -> bool {
    let parts = driver.and_then(|text| text.split_once('.'));
    let number = |text: &str| text.parse::<u32>().ok();
    parts.and_then(|(major, minor)| Some((number(major)?, number(minor)?))).is_some_and(|found| found < least)
}

/// An RTX card numbered above the generations known here (`RTX 60xx` and later).
pub fn newer_generation(machine: &Machine) -> bool {
    let name = machine.gpu.to_ascii_uppercase();
    machine.nvidia
        && machine.arch == "unknown"
        && name.split("RTX").nth(1).is_some_and(|rest| {
            let digits: String = rest.trim_start().chars().take_while(char::is_ascii_digit).collect();
            digits.len() == 4 && digits.parse::<u32>().is_ok_and(|number| number >= 6000)
        })
}

fn has_rtx(name: &str) -> bool {
    name.to_ascii_uppercase().contains("RTX")
}

/// The render card's abilities. DLSS INT8 also looks at every other NVIDIA card: it hooks NGX for
/// the whole process, so the port loads it only where all of them are cards it is for
/// (`gpu/dlss_bridge/hw_route.h`, `Int8Problem`).
pub fn gpu_support(machine: &Machine) -> GpuSupport {
    let mut found = card_support(machine);
    let unfit = |(name, arch): &(String, String)| {
        let alone = Machine { gpu: name.clone(), nvidia: true, arch: arch.clone(), ..Machine::default() };
        card_support(&alone).int8 != Support::Yes
    };
    if found.int8 == Support::Yes && machine.nvidia_cards.iter().any(unfit) {
        found.int8 = Support::No(INT8_EVERY_CARD);
    }
    // The unlocker patches the whole process too (port: `MfgProblem`).
    let not_forty = |(name, arch): &(String, String)| {
        let alone = Machine { gpu: name.clone(), nvidia: true, arch: arch.clone(), ..Machine::default() };
        card_support(&alone).unlocker != Support::Yes
    };
    if found.unlocker == Support::Yes && machine.nvidia_cards.iter().any(not_forty) {
        found.unlocker = Support::No(UNLOCKER_EVERY_CARD);
    }
    found.int8_never = machine.nvidia_cards.iter().any(|(name, _)| !has_rtx(name));
    found
}

fn card_support(machine: &Machine) -> GpuSupport {
    let rtx = machine.nvidia && has_rtx(&machine.gpu);
    let all = |support| GpuSupport {
        sr: support, fg: support, mfg: support, nr: support, nr_compat: support, int8: support,
        unlocker: support, old_driver: false, int8_never: false,
    };
    if !rtx {
        return all(Support::No(NOT_RTX));
    }
    let old_driver = older_than(machine.driver.as_deref(), OPEN_NR_DRIVER_FROM);
    let open = if old_driver {
        Support::No(OPEN_NR_DRIVER)
    } else {
        Support::Yes
    };
    let no_int8 = Support::No(INT8_CARDS);
    let fg = Support::No("DLSS Frame Generation needs a GeForce RTX 40 or newer.");
    let mfg = Support::No("Frame Generation 3x and 4x need a GeForce RTX 50 or newer.");
    let no_unlocker = Support::No(UNLOCKER_CARDS);
    let older = GpuSupport {
        sr: Support::Yes, fg, mfg, nr: Support::No(NR_50), nr_compat: open, int8: Support::Yes,
        unlocker: no_unlocker, old_driver, int8_never: false,
    };
    let newer = GpuSupport {
        sr: Support::Yes, fg: Support::Yes, mfg: Support::Yes, nr: Support::Yes,
        nr_compat: Support::No(OPEN_NR_50), int8: no_int8, unlocker: no_unlocker, old_driver,
        int8_never: false,
    };
    match machine.arch.as_str() {
        "turing" | "ampere" => older,
        "ada" => GpuSupport { fg: Support::Yes, int8: no_int8, unlocker: Support::Yes, ..older },
        "blackwell" => newer,
        _ if newer_generation(machine) => {
            GpuSupport { nr: Support::Unknown(NR_NEWER), nr_compat: Support::No(OPEN_NR_CARDS), ..newer }
        }
        _ => GpuSupport {
            nr_compat: Support::No(OPEN_NR_UNSEEN), int8: no_int8, ..all(Support::Unknown(NOT_SEEN))
        },
    }
}

/// A processor that may not feed 60 real frames. The game's processor cost is not modelled, so
/// this only warns.
pub fn weak_processor(machine: &Machine) -> bool {
    match machine.physical_cores {
        Some(cores) => cores < 6,
        None => machine.threads > 0 && machine.threads < 12,
    }
}
