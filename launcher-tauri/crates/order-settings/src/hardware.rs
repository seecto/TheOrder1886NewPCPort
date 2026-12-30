//! The one description of this PC (schema 1): what Windows, DXGI and Vulkan answered, each value
//! with its source. Unknown is null, never zero. The launcher fills it; the presets, the estimate
//! and the hardware list read it.

use serde::Serialize;

use crate::{Machine, support::gpu_support};

pub const SCHEMA: u32 = 1;
/// Vulkan 1.3, the port's `TargetVulkanApiVersion`.
const PORT_API: u32 = (1 << 22) | (3 << 12);
const NVIDIA: u32 = 0x10de;

#[derive(Clone, Serialize, Debug, PartialEq)]
pub struct Fact<T> {
    pub value: Option<T>,
    /// Where the value is from, or why there is none.
    pub source: &'static str,
}

impl<T> Default for Fact<T> {
    fn default() -> Self {
        Self { value: None, source: "not queried" }
    }
}

impl<T> Fact<T> {
    pub fn known(value: T, source: &'static str) -> Self {
        Self { value: Some(value), source }
    }

    pub fn or_unknown(value: Option<T>, source: &'static str, why: &'static str) -> Self {
        let source = if value.is_some() { source } else { why };
        Self { value, source }
    }

    pub fn unknown(why: &'static str) -> Self {
        Self { value: None, source: why }
    }
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Vulkan {
    pub api_version: String,
    pub extensions: Vec<String>,
    /// Not queried: the game checks device features itself.
    pub features: Option<Vec<String>>,
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Gpu {
    pub vendor: Fact<String>,
    pub vendor_id: Fact<u32>,
    pub device_id: Fact<u32>,
    pub name: Fact<String>,
    /// From the adapter's name (`turing` ... `blackwell`, `unknown`).
    pub architecture: Fact<String>,
    /// 16 hex digits; valid until the next restart of Windows.
    pub adapter_luid: Fact<String>,
    /// 32 hex digits of Vulkan's deviceUUID.
    pub device_uuid: Fact<String>,
    pub driver_version: Fact<String>,
    pub dedicated_bytes: Fact<u64>,
    pub local_budget: Fact<u64>,
    pub local_usage: Fact<u64>,
    pub local_available: Fact<u64>,
    pub shared_budget: Fact<u64>,
    /// NVIDIA-relevant abilities the Vulkan driver lists.
    pub supported_features: Fact<Vec<String>>,
    pub vulkan: Option<Vulkan>,
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Topology {
    pub efficiency_class: u8,
    pub cores: u32,
    pub threads: u32,
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Cpu {
    pub vendor: Fact<String>,
    pub model: Fact<String>,
    pub architecture: Fact<String>,
    pub physical_cores: Fact<u32>,
    pub logical_processors: Fact<u32>,
    pub topology: Vec<Topology>,
    pub instruction_sets: Fact<Vec<String>>,
    /// "low" (under 6 cores), "medium" (6 or 7) or "high"; a count, not a benchmark.
    pub performance_class: Fact<String>,
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct SystemMemory {
    pub installed: Fact<u64>,
    pub available: Fact<u64>,
    pub commit_limit: Fact<u64>,
    pub commit_available: Fact<u64>,
    /// No game is measured.
    pub process_working_set: Fact<u64>,
}

#[derive(Clone, Copy, Serialize, Debug, Default, PartialEq)]
pub struct Hdr {
    pub supported: bool,
    pub enabled: bool,
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Display {
    pub width: u32,
    pub height: u32,
    pub refresh_hz: Fact<u32>,
    pub hdr: Fact<Hdr>,
    pub vrr: Fact<bool>,
}

/// How the render adapter was found.
#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Selection {
    pub rule: &'static str,
    /// Vulkan's choice could not be matched to one Windows adapter.
    pub ambiguous: bool,
    /// Set only where there is more than one discrete card to choose from.
    pub pin_uuid: Option<String>,
}

#[derive(Clone, Serialize, Debug, PartialEq)]
pub struct HardwareProfile {
    pub schema_version: u32,
    /// The adapter the port renders with.
    pub gpu: Gpu,
    /// Every hardware adapter. Their memory is never summed.
    pub adapters: Vec<Gpu>,
    pub selection: Selection,
    pub cpu: Cpu,
    pub memory: SystemMemory,
    /// Null without a display (TV off, headless).
    pub display: Option<Display>,
    /// Filled for one release; see `providers`.
    pub providers: Option<Providers>,
}

impl Default for HardwareProfile {
    fn default() -> Self {
        Self {
            schema_version: SCHEMA,
            gpu: Gpu::default(),
            adapters: Vec::new(),
            selection: Selection::default(),
            cpu: Cpu::default(),
            memory: SystemMemory::default(),
            display: None,
            providers: None,
        }
    }
}

/// One `VkPhysicalDevice`, as far as the port's choice and the profile need it.
#[derive(Clone, Debug, Default)]
pub struct VulkanDevice {
    pub vendor_id: u32,
    pub device_id: u32,
    /// `VkPhysicalDeviceType`: 1 integrated, 2 discrete, 3 virtual, 4 processor.
    pub device_type: u32,
    pub api_version: u32,
    pub uuid: [u8; 16],
    pub luid: Option<[u8; 8]>,
    /// The largest device-local heap.
    pub local_heap: u64,
    pub extensions: Vec<String>,
}

pub fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn api_version(version: u32) -> String {
    format!("{}.{}.{}", (version >> 22) & 0x7f, (version >> 12) & 0x3ff, version & 0xfff)
}

/// The order of the port's `vk_instance.cpp`: Vulkan 1.3, discrete, not a processor, most local
/// memory; equal devices keep the driver's order.
fn port_choice(devices: &[VulkanDevice]) -> Option<&VulkanDevice> {
    let rank = |d: &VulkanDevice| (d.api_version >= PORT_API, d.device_type == 2, d.device_type != 4, d.local_heap);
    devices.iter().reduce(|best, next| if rank(next) > rank(best) { next } else { best })
}

const FEATURES: [(&str, &str); 4] = [
    ("VK_KHR_ray_query", "ray queries"),
    ("VK_KHR_acceleration_structure", "acceleration structures"),
    ("VK_NVX_binary_import", "NVIDIA NGX (DLSS)"),
    ("VK_NV_low_latency2", "Reflex"),
];

fn add_vulkan(gpu: &mut Gpu, device: &VulkanDevice) {
    gpu.device_uuid = Fact::known(hex(&device.uuid), "Vulkan");
    let found = FEATURES
        .iter()
        .filter(|(extension, _)| device.extensions.iter().any(|have| have == extension))
        .map(|(_, name)| (*name).to_owned())
        .collect();
    gpu.supported_features = Fact::known(found, "Vulkan extensions");
    gpu.vulkan = Some(Vulkan {
        api_version: api_version(device.api_version),
        extensions: device.extensions.clone(),
        features: None,
    });
}

/// Which of the Windows adapters (in DXGI's high-performance order) Vulkan's `device` is: by
/// LUID, then UUID; else by vendor and device id if exactly one has them. Never by name.
fn matched(adapters: &[Gpu], device: &VulkanDevice) -> Option<usize> {
    let luid = device.luid.map(|luid| hex(&luid));
    let by_luid = luid.and_then(|luid| adapters.iter().position(|gpu| gpu.adapter_luid.value.as_ref() == Some(&luid)));
    let by_uuid = || {
        let uuid = hex(&device.uuid);
        adapters.iter().position(|gpu| gpu.device_uuid.value.as_ref() == Some(&uuid))
    };
    by_luid.or_else(by_uuid).or_else(|| {
        let mut same = adapters.iter().enumerate().filter(|(_, gpu)| {
            gpu.vendor_id.value == Some(device.vendor_id) && gpu.device_id.value == Some(device.device_id)
        });
        match (same.next(), same.next()) {
            (Some((index, _)), None) => Some(index),
            _ => None,
        }
    })
}

/// The adapters Windows and Vulkan report, merged, and the one the port renders with.
pub fn select_adapter(mut adapters: Vec<Gpu>, devices: &[VulkanDevice]) -> (Gpu, Vec<Gpu>, Selection) {
    // One adapter can be listed more than once; a LUID names one.
    let mut seen = std::collections::BTreeSet::new();
    adapters.retain(|gpu| gpu.adapter_luid.value.clone().is_none_or(|luid| seen.insert(luid)));
    for device in devices {
        if let Some(index) = matched(&adapters, device)
            && adapters[index].vulkan.is_none()
        {
            add_vulkan(&mut adapters[index], device);
        }
    }
    // Windows can list one card twice under two LUIDs (seen beside a virtual display driver);
    // the entry Vulkan does not know is the copy.
    let card = |gpu: &Gpu| (gpu.vendor_id.value, gpu.device_id.value, gpu.dedicated_bytes.value);
    let known: Vec<_> = adapters.iter().filter(|gpu| gpu.vulkan.is_some()).map(card).collect();
    adapters.retain(|gpu| gpu.vulkan.is_some() || !known.contains(&card(gpu)));
    let mut selection = Selection { rule: "Windows' high-performance order (Vulkan not available)", ..Selection::default() };
    let mut chosen = 0;
    if let Some(best) = port_choice(devices) {
        match matched(&adapters, best) {
            Some(index) => {
                chosen = index;
                selection.rule = "the port's Vulkan order, matched to Windows";
                let cards: std::collections::BTreeSet<[u8; 16]> =
                    devices.iter().filter(|d| d.device_type == 2).map(|d| d.uuid).collect();
                selection.pin_uuid = (cards.len() > 1).then(|| hex(&best.uuid));
            }
            None => {
                selection.rule = "ambiguous: Vulkan's choice matches no single Windows adapter";
                selection.ambiguous = true;
            }
        }
    }
    let gpu = adapters.get(chosen).cloned().unwrap_or_default();
    (gpu, adapters, selection)
}

/// The processor's class from its core count.
pub fn performance_class(physical: Option<u32>) -> Fact<String> {
    let class = physical.map(|cores| match cores {
        0..6 => "low",
        6..8 => "medium",
        _ => "high",
    });
    Fact::or_unknown(class.map(str::to_owned), "core count, not a benchmark", "core count not known")
}

/// The PC as the presets and estimates see it. While a game started from here runs, the free
/// memory is taken as the installed: the game holds what its own settings are compared with.
pub fn machine(profile: &HardwareProfile, running: bool) -> Machine {
    let mib = |bytes: Option<u64>| bytes.map_or(0, |bytes| u32::try_from(bytes >> 20).unwrap_or(u32::MAX));
    let rounded = |mib: u32| mib / 512 * 512;
    let gpu = &profile.gpu;
    let display = profile.display.as_ref();
    let ram = mib(profile.memory.installed.value);
    Machine {
        gpu: gpu.name.value.clone().unwrap_or_default(),
        nvidia: gpu.vendor_id.value == Some(NVIDIA),
        arch: gpu.architecture.value.clone().unwrap_or_else(|| "unknown".into()),
        vram_mib: mib(gpu.dedicated_bytes.value),
        display_w: display.map_or(0, |d| d.width),
        display_h: display.map_or(0, |d| d.height),
        refresh_hz: display.and_then(|d| d.refresh_hz.value).unwrap_or(0),
        ram_mib: rounded(ram),
        ram_free_mib: rounded(if running { ram } else { mib(profile.memory.available.value) }),
        threads: profile.cpu.logical_processors.value.unwrap_or(0),
        physical_cores: profile.cpu.physical_cores.value,
        commit_free_mib: profile.memory.commit_available.value.map(|bytes| rounded(mib(Some(bytes)))),
        // Recorded as "32.0.16.2114 (NVIDIA 621.14)".
        driver: gpu.driver_version.value.as_deref().and_then(|text| {
            Some(text.split_once("(NVIDIA ")?.1.split_once(')')?.0.to_owned())
        }),
        nvidia_cards: profile
            .adapters
            .iter()
            .filter(|card| card.vendor_id.value == Some(NVIDIA))
            .map(|card| {
                let arch = card.architecture.value.clone().unwrap_or_else(|| "unknown".into());
                (card.name.value.clone().unwrap_or_default(), arch)
            })
            .collect(),
    }
}

/// One NVIDIA runtime for this release and card. The launcher only looks at files, so it never
/// claims `verified`, `capable`, `loaded` or `failed`.
#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Provider {
    /// "absent" or "installed".
    pub state: &'static str,
    pub reason: String,
    pub version: Option<String>,
    pub sha256: Option<String>,
    /// The file that was found.
    pub loaded_path: Option<String>,
}

#[derive(Clone, Serialize, Debug, Default, PartialEq)]
pub struct Providers {
    pub sr: Provider,
    pub dlaa: Provider,
    pub rr: Provider,
    pub nr: Provider,
    pub fg: Provider,
    pub mfg: Provider,
    pub reflex: Provider,
    pub frame_warp: Provider,
    pub alternatives: Vec<(&'static str, Provider)>,
}

/// The runtime files found for a release.
#[derive(Clone, Default, Debug)]
pub struct Libraries {
    pub sr: Option<String>,
    pub fg: Option<String>,
    pub nr: Option<String>,
    pub warp: Option<String>,
    pub fsr3: Option<String>,
    /// The community openNR library, where the launcher or the environment names its folder.
    pub nr_compat: Option<String>,
}

pub fn providers(libraries: &Libraries, machine: &Machine) -> Providers {
    use crate::support::Support;
    let support = gpu_support(machine);
    let found = |path: &Option<String>, file: &str, support: Support| {
        let card = match support {
            Support::Yes => "The game asks the driver at start.".to_owned(),
            Support::No(why) | Support::Unknown(why) => why.to_owned(),
        };
        match path {
            Some(path) => Provider { state: "installed", reason: card, loaded_path: Some(path.clone()), ..Provider::default() },
            None => Provider { state: "absent", reason: format!("{file} is not installed for this release."), ..Provider::default() },
        }
    };
    let none = |reason: &str| Provider { state: "absent", reason: reason.into(), ..Provider::default() };
    Providers {
        sr: found(&libraries.sr, "nvngx_dlss.dll", support.sr),
        dlaa: found(&libraries.sr, "nvngx_dlss.dll", support.sr),
        rr: none("The port does not use Ray Reconstruction."),
        nr: match &libraries.nr_compat {
            Some(path) if support.nr_compat == Support::Yes => Provider {
                state: "installed", loaded_path: Some(path.clone()),
                reason: "Community openNR (experimental); the game asks the driver at start.".into(),
                ..Provider::default()
            },
            _ => found(&libraries.nr, "nvngx_dlssnr.dll", support.nr),
        },
        fg: found(&libraries.fg, "nvngx_dlssg.dll", support.fg),
        mfg: found(&libraries.fg, "nvngx_dlssg.dll", support.mfg),
        reflex: match support.sr {
            Support::Yes => Provider { state: "installed", reason: "Part of the driver.".into(), ..Provider::default() },
            _ => none("Reflex needs a GeForce card with a current driver."),
        },
        frame_warp: found(&libraries.warp, "nvngx_latewarp.dll", support.sr),
        alternatives: vec![("fsr3", found(&libraries.fsr3, "order1886_fsr3.dll", Support::Yes))],
    }
}

/// The rows of the launcher's hardware list that the launcher's own do not show.
pub fn hardware_rows(profile: &HardwareProfile) -> Vec<(&'static str, String)> {
    let gb = |bytes: u64| format!("{:.1} GB", bytes as f64 / (1u64 << 30) as f64);
    let unknown = || "Not reported".to_owned();
    let mut rows = Vec::new();
    let gpu = &profile.gpu;
    let name = gpu.name.value.clone().unwrap_or_else(unknown);
    let memory = gpu.dedicated_bytes.value.map(|bytes| format!(", {}", gb(bytes))).unwrap_or_default();
    rows.push(("Game renders on", format!("{name}{memory}")));
    if profile.selection.ambiguous {
        rows.push(("Adapter choice", "Not certain: Vulkan and Windows list the adapters differently".into()));
    }
    let others: Vec<String> = profile
        .adapters
        .iter()
        .filter(|other| other.adapter_luid.value != gpu.adapter_luid.value)
        .filter_map(|other| other.name.value.clone())
        .collect();
    if !others.is_empty() {
        rows.push(("Also installed", others.join(", ")));
    }
    let cpu = &profile.cpu;
    let cores = match (cpu.physical_cores.value, cpu.logical_processors.value) {
        (Some(cores), Some(threads)) => format!(", {cores} cores, {threads} threads"),
        (None, Some(threads)) => format!(", {threads} threads"),
        _ => String::new(),
    };
    rows.push(("Processor", format!("{}{cores}", cpu.model.value.clone().unwrap_or_else(unknown))));
    let ram = &profile.memory;
    rows.push(("System memory", match (ram.installed.value, ram.available.value) {
        (Some(installed), Some(free)) => format!("{}, {} free", gb(installed), gb(free)),
        _ => unknown(),
    }));
    rows.push(("Display", match &profile.display {
        Some(display) => {
            let rate = display.refresh_hz.value.map(|hz| format!(" at {hz} Hz")).unwrap_or_default();
            let hdr = match display.hdr.value {
                Some(Hdr { enabled: true, .. }) => ", HDR on",
                Some(Hdr { supported: true, .. }) => ", HDR off",
                _ => "",
            };
            format!("{} x {}{rate}{hdr}", display.width, display.height)
        }
        None => "No display detected".into(),
    }));
    if let Some(providers) = &profile.providers {
        let installed: Vec<&str> = [("DLSS", &providers.sr), ("Frame Generation", &providers.fg),
            ("DLSS 5", &providers.nr), ("Frame Warp", &providers.frame_warp)]
            .into_iter()
            .filter(|(_, provider)| provider.state == "installed")
            .map(|(name, _)| name)
            .collect();
        let shown = if installed.is_empty() { "None".into() } else { installed.join(", ") };
        rows.push(("NVIDIA files", shown));
    }
    rows
}

#[cfg(test)]
mod tests {
    use super::*;

    fn gpu(vendor: u32, device: u32, luid: u8, gib: u64) -> Gpu {
        Gpu {
            vendor_id: Fact::known(vendor, "test"),
            device_id: Fact::known(device, "test"),
            name: Fact::known(format!("{vendor:x}:{device:x}"), "test"),
            adapter_luid: Fact::known(hex(&[luid; 8]), "test"),
            dedicated_bytes: Fact::known(gib << 30, "test"),
            ..Gpu::default()
        }
    }

    fn device(vendor: u32, id: u32, kind: u32, uuid: u8, luid: Option<u8>, gib: u64) -> VulkanDevice {
        VulkanDevice {
            vendor_id: vendor, device_id: id, device_type: kind, api_version: PORT_API, uuid: [uuid; 16],
            luid: luid.map(|byte| [byte; 8]), local_heap: gib << 30, extensions: vec!["VK_KHR_ray_query".into()],
        }
    }

    #[test]
    fn the_reference_pc_is_not_pinned() {
        // As this PC answered: the RTX 5080 listed twice by Windows under two LUIDs and an AMD
        // integrated adapter.
        let windows = vec![gpu(0x10de, 1, 1, 16), gpu(0x1002, 2, 2, 1), gpu(0x10de, 1, 3, 16)];
        let vulkan = [device(0x1002, 2, 1, 7, Some(2), 24), device(0x10de, 1, 2, 9, Some(1), 16)];
        let (chosen, all, selection) = select_adapter(windows, &vulkan);
        assert_eq!(chosen.vendor_id.value, Some(0x10de));
        assert_eq!(all.len(), 2);
        assert_eq!(selection.pin_uuid, None, "one discrete card: the port's own choice stands");
        assert!(!selection.ambiguous);
        assert_eq!(chosen.supported_features.value.unwrap(), ["ray queries"]);
    }

    #[test]
    fn two_cards_are_pinned_to_the_port_choice() {
        // Windows lists the smaller card first; the port takes the larger one.
        let windows = vec![gpu(0x10de, 1, 1, 8), gpu(0x10de, 2, 2, 24)];
        let vulkan = [device(0x10de, 1, 2, 3, Some(1), 8), device(0x10de, 2, 2, 4, Some(2), 24)];
        let (chosen, _, selection) = select_adapter(windows, &vulkan);
        assert_eq!(chosen.device_id.value, Some(2));
        assert_eq!(selection.pin_uuid, Some("04".repeat(16)));
    }

    #[test]
    fn matching_never_guesses() {
        // No LUID: the device id finds one adapter.
        let windows = vec![gpu(0x1002, 2, 1, 1), gpu(0x10de, 1, 2, 8)];
        let (chosen, _, selection) = select_adapter(windows, &[device(0x10de, 1, 2, 3, None, 8)]);
        assert_eq!((chosen.device_id.value, selection.ambiguous), (Some(1), false));
        // Two alike and no LUID: ambiguous, today's choice stays and nothing is pinned.
        let twins = vec![gpu(0x10de, 1, 1, 8), gpu(0x10de, 1, 2, 8)];
        let vulkan = [device(0x10de, 1, 2, 3, None, 8), device(0x10de, 1, 2, 4, None, 8)];
        let (chosen, _, selection) = select_adapter(twins, &vulkan);
        assert!(selection.ambiguous && selection.pin_uuid.is_none());
        assert_eq!(chosen.adapter_luid.value, Some(hex(&[1; 8])));
        // Without Vulkan the first Windows adapter is taken, as before.
        let (chosen, _, _) = select_adapter(vec![gpu(0x10de, 5, 1, 8)], &[]);
        assert_eq!(chosen.device_id.value, Some(5));
        assert_eq!(select_adapter(vec![], &[]).0, Gpu::default());
    }

    #[test]
    fn unknown_is_null_never_zero() {
        let found = serde_json::to_value(HardwareProfile::default()).unwrap();
        assert_eq!(found["schema_version"], 1);
        assert!(found["gpu"]["dedicated_bytes"]["value"].is_null());
        assert!(found["cpu"]["physical_cores"]["value"].is_null());
        assert!(found["display"].is_null() && found["providers"].is_null());
        let empty = machine(&HardwareProfile::default(), false);
        assert_eq!((empty.vram_mib, empty.ram_mib, empty.physical_cores), (0, 0, None));
    }

    #[test]
    fn dlss_int8_needs_every_nvidia_card_to_be_rtx_20_or_30() {
        use crate::{Support, support::INT8_EVERY_CARD};

        let card = |name: &str, arch: &str| Gpu {
            vendor_id: Fact::known(NVIDIA, "test"),
            name: Fact::known(name.into(), "test"),
            architecture: Fact::known(arch.into(), "test"),
            ..Gpu::default()
        };
        let render = card("NVIDIA GeForce RTX 3080", "ampere");
        // The support with a second card beside the render card, and with the test switch.
        let beside = |other: Gpu| {
            let profile = HardwareProfile {
                gpu: render.clone(),
                adapters: vec![render.clone(), other],
                ..HardwareProfile::default()
            };
            let support = gpu_support(&machine(&profile, false));
            (support.int8, support.forced(|_| true).int8)
        };
        let no = Support::No(INT8_EVERY_CARD);
        assert_eq!(beside(card("NVIDIA GeForce RTX 2070", "turing")), (Support::Yes, Support::Yes));
        assert_eq!(beside(card("NVIDIA GeForce RTX 4090", "ada")), (no, Support::Yes));
        assert_eq!(beside(card("NVIDIA GeForce RTX 6090", "unknown")), (no, Support::Yes));
        // The switch does not open it for a card without RTX.
        assert_eq!(beside(card("NVIDIA GeForce GTX 1080 Ti", "unknown")), (no, no));
        assert_eq!(beside(card("NVIDIA GeForce GTX 1660", "turing")), (no, no));
        // Another vendor's card is not asked.
        let amd = Gpu { vendor_id: Fact::known(0x1002, "test"), ..card("AMD Radeon RX 7900 XTX", "unknown") };
        assert_eq!(beside(amd), (Support::Yes, Support::Yes));
    }

    #[test]
    fn files_alone_never_claim_that_a_feature_runs() {
        let card = Machine { gpu: "NVIDIA GeForce RTX 4090".into(), nvidia: true, arch: "ada".into(), ..Machine::default() };
        let libraries = Libraries { sr: Some("s".into()), fg: Some("f".into()), nr: Some("n".into()), ..Libraries::default() };
        let found = providers(&libraries, &card);
        assert_eq!((found.sr.state, found.nr.state, found.frame_warp.state), ("installed", "installed", "absent"));
        assert!(found.nr.reason.starts_with("Needs GeForce RTX 50"));
        assert!(found.mfg.reason.contains("RTX 50"));
    }
}
