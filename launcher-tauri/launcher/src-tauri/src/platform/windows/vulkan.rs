//! The Vulkan devices of this PC, asked of the system's loader: the same list and properties the
//! port chooses its card from. Read only: an instance is made, asked and destroyed. Any failure
//! gives an empty list, and the Windows adapter order then stands.

use std::{env, ffi::{OsString, c_void}, ptr, sync::{Mutex, PoisonError}};

use order_settings::VulkanDevice;
use windows::Win32::System::LibraryLoader::{GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW};
use windows::core::{s, w};

type Handle = *mut c_void;
type Proc = Option<unsafe extern "system" fn()>;
type GetInstanceProcAddr = unsafe extern "system" fn(Handle, *const u8) -> Proc;
type CreateInstance = unsafe extern "system" fn(*const InstanceCreateInfo, *const c_void, *mut Handle) -> i32;
type DestroyInstance = unsafe extern "system" fn(Handle, *const c_void);
type Enumerate = unsafe extern "system" fn(Handle, *mut u32, *mut Handle) -> i32;
type GetProperties = unsafe extern "system" fn(Handle, *mut Properties2);
type GetMemory = unsafe extern "system" fn(Handle, *mut MemoryProperties);
type EnumerateExtensions = unsafe extern "system" fn(Handle, *const u8, *mut u32, *mut Extension) -> i32;

const SUCCESS: i32 = 0;
const APPLICATION_INFO: u32 = 0;
const INSTANCE_CREATE_INFO: u32 = 1;
const PROPERTIES_2: u32 = 1_000_059_001;
const ID_PROPERTIES: u32 = 1_000_071_004;
const API_1_1: u32 = (1 << 22) | (1 << 12);
const DEVICE_LOCAL: u32 = 1;

#[repr(C)]
struct ApplicationInfo {
    kind: u32,
    next: *const c_void,
    name: *const u8,
    version: u32,
    engine: *const u8,
    engine_version: u32,
    api_version: u32,
}

#[repr(C)]
struct InstanceCreateInfo {
    kind: u32,
    next: *const c_void,
    flags: u32,
    application: *const ApplicationInfo,
    layer_count: u32,
    layers: *const *const u8,
    extension_count: u32,
    extensions: *const *const u8,
}

/// `VkPhysicalDeviceProperties`: the first fields, then room for the rest (824 bytes in all).
#[repr(C)]
struct Properties {
    api_version: u32,
    driver_version: u32,
    vendor_id: u32,
    device_id: u32,
    device_type: u32,
    name: [u8; 256],
    rest: [u64; 80],
}

#[repr(C)]
struct Properties2 {
    kind: u32,
    next: *mut IdProperties,
    properties: Properties,
}

#[repr(C)]
struct IdProperties {
    kind: u32,
    next: *mut c_void,
    device_uuid: [u8; 16],
    driver_uuid: [u8; 16],
    luid: [u8; 8],
    node_mask: u32,
    luid_valid: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct MemoryHeap {
    size: u64,
    flags: u32,
}

#[repr(C)]
struct MemoryProperties {
    type_count: u32,
    types: [[u32; 2]; 32],
    heap_count: u32,
    heaps: [MemoryHeap; 16],
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Extension {
    name: [u8; 256],
    version: u32,
}

const _: () = assert!(size_of::<Properties>() >= 824);
const _: () = assert!(size_of::<MemoryProperties>() == 520);

pub(super) fn devices() -> Vec<VulkanDevice> {
    // SAFETY: the loader comes from System32 and stays loaded. Every function is asked from it by
    // its own name and called with the layouts of the Vulkan 1.1 headers; output buffers are sized
    // as the specification says and the instance is destroyed after the last use of its devices.
    without_implicit_layers(|| unsafe { query() }.unwrap_or_default())
}

/// The loader's own switch for which layers stay out.
const LAYERS_DISABLE: &str = "VK_LOADER_LAYERS_DISABLE";

/// Implicit layers (overlays, capture tools) would load other programs' code into the launcher for
/// a list of cards. They are switched off for the query alone: the variable is put back as it was,
/// so a game started later has the environment it always had.
fn without_implicit_layers<T>(query: impl FnOnce() -> T) -> T {
    static ONE_AT_A_TIME: Mutex<()> = Mutex::new(());
    struct Restore(Option<OsString>);
    impl Drop for Restore {
        fn drop(&mut self) {
            // SAFETY: on Windows the environment is read and written through the system, which
            // allows it while other threads run.
            match self.0.take() {
                Some(value) => unsafe { env::set_var(LAYERS_DISABLE, value) },
                None => unsafe { env::remove_var(LAYERS_DISABLE) },
            }
        }
    }
    let _one = ONE_AT_A_TIME.lock().unwrap_or_else(PoisonError::into_inner);
    let _restore = Restore(env::var_os(LAYERS_DISABLE));
    // SAFETY: as above.
    unsafe { env::set_var(LAYERS_DISABLE, "~implicit~") };
    query()
}

unsafe fn query() -> Option<Vec<VulkanDevice>> {
    // SAFETY: see `devices`.
    unsafe {
        let library = LoadLibraryExW(w!("vulkan-1.dll"), None, LOAD_LIBRARY_SEARCH_SYSTEM32).ok()?;
        let entry = GetProcAddress(library, s!("vkGetInstanceProcAddr"))?;
        let get: GetInstanceProcAddr = std::mem::transmute::<_, GetInstanceProcAddr>(entry);
        macro_rules! function {
            ($instance:expr, $name:literal, $kind:ty) => {
                std::mem::transmute::<Proc, Option<$kind>>(get($instance, concat!($name, "\0").as_ptr()))?
            };
        }
        let create = function!(ptr::null_mut(), "vkCreateInstance", CreateInstance);
        let application = ApplicationInfo {
            kind: APPLICATION_INFO, next: ptr::null(), name: ptr::null(), version: 0, engine: ptr::null(),
            engine_version: 0, api_version: API_1_1,
        };
        let info = InstanceCreateInfo {
            kind: INSTANCE_CREATE_INFO, next: ptr::null(), flags: 0, application: &application, layer_count: 0,
            layers: ptr::null(), extension_count: 0, extensions: ptr::null(),
        };
        let mut instance: Handle = ptr::null_mut();
        if create(&info, ptr::null(), &mut instance) != SUCCESS {
            return None;
        }
        let destroy = function!(instance, "vkDestroyInstance", DestroyInstance);
        let found = (|| {
            let enumerate = function!(instance, "vkEnumeratePhysicalDevices", Enumerate);
            let properties = function!(instance, "vkGetPhysicalDeviceProperties2", GetProperties);
            let memory = function!(instance, "vkGetPhysicalDeviceMemoryProperties", GetMemory);
            let extensions = function!(instance, "vkEnumerateDeviceExtensionProperties", EnumerateExtensions);
            let mut count = 0;
            if enumerate(instance, &mut count, ptr::null_mut()) != SUCCESS {
                return None;
            }
            let mut handles = vec![ptr::null_mut(); count as usize];
            if enumerate(instance, &mut count, handles.as_mut_ptr()) != SUCCESS {
                return None;
            }
            handles.truncate(count as usize);
            Some(handles.into_iter().map(|device| describe(device, properties, memory, extensions)).collect())
        })();
        destroy(instance, ptr::null());
        found
    }
}

unsafe fn describe(
    device: Handle,
    properties: GetProperties,
    memory: GetMemory,
    extensions: EnumerateExtensions,
) -> VulkanDevice {
    // SAFETY: see `devices`; all structures are plain data, so zero is a valid start.
    unsafe {
        let mut id: IdProperties = std::mem::zeroed();
        id.kind = ID_PROPERTIES;
        let mut found: Properties2 = std::mem::zeroed();
        found.kind = PROPERTIES_2;
        found.next = &mut id;
        properties(device, &mut found);
        let mut heaps: MemoryProperties = std::mem::zeroed();
        memory(device, &mut heaps);
        let mut count = 0;
        let mut list: Vec<Extension> = Vec::new();
        if extensions(device, ptr::null(), &mut count, ptr::null_mut()) == SUCCESS {
            list = vec![std::mem::zeroed(); count as usize];
            if extensions(device, ptr::null(), &mut count, list.as_mut_ptr()) != SUCCESS {
                count = 0;
            }
            list.truncate(count as usize);
        }
        let name = |bytes: &[u8]| {
            let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
            String::from_utf8_lossy(&bytes[..end]).into_owned()
        };
        let p = &found.properties;
        VulkanDevice {
            vendor_id: p.vendor_id,
            device_id: p.device_id,
            device_type: p.device_type,
            api_version: p.api_version,
            uuid: id.device_uuid,
            luid: (id.luid_valid != 0).then_some(id.luid),
            local_heap: heaps.heaps[..(heaps.heap_count as usize).min(16)]
                .iter()
                .filter(|heap| heap.flags & DEVICE_LOCAL != 0)
                .map(|heap| heap.size)
                .max()
                .unwrap_or(0),
            extensions: list.iter().map(|extension| name(&extension.name)).collect(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_layer_switch_holds_only_for_the_query() {
        let before = env::var_os(LAYERS_DISABLE);
        let inside = without_implicit_layers(|| env::var(LAYERS_DISABLE));
        assert_eq!(inside.as_deref(), Ok("~implicit~"));
        assert_eq!(env::var_os(LAYERS_DISABLE), before);
    }
}
