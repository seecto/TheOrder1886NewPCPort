//! System > Runtimes for The Order: pinned runtimes in the launcher's own `runtimes` folder, each
//! version in a folder of its own. A file gets there only with its pinned SHA-256 and, where its
//! publisher signs it, a valid signature of that publisher; what is unsigned needs the player's
//! confirmation. The game is told of a runtime only after the player chose to use it. Nothing
//! outside that folder is written: the releases' and the owner's own files are read and left
//! alone. Nothing from a package is run.

use std::{
    collections::HashMap,
    fs::{self, File, OpenOptions},
    io::Write,
    path::{Path, PathBuf},
    sync::Mutex,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

use anyhow::{Context, Result, bail, ensure};
use order_settings::{
    Active, Archive, Component, GpuSupport, INT8_MODES, Libraries, Managed, Manifest, PinnedFile, Provider,
    Providers, Support, declares, plain_path, plain_version, usable_folder,
};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use zip::ZipArchive;

use crate::runtimes::{InstallBatch, MAX_DOWNLOAD, member_limit, stage_pinned, transfer_problem};

const MAX_FILE: u64 = 512 << 20;
const RECEIPT: &str = "receipt.json";

/// The publisher of a validly signed file, or why there is none.
pub(crate) type Signer = fn(&Path) -> Result<String, String>;

/// Brings `url` into the file `part`, at most `limit` bytes, continuing what an interrupted
/// download left there.
pub(crate) type Transport<'a> = &'a dyn Fn(&str, &Path, u64) -> Result<()>;

/// What an install recorded about itself.
#[derive(Serialize, Deserialize, Clone)]
struct Receipt {
    id: String,
    version: String,
    /// The download's address, or "import".
    source: String,
    installed: u64,
    files: Vec<Recorded>,
}

#[derive(Serialize, Deserialize, Clone)]
struct Recorded {
    name: String,
    size: u64,
    modified: u64,
    sha256: String,
    /// `None` where the publisher signs nothing.
    signer: Option<String>,
}

pub(crate) struct Store<'a> {
    pub root: PathBuf,
    pub manifest: &'a Manifest,
    pub signer: Signer,
}

type Seen = Mutex<Option<HashMap<PathBuf, (u64, u64, String)>>>;

/// A file's answer, asked again only when its size or time changed.
fn remembered(seen: &Seen, path: &Path, ask: impl FnOnce() -> Result<String>) -> Result<String> {
    let (size, modified) = shape(path)?;
    if let Some((s, m, value)) = seen.lock().unwrap().get_or_insert_default().get(path)
        && (*s, *m) == (size, modified)
    {
        return Ok(value.clone());
    }
    let value = ask()?;
    seen.lock().unwrap().get_or_insert_default().insert(path.to_owned(), (size, modified, value.clone()));
    Ok(value)
}

fn shape(path: &Path) -> Result<(u64, u64)> {
    let data = fs::metadata(path).with_context(|| format!("{} is missing", name(path)))?;
    ensure!(data.is_file(), "{} is not a file", name(path));
    let modified = data.modified().ok().and_then(|time| time.duration_since(UNIX_EPOCH).ok());
    Ok((data.len(), modified.map_or(0, |time| time.as_nanos() as u64)))
}

fn name(path: &Path) -> String {
    path.file_name().map_or_else(|| path.display().to_string(), |name| name.to_string_lossy().into_owned())
}

fn hash(path: &Path) -> Result<String> {
    hash_within(path, MAX_FILE)
}

fn hash_within(path: &Path, limit: u64) -> Result<String> {
    let mut file = File::open(path).with_context(|| format!("Opening {}", name(path)))?;
    ensure!(file.metadata()?.len() <= limit, "{} is too large for a runtime", name(path));
    let mut hash = Sha256::new();
    std::io::copy(&mut file, &mut hash)?;
    Ok(format!("{:x}", hash.finalize()))
}

/// Bytes a download of the component fetches; 0 where the catalogue does not say.
pub(crate) fn download_size(component: &Component) -> u64 {
    match &component.archive {
        Some(archive) => archive.size.unwrap_or_default(),
        None => component.files.iter().filter_map(|file| file.size).sum(),
    }
}

/// The largest the component's archive may be: more than usual only where the catalogue pins it.
fn archive_limit(archive: &Archive) -> u64 {
    archive.size.unwrap_or(MAX_DOWNLOAD)
}

/// Symbolic links and junctions, which could send a write somewhere else.
fn linked(path: &Path) -> bool {
    fs::symlink_metadata(path).is_ok_and(|data| data.file_type().is_symlink())
}

fn stamp() -> u128 {
    SystemTime::now().duration_since(UNIX_EPOCH).map_or(0, |time| time.as_nanos())
}

/// The new content replaces the old in one step.
fn replace(path: &Path, content: &[u8]) -> Result<()> {
    let next = path.with_extension("new");
    let mut file = File::create(&next)?;
    file.write_all(content)?;
    file.sync_all()?;
    drop(file);
    fs::rename(&next, path).with_context(|| format!("Writing {}", name(path)))
}

impl<'a> Store<'a> {
    /// The launcher's own store, beside its settings file.
    pub(crate) fn app() -> Result<Store<'static>> {
        Ok(Store {
            root: std::env::current_exe()?.with_file_name("runtimes"),
            manifest: order_settings::manifest(),
            signer: signature::signer,
        })
    }

    fn component(&self, id: &str) -> Result<&'a Component> {
        self.manifest.components.iter().find(|c| c.id == id).context("Unknown runtime")
    }

    /// The folder of one version, refused where a link leads out of the store.
    fn folder(&self, component: &Component, version: &str) -> Result<PathBuf> {
        ensure!(plain_version(version), "Not a version: {version}");
        let folder = Managed::folder(&self.root, component, version);
        for part in folder.ancestors() {
            ensure!(!linked(part), "{} is a link; runtimes are only kept in real folders", part.display());
            if part == self.root {
                break;
            }
        }
        Ok(folder)
    }

    /// One change at a time. Also clears what an interrupted install left behind.
    fn lock(&self) -> Result<crate::instance::Held> {
        fs::create_dir_all(&self.root)
            .with_context(|| format!("Creating the runtimes folder {}", self.root.display()))?;
        ensure!(!linked(&self.root), "The runtimes folder is a link; use a real folder");
        let held = crate::instance::lock_install(&self.root)?;
        let staging = self.root.join("staging");
        ensure!(!linked(&staging), "The staging folder is a link");
        if staging.exists() {
            let _ = fs::remove_dir_all(staging);
        }
        Ok(held)
    }

    fn receipt(&self, component: &Component, version: &str) -> Result<(PathBuf, Receipt)> {
        let folder = self.folder(component, version)?;
        let receipt: Receipt = fs::read_to_string(folder.join(RECEIPT))
            .ok()
            .and_then(|text| serde_json::from_str(&text).ok())
            .with_context(|| format!("{} {version} is not installed", component.name))?;
        ensure!(receipt.id == component.id && receipt.version == version, "The receipt is of something else");
        for file in &component.files {
            let found = receipt.files.iter().find(|found| found.name == file.name);
            let found = found.with_context(|| format!("The receipt lacks {}", file.name))?;
            // The publisher is the catalogue's for every version, never the receipt's to say.
            ensure!(found.signer == file.signer, "The receipt names another publisher for {}", file.name);
            // Without a signature only the pin says what a file is.
            ensure!(
                version == component.version || !component.unsigned(),
                "{} {version} is no longer pinned and is not signed",
                component.name
            );
            // An edited receipt does not move the pin.
            ensure!(
                version != component.version || found.sha256 == file.sha256,
                "The receipt of {} does not match the pin",
                file.name
            );
        }
        Ok((folder, receipt))
    }

    /// Unchanged since its verified install: files of another size or time are hashed again.
    fn intact(&self, id: &str, version: &str) -> Result<()> {
        static HASHES: Seen = Mutex::new(None);
        let component = self.component(id)?;
        let (folder, receipt) = self.receipt(component, version)?;
        for file in &receipt.files {
            ensure!(plain_path(&file.name), "Not a file name: {}", file.name);
            let path = folder.join(&file.name);
            if shape(&path)? != (file.size, file.modified) {
                let found = remembered(&HASHES, &path, || hash(&path))?;
                ensure!(found == file.sha256, "{} changed since it was installed", file.name);
            }
        }
        Ok(())
    }

    /// Hash and signature of every file, read now.
    pub(crate) fn verify(&self, id: &str, version: &str) -> Result<()> {
        let component = self.component(id)?;
        let (folder, receipt) = self.receipt(component, version)?;
        for file in &receipt.files {
            ensure!(plain_path(&file.name), "Not a file name: {}", file.name);
            let pin = component.files.iter().find(|pin| pin.name == file.name);
            let pin = pin.with_context(|| format!("{} is not a file of {}", file.name, component.name))?;
            let path = folder.join(&file.name);
            ensure!(hash(&path)? == file.sha256, "SHA-256 mismatch for {}", file.name);
            self.signed(&path, pin.signer.as_deref())?;
        }
        Ok(())
    }

    fn signed(&self, path: &Path, publisher: Option<&str>) -> Result<()> {
        let Some(publisher) = publisher else { return Ok(()) };
        match (self.signer)(path) {
            Ok(found) if found == publisher => Ok(()),
            Ok(found) => bail!("{} is signed by {found}, not by {publisher}", name(path)),
            Err(why) => bail!("The signature of {} did not check: {why}", name(path)),
        }
    }

    /// Copies the sources into staging, checks the copies and moves the folder into place. The
    /// caller holds the lock.
    fn install(&self, component: &Component, sources: &[(&PinnedFile, PathBuf)], source: &str) -> Result<()> {
        let folder = self.folder(component, &component.version)?;
        let staging = self.root.join("staging");
        let next = staging.join(format!("{}-{}", std::process::id(), stamp()));
        fs::create_dir_all(&next)?;
        let mut files = Vec::new();
        for (pin, from) in sources {
            ensure!(plain_path(&pin.name), "Not a file name: {}", pin.name);
            let to = next.join(&pin.name);
            fs::create_dir_all(to.parent().context("No parent folder")?)?;
            fs::copy(from, &to).with_context(|| format!("Copying {}", pin.name))?;
            // A copy keeps the source's read-only mark, which would stop a later removal.
            let mut rights = fs::metadata(&to)?.permissions();
            if rights.readonly() {
                #[allow(clippy::permissions_set_readonly_false)]
                rights.set_readonly(false);
                fs::set_permissions(&to, rights)?;
            }
            ensure!(hash(&to)? == pin.sha256, "SHA-256 mismatch for {}", pin.name);
            self.signed(&to, pin.signer.as_deref())?;
            OpenOptions::new().write(true).open(&to)?.sync_all()?;
            let (size, modified) = shape(&to)?;
            files.push(Recorded {
                name: pin.name.clone(),
                size,
                modified,
                sha256: pin.sha256.clone(),
                signer: pin.signer.clone(),
            });
        }
        let receipt = Receipt {
            id: component.id.clone(),
            version: component.version.clone(),
            source: source.into(),
            installed: (stamp() / 1_000_000_000) as u64,
            files,
        };
        replace(&next.join(RECEIPT), &serde_json::to_vec_pretty(&receipt)?)?;
        fs::create_dir_all(folder.parent().context("No parent folder")?)?;
        // A repair: the damaged folder makes way, and comes back if the new one cannot move in.
        let old = staging.join(format!("old-{}", stamp()));
        let had = folder.exists();
        if had {
            fs::rename(&folder, &old).context("The installed files are in use; close the game first")?;
        }
        if let Err(error) = fs::rename(&next, &folder) {
            if had {
                let _ = fs::rename(&old, &folder);
            }
            return Err(error).context("Moving the verified files into place");
        }
        let _ = fs::remove_dir_all(staging);
        Ok(())
    }

    /// Unsigned files are installed and chosen only after the player said so.
    pub(crate) fn consent(&self, id: &str, given: bool) -> Result<()> {
        let component = self.component(id)?;
        ensure!(given || !component.unsigned(), "{} is not signed; confirm it first", component.name);
        Ok(())
    }

    /// The pinned version from the catalogue's addresses.
    pub(crate) fn download(&self, id: &str, transport: Transport) -> Result<()> {
        let component = self.component(id)?;
        ensure!(
            component.downloadable(),
            "{} has no official download here. Use Import with your own copy.",
            component.name
        );
        let _held = self.lock()?;
        let cache = self.root.join("cache");
        fs::create_dir_all(&cache)?;
        ensure!(!linked(&cache), "The download folder is a link");
        // What an earlier download already left in the cache needs no more space.
        let (need, have): (u64, u64) = match &component.archive {
            Some(archive) => (
                archive.size.unwrap_or_default(),
                fs::metadata(self.cached(&archive.sha256)).map_or(0, |data| data.len()),
            ),
            None => (component.files.iter().filter_map(|file| file.size).sum(), 0),
        };
        let space = (2 * need).saturating_sub(have) + (64 << 20);
        ensure!(free(&cache).is_none_or(|free| free > space), "Not enough free disk space");
        let fetch = |url: &str, sha256: &str, limit: u64, what: &str| -> Result<PathBuf> {
            let part = self.cached(sha256);
            if hash_within(&part, limit).ok().as_deref() != Some(sha256) {
                transport(url, &part, limit)?;
                if hash_within(&part, limit)? != sha256 {
                    let _ = fs::remove_file(&part);
                    bail!("SHA-256 mismatch for the downloaded {what}; it was deleted");
                }
            }
            Ok(part)
        };
        if let Some(archive) = &component.archive {
            let part = fetch(&archive.url, &archive.sha256, archive_limit(archive), &component.name)?;
            self.install_archive(component, &part, &archive.url)?;
            self.drop_archive(archive);
            return Ok(());
        }
        let mut sources = Vec::new();
        for pin in &component.files {
            let url = pin.url.as_deref().context("No address")?;
            sources.push((pin, fetch(url, &pin.sha256, MAX_FILE, &pin.name)?));
        }
        let source = component.files[0].url.clone().unwrap_or_default();
        self.install(component, &sources, &source)?;
        for (_, part) in sources {
            let _ = fs::remove_file(part);
        }
        Ok(())
    }

    /// What the page's Download does: the pinned version is fetched unless a good copy is already
    /// here, then put into use where `activate` says the release and the card take it.
    pub(crate) fn acquire(&self, id: &str, activate: bool, transport: Transport) -> Result<()> {
        let version = self.component(id)?.version.clone();
        if self.verify(id, &version).is_err() {
            self.download(id, transport)?;
        }
        if activate {
            self.select(id, Some(&version))?;
        }
        Ok(())
    }

    /// Where a download of the pinned content waits.
    fn cached(&self, sha256: &str) -> PathBuf {
        self.root.join("cache").join(format!("{sha256}.part"))
    }

    /// A downloaded archive goes once every component that takes it is installed. Until then it
    /// waits in `cache`, so that the next one is not downloaded again.
    fn drop_archive(&self, archive: &Archive) {
        let mut takers = self
            .manifest
            .components
            .iter()
            .filter(|c| c.archive.as_ref().is_some_and(|other| other.sha256 == archive.sha256));
        if takers.all(|c| self.receipt(c, &c.version).is_ok()) {
            let _ = fs::remove_file(self.cached(&archive.sha256));
        }
    }

    /// Takes the catalogued members out of an archive whose pin was just checked, each under the
    /// catalogue's own name, and installs them. The caller holds the lock.
    fn install_archive(&self, component: &Component, path: &Path, source: &str) -> Result<()> {
        let unpacked = self.root.join("staging").join(format!("unpacked-{}", stamp()));
        fs::create_dir_all(&unpacked)?;
        let done = (|| {
            let file = File::open(path).with_context(|| format!("Opening {}", name(path)))?;
            let mut archive = ZipArchive::new(file).context("Opening the runtime archive")?;
            let mut sources = Vec::new();
            for pin in &component.files {
                let member = pin.member.as_deref().unwrap_or(&pin.name);
                let entry = archive
                    .by_name(member)
                    .with_context(|| format!("Finding {member} in the runtime archive"))?;
                let staged = stage_pinned(entry, &unpacked, &pin.name, &pin.sha256, member_limit(&pin.name))?;
                sources.push((pin, staged.into_temp_path().keep()?));
            }
            self.install(component, &sources, source)
        })();
        let _ = fs::remove_dir_all(unpacked);
        done
    }

    /// The pinned version from the player's own files or its pinned archive, told apart by their
    /// hashes.
    pub(crate) fn import(&self, id: &str, files: &[PathBuf]) -> Result<()> {
        let component = self.component(id)?;
        let limit = component.archive.as_ref().map_or(MAX_FILE, |archive| archive_limit(archive).max(MAX_FILE));
        let given =
            files.iter().map(|file| Ok((hash_within(file, limit)?, file))).collect::<Result<Vec<_>>>()?;
        if let Some(archive) = &component.archive
            && let Some((_, file)) = given.iter().find(|(found, _)| *found == archive.sha256)
        {
            let _held = self.lock()?;
            self.install_archive(component, file, "import")?;
            self.drop_archive(archive);
            return Ok(());
        }
        let mut sources = Vec::new();
        for pin in &component.files {
            let found = given.iter().find(|(found, _)| *found == pin.sha256);
            let (_, file) = found.with_context(|| {
                format!(
                    "None of the chosen files is the pinned {} {} (SHA-256 {})",
                    pin.name, component.version, pin.sha256
                )
            })?;
            sources.push((pin, (*file).clone()));
        }
        let _held = self.lock()?;
        self.install(component, &sources, "import")?;
        if let Some(archive) = &component.archive {
            self.drop_archive(archive);
        }
        Ok(())
    }

    /// Use a version, or with `None` the release's own files again. Only here does a choice change.
    pub(crate) fn select(&self, id: &str, version: Option<&str>) -> Result<()> {
        let component = self.component(id)?;
        let _held = self.lock()?;
        if let Some(version) = version {
            ensure!(component.variable().is_some(), "{} is not used by this release yet", component.name);
            self.verify(id, version)?;
            ensure!(
                usable_folder(&self.folder(component, version)?),
                "The path of the runtimes folder is too long for the game; move the launcher to a shorter path"
            );
        }
        let mut active = Active::read(&self.root);
        let old = active.selected.get(id).cloned();
        if old.as_deref() == version {
            return Ok(());
        }
        match version {
            Some(version) => active.selected.insert(id.into(), version.into()),
            None => active.selected.remove(id),
        };
        active.previous.insert(id.into(), old);
        replace(&self.root.join(Active::FILE), &serde_json::to_vec_pretty(&active)?)
    }

    /// The DLSS INT8 mode later starts name.
    pub(crate) fn int8_mode(&self, mode: &str) -> Result<()> {
        ensure!(INT8_MODES.contains(&mode), "Not a DLSS INT8 mode: {mode}");
        let _held = self.lock()?;
        let mut active = Active::read(&self.root);
        active.int8_mode = Some(mode.into());
        replace(&self.root.join(Active::FILE), &serde_json::to_vec_pretty(&active)?)
    }

    /// Back to what was chosen before the last change.
    pub(crate) fn rollback(&self, id: &str) -> Result<()> {
        let before = Active::read(&self.root).previous.get(id).cloned().context("Nothing to return to")?;
        self.select(id, before.as_deref())
    }

    /// Never the version in use.
    pub(crate) fn remove(&self, id: &str, version: &str) -> Result<()> {
        let component = self.component(id)?;
        let _held = self.lock()?;
        let mut active = Active::read(&self.root);
        ensure!(active.selected.get(id).is_none_or(|used| used != version), "This version is in use; stop using it first");
        let folder = self.folder(component, version)?;
        ensure!(folder.join(RECEIPT).is_file(), "Not installed by this launcher");
        // The folder leaves in one step or not at all, so that a library the game has open cannot
        // leave half a version behind. What cannot be deleted now goes with the next change.
        let staging = self.root.join("staging");
        fs::create_dir_all(&staging)?;
        let old = staging.join(format!("removed-{}", stamp()));
        fs::rename(&folder, &old).context("Removing the version; close the game first")?;
        let _ = fs::remove_dir_all(old);
        // Whoever removes a version does not expect its download to stay behind.
        if let Some(archive) = &component.archive {
            let _ = fs::remove_file(self.cached(&archive.sha256));
        }
        if active.previous.get(id).is_some_and(|before| before.as_deref() == Some(version)) {
            active.previous.remove(id);
            replace(&self.root.join(Active::FILE), &serde_json::to_vec_pretty(&active)?)?;
        }
        Ok(())
    }

    /// The versions this launcher installed.
    fn installed(&self, component: &Component) -> Vec<String> {
        let folder = Managed::folder(&self.root, component, "x");
        let entries = folder.parent().and_then(|parent| fs::read_dir(parent).ok());
        let mut found: Vec<String> = entries
            .into_iter()
            .flatten()
            .flatten()
            .filter(|entry| entry.path().join(RECEIPT).is_file())
            .filter_map(|entry| entry.file_name().into_string().ok())
            .filter(|version| plain_version(version))
            .collect();
        found.sort();
        found
    }

    /// The folders a start of the release gets, and what to tell the player. A chosen version
    /// that is damaged is left out: the release then reads its own files and Play goes on.
    pub(crate) fn for_start(&self, python: &str) -> (Managed, Vec<String>) {
        let mut managed = Managed::read(&self.root).for_release(python);
        let mut notes = Vec::new();
        for (id, version) in Active::read(&self.root).selected {
            let Ok(component) = self.component(&id) else { continue };
            let slot = match id.as_str() {
                "dlss" => &mut managed.dlss,
                "neural-rendering" => &mut managed.neural,
                "frame-warp" => &mut managed.warp,
                "neural-rendering-opennr" => &mut managed.nr_compat,
                "dlss-int8" => &mut managed.int8,
                "mfg-unlocker" => &mut managed.mfg,
                // No release takes the others.
                _ => continue,
            };
            if let Err(error) = self.intact(&id, &version) {
                *slot = None;
                notes.push(format!(
                    "Runtimes: {} {version} is not used: {error:#}. Repair it on System > Runtimes.",
                    component.name
                ));
            } else if slot.is_none() {
                notes.push(format!(
                    "Runtimes: this release does not take a chosen {}; it reads its own files.",
                    component.name
                ));
            } else {
                notes.push(format!("Runtimes: using {} {version} from the launcher.", component.name));
            }
        }
        (managed, notes)
    }
}

/// Free bytes on the folder's drive; `None` where that is not known.
#[cfg(windows)]
fn free(folder: &Path) -> Option<u64> {
    use std::os::windows::ffi::OsStrExt;
    use windows::{Win32::Storage::FileSystem::GetDiskFreeSpaceExW, core::PCWSTR};
    let wide: Vec<u16> = folder.as_os_str().encode_wide().chain([0]).collect();
    let mut bytes = 0;
    // SAFETY: `wide` ends in a zero and outlives the call; `bytes` is a valid place to write.
    unsafe { GetDiskFreeSpaceExW(PCWSTR(wide.as_ptr()), Some(&mut bytes), None, None) }.ok()?;
    Some(bytes)
}

#[cfg(not(windows))]
fn free(_folder: &Path) -> Option<u64> {
    None
}

/// Whether the server continues the file where `have` bytes end (206) or sends it whole (200).
fn continues(status: u16, range: Option<&str>, have: u64) -> Result<bool> {
    match status {
        200 => Ok(false),
        206 => {
            let from = format!("bytes {have}-");
            ensure!(range.is_some_and(|range| range.starts_with(&from)), "The server resumed at another place");
            Ok(true)
        }
        code => bail!("HTTP error {code}."),
    }
}

/// How long a download may bring nothing, waiting for the answer or in the middle of the file.
const STALL: Duration = Duration::from_secs(60);

fn client(stall: Duration) -> reqwest::ClientBuilder {
    reqwest::Client::builder()
        .connect_timeout(Duration::from_secs(15))
        .read_timeout(stall)
        .user_agent("OrderLauncher")
}

/// The real transport: HTTPS, resuming a partial file, stopped by a stall or by the batch.
pub(crate) fn https(
    batch: &InstallBatch,
    url: &str,
    part: &Path,
    limit: u64,
    report: impl Fn(u64, Option<u64>),
) -> Result<()> {
    fetch(&client(STALL).https_only(true).build()?, batch, url, part, limit, report)
}

fn fetch(
    client: &reqwest::Client,
    batch: &InstallBatch,
    url: &str,
    part: &Path,
    limit: u64,
    report: impl Fn(u64, Option<u64>),
) -> Result<()> {
    let problem = |error: reqwest::Error| {
        anyhow::anyhow!("Could not download. {} Your files are unchanged.", transfer_problem(&error))
    };
    let transfer = async {
        let mut have = fs::metadata(part).map_or(0, |data| data.len());
        let mut response = loop {
            let mut request = client.get(url).timeout(batch.remaining()?);
            if have > 0 {
                request = request.header(reqwest::header::RANGE, format!("bytes={have}-"));
            }
            let response = request.send().await.map_err(problem)?;
            // What is left over is no beginning of this file.
            if response.status().as_u16() == 416 && have > 0 {
                fs::remove_file(part)?;
                have = 0;
                continue;
            }
            break response;
        };
        let range = response.headers().get(reqwest::header::CONTENT_RANGE).and_then(|value| value.to_str().ok());
        let resumed = continues(response.status().as_u16(), range, have)?;
        if !resumed {
            have = 0;
        }
        let total = response.content_length().map(|left| have + left);
        ensure!(total.is_none_or(|total| total <= limit), "The download is larger than a runtime");
        let mut file =
            OpenOptions::new().create(true).write(true).append(resumed).truncate(!resumed).open(part)?;
        let mut bytes = have;
        let mut last = Instant::now();
        report(bytes, total);
        while let Some(chunk) = response.chunk().await.map_err(problem)? {
            batch.remaining()?;
            bytes += chunk.len() as u64;
            ensure!(bytes <= limit, "The download is larger than a runtime");
            file.write_all(&chunk)?;
            if last.elapsed() >= Duration::from_millis(100) {
                report(bytes, total);
                last = Instant::now();
            }
        }
        report(bytes, total);
        file.sync_all()?;
        Ok(())
    };
    batch.run(transfer)
}

// What the page and the hardware list show.

/// The shown release, as far as the page needs it.
pub(crate) struct Release {
    pub id: String,
    /// Its `order1886.py`.
    pub python: String,
    pub card: Option<GpuSupport>,
    /// The files it reads without any choice made here.
    pub files: Libraries,
    /// The components whose library the package itself ships.
    pub included: Vec<&'static str>,
}

#[derive(Serialize)]
pub(crate) struct View {
    pub root: String,
    pub release: String,
    pub rows: Vec<Row>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub(crate) struct Row {
    id: String,
    name: String,
    /// The one line under it: what it is for, and whether this PC needs it.
    line: String,
    /// This PC cannot run it: greyed and never used; it can still be downloaded.
    unsupported: bool,
    downloadable: bool,
    /// Its library comes with the package.
    included: bool,
    /// Import also takes the pinned archive.
    archive: bool,
    /// Unsigned: the player confirms before it is installed or used.
    consent: bool,
    /// A release can be told of it; else it only waits in the launcher's folder.
    usable: bool,
    /// The DLSS INT8 mode, only while the package is in use.
    mode: Option<&'static str>,
    /// The pinned one.
    version: String,
    installed: Vec<Version>,
    selected: Option<String>,
    /// What Rollback returns to; "" is the release's own files.
    rollback: Option<String>,
    /// "recommended", "optional" or "unused".
    group: &'static str,
    /// Part of "Install all recommended for my hardware".
    recommended: bool,
    /// Bytes a download of the pinned version fetches.
    size: u64,
    /// What the player confirms before an unsigned one is downloaded, imported or used.
    warning: String,
    /// What using it takes away from this release, asked before the choice; else empty.
    displaces: String,
    release_info: Option<String>,
}

#[derive(Serialize)]
pub(crate) struct Version {
    version: String,
    bytes: u64,
    /// "Verified" or what is wrong.
    state: String,
}

/// Whether this PC needs the component, and whether it cannot run it at all.
fn verdict(component: &Component, release: &Release, usable: bool) -> (String, bool) {
    if let Some(need) = release.card.and_then(|card| component.needs(&card)) {
        let whole = need.starts_with("NVIDIA driver") || need.ends_with("every NVIDIA card");
        let part = if whole { "PC" } else { "GPU" };
        return (format!("Not supported on your {part}: needs {need}"), true);
    }
    // Only what a release does not bring along is needed: DLSS and NVIDIA's neural rendering.
    let takes = component.variable().is_some_and(|variable| release.python.contains(variable));
    let lacks = match component.id.as_str() {
        "dlss" => release.files.sr.is_none(),
        "neural-rendering" => release.files.nr.is_none(),
        _ => false,
    };
    let word = if !usable {
        "Optional: not used by the game yet"
    } else if takes && lacks && release.card.is_some_and(|card| {
        matches!(if component.id == "dlss" { card.sr } else { card.nr }, Support::Yes)
    }) {
        "Needed for your GPU"
    } else {
        "Optional"
    };
    (word.into(), false)
}

/// Whether the release takes the component at all. A community package no release names is as one
/// nothing takes.
fn usable(component: &Component, release: &Release) -> bool {
    component.variable().is_some_and(|variable| release.python.contains(variable) || !component.community())
}

/// Whether "install all" takes it: what this card can really use. NVIDIA's own signed libraries,
/// and a community package only where nothing else gives this card the feature.
fn recommended(component: &Component, release: &Release) -> bool {
    let Some(card) = release.card else { return false };
    if !usable(component, release) || component.needs(&card).is_some() || !component.downloadable() {
        return false;
    }
    match component.id.as_str() {
        // openNR stands in only where NVIDIA's neural rendering does not run.
        "neural-rendering-opennr" => card.nr_compat == Support::Yes && card.nr != Support::Yes,
        "mfg-unlocker" => card.unlocker == Support::Yes,
        _ => !component.unsigned() && !component.community(),
    }
}

/// Whether a download of the component also puts it into use.
pub(crate) fn activates(component: &Component, release: &Release) -> bool {
    usable(component, release) && release.card.is_none_or(|card| component.needs(&card).is_none())
}

fn file_hash(path: &Path) -> Result<String> {
    static HASHES: Seen = Mutex::new(None);
    remembered(&HASHES, path, || hash(path))
}

impl Store<'_> {
    pub(crate) fn view(&self, release: &Release) -> View {
        let active = Active::read(&self.root);
        let rows = self.manifest.components.iter().map(|component| {
            let installed: Vec<Version> = self
                .installed(component)
                .into_iter()
                .map(|version| {
                    let bytes = self.receipt(component, &version).map_or(0, |(_, r)| r.files.iter().map(|f| f.size).sum());
                    let state = match self.intact(&component.id, &version) {
                        Ok(()) => "Verified".to_owned(),
                        Err(error) => format!("Damaged: {error:#}"),
                    };
                    Version { version, bytes, state }
                })
                .collect();
            let selected = active.selected.get(&component.id).cloned();
            let takes = component.variable().is_some_and(|variable| release.python.contains(variable));
            let usable = usable(component, release);
            let (word, unsupported) = verdict(component, release, usable);
            let recommended = recommended(component, release);
            // See `Managed::keeping_warp`: only a release that takes two folders keeps Frame Warp.
            let displaces = component.id == "neural-rendering"
                && takes
                && !unsupported
                && release.files.warp.is_some()
                && declares(&release.python, "frame-warp")
                && !release.python.contains("ORDER1886_WARP_DIR");
            let displaces = if displaces {
                format!(
                    "With this version Frame Warp is off in {}: it reads Frame Warp's library from the same folder. Stop using brings Frame Warp back.",
                    release.id
                )
            } else {
                String::new()
            };
            let group = if selected.is_none() && !installed.is_empty() {
                "unused"
            } else if recommended || !unsupported && (component.id == "dlss" || word.starts_with("Needed")) {
                "recommended"
            } else {
                "optional"
            };
            Row {
                id: component.id.clone(),
                name: component.name.clone(),
                line: format!("{} {word}.", component.purpose),
                unsupported,
                downloadable: component.downloadable(),
                included: release.included.contains(&component.id.as_str()),
                archive: component.archive.is_some(),
                consent: component.unsigned(),
                usable,
                mode: (component.id == "dlss-int8" && usable && !unsupported && selected.is_some()).then(|| {
                    let chosen = active.int8_mode.as_deref();
                    INT8_MODES.into_iter().find(|mode| chosen == Some(*mode)).unwrap_or(INT8_MODES[0])
                }),
                version: component.version.clone(),
                installed,
                rollback: active.previous.get(&component.id).map(|before| before.clone().unwrap_or_default()),
                selected,
                group,
                recommended,
                size: download_size(component),
                warning: component.warning.clone().unwrap_or_default(),
                displaces,
                release_info: component.release_info.clone(),
            }
        });
        View { root: self.root.display().to_string(), release: release.id.clone(), rows: rows.collect() }
    }
}

/// Version and hash of the files the hardware profile found.
pub(crate) fn describe(providers: &mut Providers, manifest: &Manifest) {
    let pins = || manifest.components.iter().flat_map(|c| c.files.iter().map(move |f| (c, f)));
    let fill = |provider: &mut Provider| {
        let Some(path) = &provider.loaded_path else { return };
        let Ok(found) = file_hash(Path::new(path)) else { return };
        provider.version = pins().find(|(_, pin)| pin.sha256 == found).map(|(c, _)| c.version.clone());
        provider.sha256 = Some(found);
    };
    let Providers { sr, dlaa, nr, fg, mfg, frame_warp, .. } = providers;
    [sr, dlaa, nr, fg, mfg, frame_warp].into_iter().for_each(fill);
}

#[cfg(windows)]
mod signature {
    use std::{ffi::c_void, os::windows::ffi::OsStrExt, path::Path};

    use windows::{
        Win32::{
            Foundation::HWND,
            Security::{
                Cryptography::{CERT_NAME_SIMPLE_DISPLAY_TYPE, CertGetNameStringW},
                WinTrust::{
                    WINTRUST_ACTION_GENERIC_VERIFY_V2, WINTRUST_DATA, WINTRUST_DATA_0, WINTRUST_FILE_INFO,
                    WTD_CACHE_ONLY_URL_RETRIEVAL, WTD_CHOICE_FILE, WTD_REVOKE_NONE, WTD_STATEACTION_CLOSE,
                    WTD_STATEACTION_VERIFY, WTD_UI_NONE, WTHelperGetProvSignerFromChain,
                    WTHelperProvDataFromStateData, WinVerifyTrust,
                },
            },
        },
        core::PCWSTR,
    };

    /// The signer of a file whose embedded Authenticode signature is valid. Nothing is fetched
    /// from the network, and the file is read, never loaded.
    pub(super) fn signer(path: &Path) -> Result<String, String> {
        let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
        let mut file = WINTRUST_FILE_INFO {
            cbStruct: size_of::<WINTRUST_FILE_INFO>() as u32,
            pcwszFilePath: PCWSTR(wide.as_ptr()),
            ..Default::default()
        };
        let mut data = WINTRUST_DATA {
            cbStruct: size_of::<WINTRUST_DATA>() as u32,
            dwUIChoice: WTD_UI_NONE,
            fdwRevocationChecks: WTD_REVOKE_NONE,
            dwUnionChoice: WTD_CHOICE_FILE,
            Anonymous: WINTRUST_DATA_0 { pFile: &mut file },
            dwStateAction: WTD_STATEACTION_VERIFY,
            dwProvFlags: WTD_CACHE_ONLY_URL_RETRIEVAL,
            ..Default::default()
        };
        let mut action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        let state = (&raw mut data).cast::<c_void>();
        // SAFETY: `data`, `file` and `wide` live until the state is closed below; no window.
        let status = unsafe { WinVerifyTrust(HWND::default(), &mut action, state) };
        let found = if status == 0 {
            // SAFETY: the state of a successful check holds its signer chain until it is closed.
            // Each pointer is checked, and the certificate is read only before that.
            unsafe {
                let provider = WTHelperProvDataFromStateData(data.hWVTStateData);
                let signer = if provider.is_null() {
                    std::ptr::null_mut()
                } else {
                    WTHelperGetProvSignerFromChain(provider, 0, false, 0)
                };
                if signer.is_null() || (*signer).csCertChain == 0 || (*signer).pasCertChain.is_null() {
                    Err("no signer".to_owned())
                } else {
                    let certificate = (*(*signer).pasCertChain).pCert;
                    let mut text = [0u16; 256];
                    let length = CertGetNameStringW(
                        certificate, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, None, Some(&mut text),
                    ) as usize;
                    Ok(String::from_utf16_lossy(&text[..length.saturating_sub(1)]))
                }
            }
        } else {
            Err(format!("not validly signed (0x{:08x})", status as u32))
        };
        data.dwStateAction = WTD_STATEACTION_CLOSE;
        // SAFETY: closes the state the first call opened, with the same data.
        unsafe { WinVerifyTrust(HWND::default(), &mut action, (&raw mut data).cast::<c_void>()) };
        found
    }
}

#[cfg(not(windows))]
mod signature {
    pub(super) fn signer(_path: &std::path::Path) -> Result<String, String> {
        Err("signatures can only be checked on Windows".into())
    }
}

#[cfg(test)]
mod tests;
