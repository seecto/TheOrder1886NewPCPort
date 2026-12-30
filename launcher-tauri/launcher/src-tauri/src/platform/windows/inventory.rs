//! Fills the hardware profile (`order_settings::HardwareProfile`) from Windows, DXGI and Vulkan.
//! What cannot be asked stays null with the reason.

use order_settings::{Cpu, Display, Fact, Gpu, HardwareProfile, Hdr, Topology, performance_class, select_adapter};
use windows::Win32::System::{
    ProcessStatus::{GetPerformanceInfo, PERFORMANCE_INFORMATION},
    SystemInformation::{
        GlobalMemoryStatusEx, GetLogicalProcessorInformationEx, MEMORYSTATUSEX, RelationProcessorCore,
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX,
    },
};

use super::hardware::{Adapter, adapters, driver_versions};

/// The adapters and the processor: what does not change while the launcher is open.
pub(crate) fn inventory() -> HardwareProfile {
    let windows = adapters().iter().map(gpu).collect();
    let mut found = HardwareProfile::default();
    (found.gpu, found.adapters, found.selection) = select_adapter(windows, &super::vulkan::devices());
    found.cpu = processor();
    found
}

/// The memory and the display as they are now.
pub(crate) fn refresh(profile: &mut HardwareProfile) {
    let mut memory = MEMORYSTATUSEX { dwLength: size_of::<MEMORYSTATUSEX>() as u32, ..Default::default() };
    // SAFETY: GlobalMemoryStatusEx fills the sized structure.
    if unsafe { GlobalMemoryStatusEx(&mut memory) }.is_ok() {
        profile.memory.installed = Fact::known(memory.ullTotalPhys, "GlobalMemoryStatusEx (visible to Windows)");
        profile.memory.available = Fact::known(memory.ullAvailPhys, "GlobalMemoryStatusEx");
    }
    let mut info = PERFORMANCE_INFORMATION::default();
    // SAFETY: the structure is passed with its own size.
    if unsafe { GetPerformanceInfo(&mut info, size_of::<PERFORMANCE_INFORMATION>() as u32) }.is_ok() {
        let bytes = |pages: usize| (pages as u64).saturating_mul(info.PageSize as u64);
        profile.memory.commit_limit = Fact::known(bytes(info.CommitLimit), "GetPerformanceInfo");
        profile.memory.commit_available =
            Fact::known(bytes(info.CommitLimit.saturating_sub(info.CommitTotal)), "GetPerformanceInfo");
    }
    profile.memory.process_working_set = Fact::unknown("no game is measured");
    profile.display = super::primary_display().map(|(width, height)| Display {
        width,
        height,
        refresh_hz: Fact::or_unknown(super::primary_refresh(), "display mode", "not told by Windows"),
        hdr: Fact::or_unknown(
            super::display::primary_hdr().map(|(supported, enabled)| Hdr { supported, enabled }),
            "DisplayConfig advanced color",
            "not told by Windows",
        ),
        vrr: Fact::unknown("not queried"),
    });
}

fn gpu(card: &Adapter) -> Gpu {
    let vendor = match card.vendor {
        0x10de => "NVIDIA",
        0x1002 => "AMD",
        0x8086 => "Intel",
        _ => "other",
    };
    let budget = |value: Option<u64>| Fact::or_unknown(value, "DXGI video memory info", "DXGI did not answer");
    let mut luid = card.luid.LowPart.to_le_bytes().to_vec();
    luid.extend(card.luid.HighPart.to_le_bytes());
    Gpu {
        vendor: Fact::known(vendor.into(), "PCI vendor id"),
        vendor_id: Fact::known(card.vendor, "DXGI"),
        device_id: Fact::known(card.device_id, "DXGI"),
        name: Fact::known(card.gpu.clone(), "DXGI"),
        architecture: Fact::known(crate::hardware::architecture(Some(&card.gpu)), "adapter name"),
        adapter_luid: Fact::known(order_settings::hex(&luid), "DXGI"),
        driver_version: Fact::or_unknown(driver_versions(card).1, "DXGI", "DXGI did not answer"),
        dedicated_bytes: Fact::known(card.vram as u64, "DXGI dedicated video memory"),
        local_budget: budget(card.budget.map(|(budget, _)| budget)),
        local_usage: budget(card.budget.map(|(_, usage)| usage)),
        local_available: budget(card.budget.map(|(budget, usage)| budget.saturating_sub(usage))),
        shared_budget: Fact::known(card.shared as u64, "DXGI shared system memory"),
        ..Gpu::default()
    }
}

/// One record per physical core: its efficiency class and hardware threads.
fn cores() -> Vec<(u8, u32)> {
    let mut length = 0u32;
    // SAFETY: the first call only asks for the length.
    let _ = unsafe { GetLogicalProcessorInformationEx(RelationProcessorCore, None, &mut length) };
    // u64 keeps the records aligned.
    let mut buffer = vec![0u64; (length as usize).div_ceil(8)];
    let start = buffer.as_mut_ptr().cast::<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>();
    // SAFETY: the buffer holds `length` bytes.
    if length == 0 || unsafe { GetLogicalProcessorInformationEx(RelationProcessorCore, Some(start), &mut length) }.is_err() {
        return Vec::new();
    }
    let mut found = Vec::new();
    let mut at = 0;
    while at + 8 <= length as usize {
        // SAFETY: Windows wrote whole records, each as long as its `Size`.
        let record = unsafe { &*start.byte_add(at) };
        if record.Size == 0 {
            break;
        }
        // SAFETY: a RelationProcessorCore record holds a processor relationship with one group.
        let core = unsafe { &record.Anonymous.Processor };
        found.push((core.EfficiencyClass, core.GroupMask[0].Mask.count_ones()));
        at += record.Size as usize;
    }
    found
}

/// The processor's vendor and brand strings.
#[cfg(target_arch = "x86_64")]
fn identity() -> (Option<String>, Option<String>) {
    use std::arch::x86_64::__cpuid;
    let text = |words: &[u32]| {
        let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
        let text = String::from_utf8_lossy(&bytes).trim_matches(['\0', ' ']).to_owned();
        (!text.is_empty()).then_some(text)
    };
    let zero = __cpuid(0);
    let vendor = text(&[zero.ebx, zero.edx, zero.ecx]);
    if __cpuid(0x8000_0000).eax < 0x8000_0004 {
        return (vendor, None);
    }
    let brand: Vec<u32> = (0x8000_0002..=0x8000_0004)
        .flat_map(|leaf| {
            let r = __cpuid(leaf);
            [r.eax, r.ebx, r.ecx, r.edx]
        })
        .collect();
    (vendor, text(&brand))
}

#[cfg(not(target_arch = "x86_64"))]
fn identity() -> (Option<String>, Option<String>) {
    (None, None)
}

fn instruction_sets() -> Vec<String> {
    #[cfg(target_arch = "x86_64")]
    {
        macro_rules! present {
            ($($feature:tt),+) => {
                [$(($feature, std::is_x86_feature_detected!($feature))),+]
            };
        }
        present!("sse4.2", "avx", "avx2", "fma", "f16c", "bmi2", "avx512f")
            .into_iter()
            .filter(|(_, found)| *found)
            .map(|(name, _)| name.to_owned())
            .collect()
    }
    #[cfg(not(target_arch = "x86_64"))]
    Vec::new()
}

fn processor() -> Cpu {
    let cores = cores();
    let physical = u32::try_from(cores.len()).ok().filter(|count| *count > 0);
    let logical = std::thread::available_parallelism().ok().and_then(|n| u32::try_from(n.get()).ok());
    let mut topology: Vec<Topology> = Vec::new();
    for (class, threads) in cores {
        match topology.iter_mut().find(|group| group.efficiency_class == class) {
            Some(group) => (group.cores, group.threads) = (group.cores + 1, group.threads + threads),
            None => topology.push(Topology { efficiency_class: class, cores: 1, threads }),
        }
    }
    let (vendor, model) = identity();
    Cpu {
        vendor: Fact::or_unknown(vendor, "CPUID", "not told by the processor"),
        model: Fact::or_unknown(model, "CPUID", "not told by the processor"),
        architecture: Fact::known(std::env::consts::ARCH.into(), "launcher build"),
        physical_cores: Fact::or_unknown(physical, "GetLogicalProcessorInformationEx", "Windows did not answer"),
        logical_processors: Fact::or_unknown(logical, "Windows", "Windows did not answer"),
        topology,
        instruction_sets: Fact::known(instruction_sets(), "CPUID"),
        performance_class: performance_class(physical),
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn this_processor_is_described() {
        let found = super::processor();
        let physical = found.physical_cores.value.expect("cores");
        assert!(physical > 0 && found.logical_processors.value.unwrap() >= 1);
        assert_eq!(found.topology.iter().map(|group| group.cores).sum::<u32>(), physical);
        assert!(found.model.value.is_some());
    }

    #[test]
    fn the_memory_is_read_and_unknown_stays_null() {
        let mut profile = order_settings::HardwareProfile::default();
        super::refresh(&mut profile);
        assert!(profile.memory.installed.value.unwrap() >= profile.memory.available.value.unwrap());
        assert!(profile.memory.commit_limit.value.is_some());
        assert!(profile.memory.process_working_set.value.is_none());
    }
}
#[cfg(test)]
mod this_pc {
    /// Asks Windows and the Vulkan loader about the PC it runs on; prints, changes nothing.
    #[test]
    #[ignore = "reads this PC's adapters; run by hand"]
    fn print_the_profile() {
        let mut found = super::inventory();
        super::refresh(&mut found);
        for gpu in &mut found.adapters {
            if let Some(vulkan) = &mut gpu.vulkan {
                vulkan.extensions.clear();
            }
        }
        found.gpu.vulkan = None;
        println!("{}", serde_json::to_string_pretty(&found).unwrap());
    }
}
