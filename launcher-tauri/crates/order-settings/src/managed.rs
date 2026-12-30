//! The runtimes the launcher manages in its own `runtimes` folder: the pinned catalogue and the
//! installed version the player chose to use. With nothing chosen every release reads its own
//! files, as before. Installing, hashing and signature checks are the launcher's; this only reads.

use std::{
    collections::BTreeMap,
    ffi::OsString,
    fs,
    path::{Path, PathBuf},
    sync::OnceLock,
};

use serde::{Deserialize, Serialize};

use crate::{
    GpuSupport, Support, arguments,
    support::{INT8_EVERY_CARD, UNLOCKER_EVERY_CARD},
};

pub const MANIFEST: &str = include_str!("../runtime-manifest-v1.json");

#[derive(Deserialize, Serialize, Clone, Debug)]
pub struct Manifest {
    pub schema: u32,
    pub components: Vec<Component>,
}

#[derive(Deserialize, Serialize, Clone, Debug)]
pub struct Component {
    /// "dlss", "neural-rendering", "frame-warp", "neural-rendering-opennr", "dlss-int8",
    /// "mfg-unlocker", or one no release takes yet (`variable`).
    pub id: String,
    pub name: String,
    pub version: String,
    pub purpose: String,
    pub gpus: String,
    /// Below the `runtimes` folder; each version has its own folder in it.
    pub folder: String,
    pub publisher: String,
    pub provenance: String,
    pub licence: String,
    pub release_info: Option<String>,
    /// Where it comes from, in words.
    #[serde(default)]
    pub source: String,
    /// What the player is told before installing; else nothing.
    #[serde(default)]
    pub warning: Option<String>,
    /// The download that holds the files, where they are not downloaded one by one.
    #[serde(default)]
    pub archive: Option<Archive>,
    pub files: Vec<PinnedFile>,
}

impl Component {
    /// The variable a release takes this choice through; `None`: no release can use it yet.
    pub fn variable(&self) -> Option<&'static str> {
        match self.id.as_str() {
            "dlss" => Some("ORDER1886_DLSS_DIR"),
            "neural-rendering" => Some("ORDER1886_NR_DIR"),
            "frame-warp" => Some("ORDER1886_WARP_DIR"),
            "neural-rendering-opennr" => Some("ORDER1886_NR_COMPAT_DIR"),
            "dlss-int8" => Some("ORDER1886_DLSS_INT8_DIR"),
            "mfg-unlocker" => Some("ORDER1886_MFG_UNLOCKER_DIR"),
            _ => None,
        }
    }

    /// A community package: offered only to a release whose `order1886.py` names its variable.
    pub fn community(&self) -> bool {
        self.provenance == "community" && self.variable().is_some()
    }

    /// What this PC's card cannot give the component: what it would need, such as "RTX 50".
    /// `None` where it can run it, or where that is not known.
    pub fn needs(&self, card: &GpuSupport) -> Option<&'static str> {
        let (support, need) = match self.id.as_str() {
            "dlss" | "frame-warp" | "ray-reconstruction" | "streamline" => (card.sr, "RTX 20 or newer"),
            "neural-rendering" => (card.nr, "RTX 50"),
            "neural-rendering-opennr" => (card.nr_compat, "RTX 20-40"),
            "dlss-int8" => (card.int8, "RTX 20-30"),
            "mfg-unlocker" => (card.unlocker, "RTX 40"),
            _ => return None,
        };
        match support {
            Support::No(why) if why.contains("driver") => Some("NVIDIA driver 610.88 or newer"),
            Support::No(INT8_EVERY_CARD) => Some("RTX 20-30 on every NVIDIA card"),
            Support::No(UNLOCKER_EVERY_CARD) => Some("RTX 40 on every NVIDIA card"),
            Support::No(_) => Some(need),
            _ => None,
        }
    }

    /// Holds a library without a publisher's signature: only the pinned hash says what it is, and
    /// the player confirms it.
    pub fn unsigned(&self) -> bool {
        self.files.iter().any(|file| file.signer.is_none() && file.name.ends_with(".dll"))
    }

    pub fn downloadable(&self) -> bool {
        self.archive.is_some() || self.files.iter().all(|file| file.url.is_some())
    }

    /// The addresses a download asks for.
    pub fn links(&self) -> Vec<String> {
        match &self.archive {
            Some(archive) => vec![archive.url.clone()],
            None => self.files.iter().filter_map(|file| file.url.clone()).collect(),
        }
    }
}

#[derive(Deserialize, Serialize, Clone, Debug)]
pub struct Archive {
    pub url: String,
    pub sha256: String,
    /// The download's limit, and what the free-space check counts; the catalogue pins it.
    pub size: Option<u64>,
}

#[derive(Deserialize, Serialize, Clone, Debug)]
pub struct PinnedFile {
    pub name: String,
    pub size: Option<u64>,
    pub sha256: String,
    /// The Authenticode signer the file must have; `None` where its publisher signs nothing.
    pub signer: Option<String>,
    /// Its own download; `None` in an archive, or where only the player's own copy can be imported.
    pub url: Option<String>,
    /// Its path in the component's archive.
    #[serde(default)]
    pub member: Option<String>,
}

/// The catalogue built into the launcher. No other one is read.
pub fn manifest() -> &'static Manifest {
    static READ: OnceLock<Manifest> = OnceLock::new();
    READ.get_or_init(|| serde_json::from_str(MANIFEST).expect("runtime-manifest-v1.json"))
}

/// `runtimes\active.json`: the chosen version of each component, and what was chosen before the
/// last change of it (`None` is the release's own files).
#[derive(Deserialize, Serialize, Clone, Debug, Default, PartialEq)]
pub struct Active {
    #[serde(default)]
    pub selected: BTreeMap<String, String>,
    #[serde(default)]
    pub previous: BTreeMap<String, Option<String>>,
    /// The chosen DLSS INT8 mode, one of `INT8_MODES`.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub int8_mode: Option<String>,
}

impl Active {
    pub const FILE: &str = "active.json";

    /// A missing or unreadable file chooses nothing.
    pub fn read(root: &Path) -> Self {
        fs::read_to_string(root.join(Self::FILE))
            .ok()
            .and_then(|text| serde_json::from_str(&text).ok())
            .unwrap_or_default()
    }
}

/// The modes of the DLSS INT8 package the port takes (`ORDER1886_DLSS_INT8_MODE`); the first is
/// used until the player picks another.
pub const INT8_MODES: [&str; 4] = ["M-INT8", "L-INT8", "M-FP16", "L-FP16"];

/// A version names a folder: nothing that could leave it.
pub fn plain_version(version: &str) -> bool {
    !version.is_empty()
        && !version.starts_with('.')
        && version.chars().all(|c| c.is_ascii_alphanumeric() || ".-_".contains(c))
}

/// A file's place below its version folder: plain names, separated by "/".
pub fn plain_path(path: &str) -> bool {
    path.split('/').all(plain_version)
}

/// Whether the port can take this folder: a full path on a drive, short enough for its
/// `MAX_PATH` buffers, and writable into a launch script.
pub fn usable_folder(folder: &Path) -> bool {
    let text = folder.to_string_lossy();
    folder.is_absolute() && !text.starts_with(r"\\") && text.len() < 230 && !text.contains('"')
}

/// The folders of the chosen runtimes. Empty: the release's own, as before.
#[derive(Default, Clone, Debug, PartialEq)]
pub struct Managed {
    pub dlss: Option<PathBuf>,
    pub neural: Option<PathBuf>,
    pub warp: Option<PathBuf>,
    /// The community openNR library's folder.
    pub nr_compat: Option<PathBuf>,
    /// The community DLSS INT8 package's folder, and the mode chosen for it.
    pub int8: Option<PathBuf>,
    pub int8_mode: Option<&'static str>,
    /// The community MFG Unlocker's folder.
    pub mfg: Option<PathBuf>,
}

impl Managed {
    pub fn folder(root: &Path, component: &Component, version: &str) -> PathBuf {
        component.folder.split('/').fold(root.to_owned(), |path, part| path.join(part)).join(version)
    }

    /// The choices whose files are there. A choice that lost a file is not passed on.
    pub fn read(root: &Path) -> Self {
        let active = Active::read(root);
        let chosen = |id: &str| {
            let component = manifest().components.iter().find(|c| c.id == id)?;
            let version = active.selected.get(id).filter(|version| plain_version(version))?;
            let folder = Self::folder(root, component, version);
            (usable_folder(&folder) && component.files.iter().all(|file| folder.join(&file.name).is_file()))
                .then_some(folder)
        };
        let int8 = chosen("dlss-int8");
        let mode = active.int8_mode.as_deref();
        let mode = INT8_MODES.into_iter().find(|known| mode == Some(*known)).unwrap_or(INT8_MODES[0]);
        Self {
            dlss: chosen("dlss"), neural: chosen("neural-rendering"), warp: chosen("frame-warp"),
            nr_compat: chosen("neural-rendering-opennr"), int8_mode: int8.is_some().then_some(mode), int8,
            mfg: chosen("mfg-unlocker"),
        }
    }

    /// As `read`, for the launcher's settings file: the `runtimes` folder is beside it.
    pub fn beside(store: &Path) -> Self {
        Self::read(&crate::layout::runtimes_for(store))
    }

    /// Only what this release's `order1886.py` passes on; older releases are never told.
    pub fn for_release(self, python: &str) -> Self {
        let takes = |name: &str| python.contains(name);
        let int8 = self.int8.filter(|_| takes("ORDER1886_DLSS_INT8_DIR"));
        Self {
            dlss: self.dlss.filter(|_| takes("ORDER1886_DLSS_DIR")),
            neural: self.neural.filter(|_| takes("ORDER1886_NR_DIR")),
            warp: self.warp.filter(|_| takes("ORDER1886_WARP_DIR")),
            nr_compat: self.nr_compat.filter(|_| takes("ORDER1886_NR_COMPAT_DIR")),
            int8_mode: self.int8_mode.filter(|_| int8.is_some()),
            int8,
            mfg: self.mfg.filter(|_| takes("ORDER1886_MFG_UNLOCKER_DIR")),
        }
    }

    /// Leaves out the community packages this card cannot run, and says why. An unknown card
    /// (`None`) holds nothing back: the port asks the driver.
    pub fn for_card(mut self, card: Option<&GpuSupport>) -> (Self, Vec<String>) {
        let mut notes = Vec::new();
        let Some(card) = card else { return (self, notes) };
        if let Support::No(why) = card.nr_compat
            && self.nr_compat.take().is_some()
        {
            notes.push(format!("Runtimes: openNR is not used on this PC. {why}"));
        }
        if let Support::No(why) = card.int8
            && self.int8.take().is_some()
        {
            self.int8_mode = None;
            notes.push(format!("Runtimes: DLSS INT8 is not used on this PC. {why}"));
        }
        if let Support::No(why) = card.unlocker
            && self.mfg.take().is_some()
        {
            notes.push(format!("Runtimes: MFG Unlocker is not used on this PC. {why}"));
        }
        (self, notes)
    }

    /// The MFG Unlocker is only for DLSS 3x and 4x: a start whose game line asks for neither is not
    /// told of it (port: `mfg_environment`). `script` is the one that runs.
    pub fn for_script(self, script: &str) -> Self {
        self.for_arguments(script.lines().find(|line| line.contains("order1886.py\"")).unwrap_or_default())
    }

    pub fn for_arguments(mut self, line: &str) -> Self {
        let asked = arguments(line);
        if !matches!(asked.get("frame-generation"), Some(&"2" | &"3")) || asked.get("fg-provider") == Some(&"fsr") {
            self.mfg = None;
        }
        self
    }

    /// The managed neural rendering folder holds only its own library, and a release looks for
    /// Frame Warp's in the same place. One that takes `ORDER1886_WARP_DIR` is told the folder its
    /// script named before, unless Frame Warp has a choice of its own. Call after `for_release`.
    pub fn keeping_warp(mut self, script: &str, python: &str) -> Self {
        if self.neural.is_some() && self.warp.is_none() && python.contains("ORDER1886_WARP_DIR") {
            self.warp = crate::rules::neural_folder(script, &Self::default())
                .map(PathBuf::from)
                .filter(|folder| usable_folder(folder) && folder.join("nvngx_latewarp.dll").is_file());
        }
        self
    }

    /// The variables a start adds for the choices; nothing chosen, nothing added.
    pub fn environment(&self) -> Vec<(&'static str, OsString)> {
        let mut found: Vec<(&'static str, OsString)> = [
            ("ORDER1886_DLSS_DIR", &self.dlss),
            ("ORDER1886_NR_DIR", &self.neural),
            ("ORDER1886_WARP_DIR", &self.warp),
            ("ORDER1886_NR_COMPAT_DIR", &self.nr_compat),
            ("ORDER1886_DLSS_INT8_DIR", &self.int8),
            ("ORDER1886_MFG_UNLOCKER_DIR", &self.mfg),
        ]
        .into_iter()
        .filter_map(|(name, folder)| Some((name, folder.as_ref()?.into())))
        .collect();
        if self.int8.is_some()
            && let Some(mode) = self.int8_mode
        {
            found.push(("ORDER1886_DLSS_INT8_MODE", mode.into()));
        }
        found
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn scratch(name: &str) -> PathBuf {
        let folder = std::env::temp_dir().join(format!("order-managed-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&folder);
        fs::create_dir_all(&folder).unwrap();
        folder
    }

    #[test]
    fn the_catalogue_is_complete_and_pinned() {
        let found = manifest();
        assert_eq!(found.schema, 1);
        let ids: Vec<&str> = found.components.iter().map(|c| c.id.as_str()).collect();
        assert_eq!(
            ids,
            [
                "dlss", "neural-rendering", "frame-warp", "ray-reconstruction", "neural-rendering-opennr",
                "dlss-int8", "mfg-unlocker", "streamline", "xess", "sdl3"
            ]
        );
        let pinned = |hash: &str| hash.len() == 64 && hash.chars().all(|c| matches!(c, '0'..='9' | 'a'..='f'));
        for component in &found.components {
            // Frame Warp's library ships in the package; its download waits for a link.
            let pending = component.id == "frame-warp";
            assert!(plain_version(&component.version), "{}", component.id);
            assert!(pending || component.downloadable(), "{}", component.id);
            assert!(component.folder.split('/').all(plain_version) && !component.source.is_empty());
            if let Some(archive) = &component.archive {
                assert!(pinned(&archive.sha256) && archive.url.starts_with("https://"), "{}", component.id);
                assert!(archive.size.is_some_and(|size| size > 0), "{}: no size", component.id);
            } else {
                // The free-space check counts them.
                assert!(component.files.iter().all(|file| file.size.is_some()), "{}: no size", component.id);
            }
            for file in &component.files {
                assert!(plain_path(&file.name) && pinned(&file.sha256), "{}", file.name);
                assert_eq!(component.archive.is_some(), file.member.is_some(), "{}", file.name);
                assert!(pending || component.archive.is_some() == file.url.is_none(), "{}", file.name);
                assert!(file.url.as_deref().is_none_or(|url| url.starts_with("https://")));
            }
            // What nobody signed is said beside it.
            assert!(!component.unsigned() || component.warning.is_some(), "{}", component.id);
        }
        let unsigned: Vec<&str> =
            found.components.iter().filter(|c| c.unsigned()).map(|c| c.id.as_str()).collect();
        assert_eq!(unsigned, ["neural-rendering-opennr", "dlss-int8", "mfg-unlocker", "sdl3"]);
        // Only these the port takes can reach a start.
        let usable: Vec<&str> =
            found.components.iter().filter(|c| c.variable().is_some()).map(|c| c.id.as_str()).collect();
        assert_eq!(usable, [
            "dlss", "neural-rendering", "frame-warp", "neural-rendering-opennr", "dlss-int8", "mfg-unlocker"
        ]);
        let community: Vec<&str> =
            found.components.iter().filter(|c| c.community()).map(|c| c.id.as_str()).collect();
        assert_eq!(community, ["neural-rendering-opennr", "dlss-int8", "mfg-unlocker"]);
        assert!(!plain_path("../x") && !plain_path("a//b") && !plain_path("/a") && !plain_path("c:/a"));
    }

    #[test]
    fn nothing_chosen_adds_nothing() {
        let root = scratch("none");
        let found = Managed::read(&root);
        assert_eq!(found, Managed::default());
        assert!(found.environment().is_empty());
        // Installed but not chosen is not used either.
        let component = &manifest().components[0];
        let folder = Managed::folder(&root, component, &component.version);
        fs::create_dir_all(&folder).unwrap();
        for file in &component.files {
            fs::write(folder.join(&file.name), "x").unwrap();
        }
        assert_eq!(Managed::read(&root), Managed::default());
        fs::write(root.join(Active::FILE), "not json").unwrap();
        assert_eq!(Managed::read(&root), Managed::default());
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn a_choice_is_passed_only_whole_and_to_a_release_that_takes_it() {
        let root = scratch("chosen");
        let component = &manifest().components[0];
        let folder = Managed::folder(&root, component, "310.9.16");
        fs::create_dir_all(&folder).unwrap();
        fs::write(folder.join("nvngx_dlss.dll"), "x").unwrap();
        fs::write(root.join(Active::FILE), r#"{"selected":{"dlss":"310.9.16","frame-warp":"../x"}}"#).unwrap();
        assert_eq!(Managed::read(&root).dlss, None, "DLSS-G is missing from the folder");
        fs::write(folder.join("nvngx_dlssg.dll"), "x").unwrap();
        let found = Managed::read(&root);
        assert_eq!((found.dlss.as_ref(), found.warp.as_ref()), (Some(&folder), None));
        assert_eq!(found.clone().for_release("an older order1886.py"), Managed::default());
        let taken = found.for_release("('ORDER1886_DLSS_DIR', 'ORDER1886_GPU_UUID')");
        assert_eq!(taken.environment(), [("ORDER1886_DLSS_DIR", OsString::from(&folder))]);
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn a_managed_neural_folder_does_not_take_frame_warp_with_it() {
        use crate::{Install, Map, check};

        let root = scratch("warp");
        let (own, chosen, release) = (root.join("own"), root.join("chosen"), root.join("release"));
        for folder in [&own, &chosen, &release.join("out")] {
            fs::create_dir_all(folder).unwrap();
        }
        fs::write(own.join("nvngx_latewarp.dll"), "x").unwrap();
        fs::write(chosen.join("nvngx_dlssnr.dll"), "x").unwrap();
        fs::write(release.join("out/nvngx_dlss.dll"), "x").unwrap();
        fs::write(release.join("out/order1886_dlss.dll"), "x").unwrap();
        let script = format!("set \"ORDER1886_NR_DIR={}\"\r\nx --temporal dlss\r\n", own.display());
        let managed = Managed { neural: Some(chosen), ..Managed::default() };
        let frame_warp = |python: &str, managed: &Managed| {
            fs::write(release.join("order1886.py"), python).unwrap();
            let install = Install::read_managed(&release, &script, managed);
            let note = check(&script, &Map::new(), &install).rules.get("frame_warp").map(|rule| rule.note.clone());
            (install.warp, install.warp_displaced, note.unwrap_or_default())
        };

        let older = "'--frame-warp' ORDER1886_NR_DIR";
        let kept = managed.clone().keeping_warp(&script, older);
        assert_eq!(kept, managed);
        let (warp, displaced, note) = frame_warp(older, &kept);
        assert!(!warp && displaced && note.contains("Stop using"), "{note}");

        let newer = "'--frame-warp' ORDER1886_NR_DIR ORDER1886_WARP_DIR";
        let kept = managed.clone().keeping_warp(&script, newer);
        assert_eq!(kept.warp.as_deref(), Some(own.as_path()));
        assert!(kept.environment().contains(&("ORDER1886_WARP_DIR", own.clone().into())));
        let (warp, displaced, _) = frame_warp(newer, &kept);
        assert!(warp && !displaced);

        // A chosen Frame Warp stays, and without a managed neural folder nothing is added.
        let both = Managed { warp: Some(root.clone()), ..managed };
        assert_eq!(both.clone().keeping_warp(&script, newer), both);
        assert_eq!(Managed::default().keeping_warp(&script, newer), Managed::default());
        fs::remove_dir_all(root).unwrap();
    }
}
