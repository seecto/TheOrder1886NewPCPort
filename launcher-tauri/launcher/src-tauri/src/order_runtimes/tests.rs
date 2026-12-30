//! Only small local fixture files; nothing is downloaded and no file is executed.

use std::cell::Cell;

use order_settings::Component;

use super::*;

mod hardware;

const PYTHON: &str = "ORDER1886_DLSS_DIR ORDER1886_NR_DIR ORDER1886_WARP_DIR";

/// Signed by NVIDIA unless the content says otherwise.
fn signer(path: &Path) -> Result<String, String> {
    match fs::read_to_string(path) {
        Ok(text) if text.starts_with("unsigned") => Err("not validly signed".into()),
        Ok(text) if text.starts_with("other") => Ok("Someone Else".into()),
        Ok(_) => Ok("NVIDIA Corporation".into()),
        Err(error) => Err(error.to_string()),
    }
}

fn pin(name: &str, content: &str) -> PinnedFile {
    PinnedFile {
        name: name.into(),
        size: Some(content.len() as u64),
        sha256: format!("{:x}", Sha256::digest(content)),
        signer: Some("NVIDIA Corporation".into()),
        url: Some(format!("https://example.invalid/{name}")),
        member: None,
    }
}

fn manifest(version: &str, sr: &str, fg: &str) -> Manifest {
    Manifest {
        schema: 1,
        components: vec![Component {
            id: "dlss".into(),
            name: "DLSS".into(),
            version: version.into(),
            purpose: String::new(),
            gpus: String::new(),
            folder: "nvidia/dlss".into(),
            publisher: "NVIDIA".into(),
            provenance: "official".into(),
            licence: String::new(),
            release_info: None,
            source: "fixture".into(),
            warning: None,
            archive: None,
            files: vec![pin("nvngx_dlss.dll", sr), pin("nvngx_dlssg.dll", fg)],
        }],
    }
}

/// A launcher folder with its store, and the owner's own libraries beside it.
struct Fixture {
    _temp: tempfile::TempDir,
    root: PathBuf,
    owner: PathBuf,
}

impl Fixture {
    fn new() -> Self {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path().join("launcher").join("runtimes");
        let owner = temp.path().join("owner");
        fs::create_dir_all(&owner).unwrap();
        for (file, content) in [("nvngx_dlss.dll", "sr one"), ("nvngx_dlssg.dll", "fg one")] {
            fs::write(owner.join(file), content).unwrap();
        }
        Self { _temp: temp, root, owner }
    }

    fn store<'a>(&self, manifest: &'a Manifest) -> Store<'a> {
        Store { root: self.root.clone(), manifest, signer }
    }

    fn files(&self) -> [PathBuf; 2] {
        [self.owner.join("nvngx_dlss.dll"), self.owner.join("nvngx_dlssg.dll")]
    }

    fn version(&self, version: &str) -> PathBuf {
        self.root.join("nvidia").join("dlss").join(version)
    }

    fn staging_is_empty(&self) -> bool {
        fs::read_dir(self.root.join("staging")).map_or(true, |mut entries| entries.next().is_none())
    }
}

#[test]
fn an_install_is_not_a_choice_and_leaves_the_sources_alone() {
    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    store.import("dlss", &fixture.files()).unwrap();
    assert_eq!(fs::read(fixture.version("1.0").join("nvngx_dlssg.dll")).unwrap(), b"fg one");
    assert!(fixture.version("1.0").join("receipt.json").is_file() && fixture.staging_is_empty());
    store.verify("dlss", "1.0").unwrap();
    assert!(Active::read(&fixture.root).selected.is_empty());
    let (managed, notes) = store.for_start(PYTHON);
    assert_eq!(managed, Managed::default());
    assert!(managed.environment().is_empty() && notes.is_empty());
    assert_eq!(fs::read(&fixture.files()[0]).unwrap(), b"sr one");
    assert_eq!(fs::read_dir(&fixture.owner).unwrap().count(), 2);
}

#[test]
fn a_wrong_hash_or_signature_installs_nothing() {
    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    // One right file and one that is not the pinned one.
    fs::write(fixture.owner.join("nvngx_dlssg.dll"), "fg two").unwrap();
    let error = store.import("dlss", &fixture.files()).unwrap_err().to_string();
    assert!(error.contains("nvngx_dlssg.dll"), "{error}");
    assert!(!fixture.version("1.0").exists());
    for bad in ["unsigned", "other publisher"] {
        let manifest = self::manifest("1.0", "sr one", bad);
        fs::write(fixture.owner.join("nvngx_dlssg.dll"), bad).unwrap();
        let error = fixture.store(&manifest).import("dlss", &fixture.files()).unwrap_err().to_string();
        assert!(error.contains("sign"), "{error}");
        assert!(!fixture.version("1.0").exists());
    }
}

#[test]
fn a_choice_reaches_the_start_only_after_use_and_rollback_takes_it_back() {
    let fixture = Fixture::new();
    let first = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&first);
    assert!(store.rollback("dlss").is_err());
    assert!(store.select("dlss", Some("1.0")).is_err(), "nothing is installed");
    store.import("dlss", &fixture.files()).unwrap();
    store.select("dlss", Some("1.0")).unwrap();
    let (managed, notes) = store.for_start(PYTHON);
    assert_eq!(managed.environment(), [("ORDER1886_DLSS_DIR", fixture.version("1.0").into())]);
    assert!(notes[0].contains("using DLSS 1.0"), "{notes:?}");
    // An older release is told nothing.
    let (managed, notes) = store.for_start("");
    assert!(managed.environment().is_empty() && notes[0].contains("does not take"), "{notes:?}");
    assert!(store.remove("dlss", "1.0").is_err(), "in use");

    // A newer pin installs beside the old version and changes nothing until it is used.
    let second = manifest("2.0", "sr two", "fg two");
    let store = fixture.store(&second);
    fs::write(&fixture.files()[0], "sr two").unwrap();
    fs::write(&fixture.files()[1], "fg two").unwrap();
    store.import("dlss", &fixture.files()).unwrap();
    assert!(fixture.version("1.0").is_dir() && fixture.version("2.0").is_dir());
    assert_eq!(Active::read(&fixture.root).selected["dlss"], "1.0");
    store.select("dlss", Some("2.0")).unwrap();
    store.rollback("dlss").unwrap();
    assert_eq!(Active::read(&fixture.root).selected["dlss"], "1.0");
    store.select("dlss", None).unwrap();
    assert!(store.for_start(PYTHON).0.environment().is_empty());
    store.remove("dlss", "2.0").unwrap();
    assert!(!fixture.version("2.0").exists());
    store.rollback("dlss").unwrap();
    assert_eq!(Active::read(&fixture.root).selected["dlss"], "1.0");
}

#[test]
fn a_damaged_choice_is_left_out_and_repaired() {
    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    store.import("dlss", &fixture.files()).unwrap();
    store.select("dlss", Some("1.0")).unwrap();
    fs::write(fixture.version("1.0").join("nvngx_dlss.dll"), "sr damaged").unwrap();
    assert!(store.verify("dlss", "1.0").is_err());
    let (managed, notes) = store.for_start(PYTHON);
    assert!(managed.environment().is_empty());
    assert!(notes[0].contains("not used") && notes[0].contains("Repair"), "{notes:?}");
    store.import("dlss", &fixture.files()).unwrap();
    store.verify("dlss", "1.0").unwrap();
    assert!(fixture.staging_is_empty());
    assert_eq!(store.for_start(PYTHON).0.dlss, Some(fixture.version("1.0")));
    // A receipt edited to fit other content does not move the pin.
    let receipt = fixture.version("1.0").join("receipt.json");
    let text = fs::read_to_string(&receipt).unwrap().replace(
        &manifest.components[0].files[0].sha256,
        &format!("{:x}", Sha256::digest("sr damaged")),
    );
    fs::write(&receipt, text).unwrap();
    assert!(store.verify("dlss", "1.0").is_err());
}

#[test]
fn an_older_version_needs_the_catalogues_publisher_too() {
    let fixture = Fixture::new();
    let first = manifest("1.0", "sr one", "fg one");
    fixture.store(&first).import("dlss", &fixture.files()).unwrap();
    let second = manifest("2.0", "sr two", "fg two");
    let store = fixture.store(&second);
    store.verify("dlss", "1.0").unwrap();

    // Another publisher's file, with a receipt edited to fit it.
    let (file, receipt) = (fixture.version("1.0").join("nvngx_dlss.dll"), fixture.version("1.0").join("receipt.json"));
    fs::write(&file, "other one").unwrap();
    let text = fs::read_to_string(&receipt).unwrap().replace(
        &first.components[0].files[0].sha256,
        &format!("{:x}", Sha256::digest("other one")),
    );
    fs::write(&receipt, &text).unwrap();
    let error = store.verify("dlss", "1.0").unwrap_err().to_string();
    assert!(error.contains("signed by Someone Else"), "{error}");
    fs::write(&receipt, text.replace("NVIDIA Corporation", "Someone Else")).unwrap();
    let error = store.select("dlss", Some("1.0")).unwrap_err().to_string();
    assert!(error.contains("publisher"), "{error}");
}

#[cfg(windows)]
#[test]
fn a_version_with_a_file_in_use_is_removed_whole_or_not_at_all() {
    use std::os::windows::fs::OpenOptionsExt;

    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    store.import("dlss", &fixture.files()).unwrap();
    // Shared for reading only, as a loaded library is: it cannot be deleted.
    let held = OpenOptions::new().read(true).share_mode(1).open(fixture.version("1.0").join("nvngx_dlssg.dll")).unwrap();
    assert!(store.remove("dlss", "1.0").is_err());
    for file in ["nvngx_dlss.dll", "nvngx_dlssg.dll", "receipt.json"] {
        assert!(fixture.version("1.0").join(file).is_file(), "{file}");
    }
    drop(held);
    store.remove("dlss", "1.0").unwrap();
    assert!(!fixture.version("1.0").exists() && fixture.staging_is_empty());
}

#[test]
fn only_a_release_that_would_lose_frame_warp_is_warned_about() {
    let fixture = Fixture::new();
    let mut manifest = manifest("1.0", "sr one", "fg one");
    manifest.components[0].id = "neural-rendering".into();
    let warning = |python: &str| {
        let release = Release {
            id: "R9".into(),
            python: python.into(),
            card: None,
            files: Libraries { warp: Some(fixture.files()[0].display().to_string()), ..Libraries::default() },
            included: Vec::new(),
        };
        let shown = serde_json::to_value(fixture.store(&manifest).view(&release)).unwrap();
        shown["rows"][0]["displaces"].as_str().unwrap().to_owned()
    };
    assert!(warning("'--frame-warp' ORDER1886_NR_DIR").contains("Frame Warp is off in R9"));
    assert_eq!(warning("'--frame-warp' ORDER1886_NR_DIR ORDER1886_WARP_DIR"), "");
    assert_eq!(warning("ORDER1886_NR_DIR"), "");
}

#[test]
fn an_interrupted_download_continues_and_a_wrong_one_is_deleted() {
    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    let offline = |_: &str, _: &Path, _: u64| -> Result<()> { bail!("Connection failed.") };
    assert!(store.download("dlss", &offline).is_err());
    assert!(!fixture.version("1.0").exists() && Active::read(&fixture.root).selected.is_empty());

    let calls = Cell::new(0);
    let serve = |url: &str, part: &Path, limit: u64| -> Result<()> {
        assert_eq!(limit, MAX_FILE);
        calls.set(calls.get() + 1);
        let whole = if url.ends_with("dlss.dll") { "sr one" } else { "fg one" };
        let have = fs::read(part).unwrap_or_default();
        if calls.get() == 1 {
            fs::write(part, &whole[..3])?;
            bail!("Connection failed.");
        }
        let mut file = OpenOptions::new().create(true).append(true).open(part)?;
        file.write_all(&whole.as_bytes()[have.len()..])?;
        Ok(())
    };
    assert!(store.download("dlss", &serve).is_err());
    store.download("dlss", &serve).unwrap();
    assert_eq!(fs::read(fixture.version("1.0").join("nvngx_dlss.dll")).unwrap(), b"sr one");
    assert_eq!(fs::read_dir(fixture.root.join("cache")).unwrap().count(), 0);

    let wrong = |_: &str, part: &Path, _: u64| -> Result<()> { Ok(fs::write(part, "something else")?) };
    let error = store.download("dlss", &wrong).unwrap_err().to_string();
    assert!(error.contains("mismatch"), "{error}");
    assert_eq!(fs::read_dir(fixture.root.join("cache")).unwrap().count(), 0);
    store.verify("dlss", "1.0").unwrap();
}

#[test]
fn a_component_without_an_official_address_is_only_imported() {
    let fixture = Fixture::new();
    let mut manifest = manifest("1.0", "sr one", "fg one");
    manifest.components[0].files[1].url = None;
    let never = |_: &str, _: &Path, _: u64| -> Result<()> { panic!("no request") };
    let error = fixture.store(&manifest).download("dlss", &never).unwrap_err().to_string();
    assert!(error.contains("Import"), "{error}");
}

#[test]
fn looking_writes_nothing_and_the_hardware_list_names_the_found_files() {
    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    fs::write(&fixture.files()[1], "unsigned variant").unwrap();
    let release = Release {
        id: "R9".into(),
        python: PYTHON.into(),
        card: None,
        files: Libraries {
            sr: Some(fixture.files()[0].display().to_string()),
            fg: Some(fixture.files()[1].display().to_string()),
            ..Libraries::default()
        },
        included: Vec::new(),
    };
    let shown = serde_json::to_value(store.view(&release)).unwrap();
    let row = &shown["rows"][0];
    assert_eq!((row["group"].as_str(), row["selected"].as_str()), (Some("recommended"), None));
    assert!(!fixture.root.exists(), "looking writes nothing");

    let mut providers = Providers {
        sr: Provider { loaded_path: release.files.sr.clone(), ..Provider::default() },
        fg: Provider { loaded_path: release.files.fg.clone(), ..Provider::default() },
        ..Providers::default()
    };
    describe(&mut providers, &manifest);
    assert_eq!(providers.sr.version.as_deref(), Some("1.0"));
    assert_eq!(providers.sr.sha256.as_deref(), Some(manifest.components[0].files[0].sha256.as_str()));
    assert!(providers.fg.version.is_none() && providers.fg.sha256.is_some());
}

#[test]
fn a_server_must_resume_where_the_file_ends() {
    assert!(!continues(200, None, 0).unwrap());
    assert!(!continues(200, None, 10).unwrap(), "the whole file again");
    assert!(continues(206, Some("bytes 10-19/20"), 10).unwrap());
    assert!(continues(206, Some("bytes 0-19/20"), 10).is_err());
    assert!(continues(206, None, 10).is_err());
    assert!(continues(404, None, 0).is_err());
}

#[cfg(windows)]
#[test]
fn an_unsigned_file_has_no_signer() {
    let temp = tempfile::tempdir().unwrap();
    let file = temp.path().join("nvngx_dlss.dll");
    fs::write(&file, b"MZ not a real library").unwrap();
    assert!(signature::signer(&file).is_err());
    assert!(signature::signer(&temp.path().join("absent.dll")).is_err());
}

/// A zip of small fixtures, written to disk, and its pin.
fn zipped(folder: &Path, members: &[(&str, &str)]) -> (PathBuf, Archive) {
    let path = folder.join("fixture.zip");
    let mut zip = zip::ZipWriter::new(File::create(&path).unwrap());
    for (member, content) in members {
        zip.start_file(*member, zip::write::SimpleFileOptions::default()).unwrap();
        zip.write_all(content.as_bytes()).unwrap();
    }
    zip.finish().unwrap();
    let sha256 = format!("{:x}", Sha256::digest(fs::read(&path).unwrap()));
    (path, Archive { url: "https://example.invalid/fixture.zip".into(), sha256, size: None })
}

/// An unsigned component of one archive: a library nobody signed, one in a folder of its own.
fn community(archive: Archive) -> Manifest {
    let mut manifest = manifest("1.0", "unsigned hook", "nested");
    let component = &mut manifest.components[0];
    component.id = "dlss-int8".into();
    component.provenance = "community".into();
    component.folder = "community/fixture".into();
    component.archive = Some(archive);
    for (file, member) in component.files.iter_mut().zip(["in/version.dll", "in/deep/kernel.dll"]) {
        (file.signer, file.url, file.member) = (None, None, Some(member.into()));
    }
    component.files[0].name = "hook.dll".into();
    component.files[1].name = "deep/kernel.dll".into();
    manifest
}

#[test]
fn an_archive_gives_only_its_catalogued_members_under_the_catalogues_names() {
    let fixture = Fixture::new();
    let (path, archive) = zipped(
        &fixture.owner,
        &[("in/version.dll", "unsigned hook"), ("in/deep/kernel.dll", "nested"), ("../setup.ps1", "script")],
    );
    let manifest = community(archive.clone());
    let store = fixture.store(&manifest);
    let folder = fixture.root.join("community").join("fixture").join("1.0");

    // Unsigned: nothing happens without the player's answer.
    assert!(store.consent("dlss-int8", false).unwrap_err().to_string().contains("not signed"));
    store.consent("dlss-int8", true).unwrap();

    let serve = |url: &str, part: &Path, limit: u64| -> Result<()> {
        assert_eq!((url, limit), (archive.url.as_str(), MAX_DOWNLOAD));
        fs::copy(&path, part)?;
        Ok(())
    };
    store.download("dlss-int8", &serve).unwrap();
    assert_eq!(fs::read(folder.join("hook.dll")).unwrap(), b"unsigned hook");
    assert_eq!(fs::read(folder.join("deep").join("kernel.dll")).unwrap(), b"nested");
    let mut names: Vec<String> =
        fs::read_dir(&folder).unwrap().map(|e| e.unwrap().file_name().into_string().unwrap()).collect();
    names.sort();
    assert_eq!(names, ["deep", "hook.dll", "receipt.json"]);
    assert!(!fixture.root.join("setup.ps1").exists() && !folder.parent().unwrap().join("setup.ps1").exists());
    assert!(fixture.staging_is_empty());
    assert_eq!(fs::read_dir(fixture.root.join("cache")).unwrap().count(), 0);
    store.verify("dlss-int8", "1.0").unwrap();

    // Chosen, it still reaches no release that does not name its variable.
    store.select("dlss-int8", Some("1.0")).unwrap();
    let (managed, notes) = store.for_start(PYTHON);
    assert!(managed.environment().is_empty() && notes[0].contains("does not take"), "{notes:?}");
    store.select("dlss-int8", None).unwrap();

    // A changed file is found by its pin, and an unsigned version that is no longer pinned is refused.
    fs::write(folder.join("deep").join("kernel.dll"), "changed").unwrap();
    assert!(store.verify("dlss-int8", "1.0").unwrap_err().to_string().contains("mismatch"));
    store.import("dlss-int8", std::slice::from_ref(&path)).unwrap();
    store.verify("dlss-int8", "1.0").unwrap();
    let mut newer = community(archive.clone());
    newer.components[0].version = "2.0".into();
    let error = fixture.store(&newer).verify("dlss-int8", "1.0").unwrap_err().to_string();
    assert!(error.contains("no longer pinned"), "{error}");
}

#[test]
fn an_archive_two_components_take_is_downloaded_once_and_then_goes() {
    let fixture = Fixture::new();
    let (path, archive) =
        zipped(&fixture.owner, &[("in/version.dll", "unsigned hook"), ("in/deep/kernel.dll", "nested")]);
    let mut manifest = community(archive);
    let mut sibling = manifest.components[0].clone();
    (sibling.id, sibling.folder) = ("sibling".into(), "community/sibling".into());
    manifest.components.push(sibling);
    let store = fixture.store(&manifest);
    let calls = Cell::new(0);
    let serve = |_: &str, part: &Path, _: u64| -> Result<()> {
        calls.set(calls.get() + 1);
        Ok(fs::copy(&path, part).map(drop)?)
    };
    // (downloads so far, files waiting in the cache)
    let state = || (calls.get(), fs::read_dir(fixture.root.join("cache")).unwrap().count());

    store.download("dlss-int8", &serve).unwrap();
    assert_eq!(state(), (1, 1), "kept for the other one");
    store.download("sibling", &serve).unwrap();
    assert_eq!(state(), (1, 0), "both are installed");
    store.verify("sibling", "1.0").unwrap();

    store.remove("sibling", "1.0").unwrap();
    store.remove("dlss-int8", "1.0").unwrap();
    store.download("dlss-int8", &serve).unwrap();
    assert_eq!(state(), (2, 1));
    store.remove("dlss-int8", "1.0").unwrap();
    assert_eq!(state(), (2, 0), "gone with the version");

    // The second one from the player's own file leaves nothing behind either.
    store.download("dlss-int8", &serve).unwrap();
    store.import("sibling", std::slice::from_ref(&path)).unwrap();
    assert_eq!(state(), (3, 0));
}

/// Over plain HTTP on this PC, with a stall time of one second.
#[test]
fn a_stalled_download_ends_and_resumes_and_a_moving_one_is_not_cut_off() {
    use std::{io::Read, net::{TcpListener, TcpStream}};

    assert!(InstallBatch::until_stalled().remaining().unwrap() > Duration::from_secs(23 * 60 * 60));
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let url = format!("http://{}/file", listener.local_addr().unwrap());
    let server = std::thread::spawn(move || {
        let accept = || -> (TcpStream, String) {
            let (mut stream, _) = listener.accept().unwrap();
            let mut request = Vec::new();
            let mut byte = [0];
            while !request.ends_with(b"\r\n\r\n") {
                stream.read_exact(&mut byte).unwrap();
                request.push(byte[0]);
            }
            (stream, String::from_utf8(request).unwrap().to_ascii_lowercase())
        };
        // Four of twelve bytes, then nothing while the connection stays open.
        let (mut silent, _) = accept();
        silent.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\nabcd").unwrap();
        // The rest, a byte at a time: each well within the stall time, all of them beyond it.
        let (mut stream, request) = accept();
        assert!(request.contains("range: bytes=4-"), "{request}");
        stream
            .write_all(b"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 4-11/12\r\nContent-Length: 8\r\n\r\n")
            .unwrap();
        for byte in b"efghijkl" {
            std::thread::sleep(Duration::from_millis(200));
            stream.write_all(&[*byte]).unwrap();
        }
    });
    let client = client(Duration::from_secs(1)).no_proxy().build().unwrap();
    let temp = tempfile::tempdir().unwrap();
    let part = temp.path().join("file.part");
    let get = || fetch(&client, &InstallBatch::until_stalled(), &url, &part, 12, |_, _| {});

    let error = get().unwrap_err().to_string();
    assert!(error.contains("timed out"), "{error}");
    assert_eq!(fs::read(&part).unwrap(), b"abcd");
    get().unwrap();
    assert_eq!(fs::read(&part).unwrap(), b"abcdefghijkl");
    server.join().unwrap();
}

/// The catalogue's three community components with small fixtures for their files.
fn pinned_community() -> Manifest {
    let mut found = order_settings::manifest().clone();
    found.components.retain(Component::community);
    for component in &mut found.components {
        component.archive = None;
        for file in &mut component.files {
            (file.sha256, file.size, file.member) = (format!("{:x}", Sha256::digest(&file.name)), None, None);
        }
    }
    found
}

#[test]
fn a_community_package_reaches_only_a_release_that_names_it() {
    let fixture = Fixture::new();
    let manifest = pinned_community();
    let store = fixture.store(&manifest);
    for component in &manifest.components {
        let files: Vec<PathBuf> = component
            .files
            .iter()
            .enumerate()
            .map(|(index, file)| {
                let path = fixture.owner.join(format!("{}-{index}", component.id));
                fs::write(&path, &file.name).unwrap();
                path
            })
            .collect();
        store.import(&component.id, &files).unwrap();
    }
    let nr = Managed::folder(&fixture.root, &manifest.components[0], &manifest.components[0].version);
    let int8 = Managed::folder(&fixture.root, &manifest.components[1], &manifest.components[1].version);
    let mfg = Managed::folder(&fixture.root, &manifest.components[2], &manifest.components[2].version);
    // Installed and not chosen: nothing.
    let takes = "ORDER1886_NR_COMPAT_DIR ORDER1886_DLSS_INT8_DIR ORDER1886_DLSS_INT8_MODE ORDER1886_MFG_UNLOCKER_DIR";
    assert!(store.for_start(takes).0.environment().is_empty());
    for component in &manifest.components {
        store.select(&component.id, Some(&component.version)).unwrap();
    }
    assert!(store.for_start(PYTHON).0.environment().is_empty());
    let (managed, notes) = store.for_start(takes);
    assert_eq!(managed.environment(), [
        ("ORDER1886_NR_COMPAT_DIR", nr.into()),
        ("ORDER1886_DLSS_INT8_DIR", int8.into()),
        ("ORDER1886_MFG_UNLOCKER_DIR", mfg.into()),
        ("ORDER1886_DLSS_INT8_MODE", "M-INT8".into()),
    ]);
    assert_eq!(notes.len(), 3, "{notes:?}");

    assert!(store.int8_mode("X").is_err());
    store.int8_mode("L-FP16").unwrap();
    let last = store.for_start(takes).0.environment().pop().unwrap();
    assert_eq!(last, ("ORDER1886_DLSS_INT8_MODE", "L-FP16".into()));

    let release = |python: &str| Release { id: "R9".into(), python: python.into(), card: None, files: Libraries::default(), included: Vec::new() };
    let shown = |python: &str| serde_json::to_value(store.view(&release(python))).unwrap();
    let (with, without) = (shown(takes), shown(PYTHON));
    assert_eq!((with["rows"][0]["usable"].as_bool(), with["rows"][1]["usable"].as_bool()), (Some(true), Some(true)));
    assert_eq!(with["rows"][1]["mode"].as_str(), Some("L-FP16"));
    assert_eq!((without["rows"][0]["usable"].as_bool(), without["rows"][1]["usable"].as_bool()), (Some(false), Some(false)));
    assert!(without["rows"][1]["mode"].is_null());
}

#[test]
fn a_wrong_archive_or_member_installs_nothing() {
    let fixture = Fixture::new();
    let (path, archive) =
        zipped(&fixture.owner, &[("in/version.dll", "another"), ("in/deep/kernel.dll", "nested")]);
    let folder = fixture.root.join("community").join("fixture").join("1.0");
    // The archive matches its pin and a member does not match its own.
    let manifest = community(archive.clone());
    let serve = |_: &str, part: &Path, _: u64| -> Result<()> { Ok(fs::copy(&path, part).map(drop)?) };
    let error = fixture.store(&manifest).download("dlss-int8", &serve).unwrap_err().to_string();
    assert!(error.contains("mismatch") && error.contains("hook.dll"), "{error}");
    assert!(!folder.exists());
    // An archive that is not the pinned one is deleted, not opened.
    let wrong = community(Archive { sha256: "0".repeat(64), ..archive });
    let error = fixture.store(&wrong).download("dlss-int8", &serve).unwrap_err().to_string();
    assert!(error.contains("mismatch") && error.contains("deleted"), "{error}");
    assert!(!folder.exists() && !fixture.root.join("cache").join(format!("{}.part", "0".repeat(64))).exists());
    assert!(fixture.store(&wrong).import("dlss-int8", std::slice::from_ref(&path)).is_err());
}

#[test]
fn the_page_marks_what_is_unsigned_and_not_used_yet() {
    let fixture = Fixture::new();
    let (_, archive) = zipped(&fixture.owner, &[]);
    let mut manifest = community(archive);
    manifest.components[0].warning = Some("Not signed.".into());
    let release = Release { id: "R9".into(), python: PYTHON.into(), card: None, files: Libraries::default(), included: Vec::new() };
    let shown = serde_json::to_value(fixture.store(&manifest).view(&release)).unwrap();
    let row = &shown["rows"][0];
    assert_eq!((row["consent"].as_bool(), row["usable"].as_bool()), (Some(true), Some(false)));
    assert_eq!((row["archive"].as_bool(), row["downloadable"].as_bool()), (Some(true), Some(true)));
    assert_eq!(row["warning"].as_str(), Some("Not signed."));
    assert_eq!(row["line"].as_str(), Some(" Optional: not used by the game yet."));
    assert_eq!(row["unsupported"].as_bool(), Some(false));
}

/// Every address and pin of the catalogue is one the launcher's launcher or script has.
#[test]
fn the_catalogue_downloads_exactly_what_order_downloads() {
    let order = concat!(
        include_str!("../runtimes.rs"),
        include_str!("../../../../scripts/get-runtimes.ps1")
    )
    .to_ascii_lowercase();
    let has = |text: &str| assert!(order.contains(&text.to_ascii_lowercase()), "not The Order's: {text}");
    for component in &order_settings::manifest().components {
        if let Some(archive) = &component.archive {
            has(&archive.url);
            has(&archive.sha256);
        }
        for file in &component.files {
            has(&file.sha256);
            if let Some(url) = &file.url {
                let (base, last) = url.rsplit_once('/').unwrap();
                assert_eq!(last, file.name);
                // The script spells the NVIDIA DLSS base from a variable; the launcher in full.
                has(base);
            }
            if let Some(member) = &file.member {
                has(member);
            }
        }
    }
}

/// `ORDER_SIGNED_FIXTURE` names an NVIDIA-signed library to read (it is never loaded): its
/// signer is found, and a changed copy of it is refused.
#[cfg(windows)]
#[test]
#[ignore = "needs ORDER_SIGNED_FIXTURE"]
fn a_real_signature_is_read_and_a_changed_copy_refused() {
    let signed = PathBuf::from(std::env::var_os("ORDER_SIGNED_FIXTURE").expect("ORDER_SIGNED_FIXTURE"));
    assert_eq!(signature::signer(&signed).as_deref(), Ok("NVIDIA Corporation"));
    let temp = tempfile::tempdir().unwrap();
    let copy = temp.path().join("changed.dll");
    let mut bytes = fs::read(&signed).unwrap();
    let middle = bytes.len() / 2;
    bytes[middle] ^= 1;
    fs::write(&copy, bytes).unwrap();
    assert!(signature::signer(&copy).is_err());
}

/// Really downloads every catalogued runtime into the store `ORDER_RUNTIME_ROOT` names, with the
/// launcher's own transport, pins, signature check and extraction. Nothing is loaded or run. Run
/// it by name, with `--ignored --nocapture`.
#[cfg(windows)]
#[test]
#[ignore = "downloads about 2 GB; set ORDER_RUNTIME_ROOT"]
fn download_every_catalogued_runtime() {
    let Some(root) = std::env::var_os("ORDER_RUNTIME_ROOT") else {
        panic!("set ORDER_RUNTIME_ROOT to the launcher's runtimes folder");
    };
    let catalogue = order_settings::manifest();
    let store = Store { root: root.into(), manifest: catalogue, signer: signature::signer };
    let transport = |url: &str, part: &Path, limit: u64| -> Result<()> {
        println!("    GET {url}");
        https(&InstallBatch::until_stalled(), url, part, limit, |_, _| {})?;
        println!("    {} bytes", fs::metadata(part)?.len());
        Ok(())
    };
    let mut failed = Vec::new();
    for component in &catalogue.components {
        println!("{} {}", component.id, component.version);
        let done = match store.verify(&component.id, &component.version) {
            Ok(()) => Ok("already installed and verified"),
            Err(_) => store
                .download(&component.id, &transport)
                .and_then(|()| store.verify(&component.id, &component.version))
                .map(|()| "downloaded and verified"),
        };
        match done {
            Ok(how) => println!("    OK, {how}"),
            Err(error) => {
                println!("    FAILED: {error:#}");
                failed.push(format!("{}: {error:#}", component.id));
            }
        }
    }
    assert!(failed.is_empty(), "{failed:#?}");
}

#[test]
fn download_installs_and_uses_and_an_installed_version_needs_no_network_again() {
    let fixture = Fixture::new();
    let manifest = manifest("1.0", "sr one", "fg one");
    let store = fixture.store(&manifest);
    let online = |url: &str, part: &Path, _: u64| -> Result<()> {
        fs::write(part, if url.ends_with("nvngx_dlss.dll") { "sr one" } else { "fg one" })?;
        Ok(())
    };
    let never = |_: &str, _: &Path, _: u64| -> Result<()> { panic!("nothing is fetched") };
    store.acquire("dlss", true, &online).unwrap();
    assert_eq!(Active::read(&fixture.root).selected["dlss"], "1.0");
    store.select("dlss", None).unwrap();
    store.acquire("dlss", true, &never).unwrap();
    assert_eq!(Active::read(&fixture.root).selected["dlss"], "1.0");
    // Where the release or the card does not take it, it is only kept.
    store.select("dlss", None).unwrap();
    store.acquire("dlss", false, &never).unwrap();
    assert!(Active::read(&fixture.root).selected.is_empty());
}

#[test]
fn install_all_takes_what_the_card_can_use_and_community_files_only_where_nothing_else_does() {
    let fixture = Fixture::new();
    let store = fixture.store(order_settings::manifest());
    let python = "ORDER1886_DLSS_DIR ORDER1886_NR_DIR ORDER1886_WARP_DIR ORDER1886_NR_COMPAT_DIR \
                  ORDER1886_DLSS_INT8_DIR ORDER1886_MFG_UNLOCKER_DIR";
    let taken = |name: &str, arch: &str, nvidia: bool| {
        let machine = order_settings::Machine {
            gpu: name.into(), arch: arch.into(), nvidia, ..Default::default()
        };
        let release = Release {
            id: "R9".into(),
            python: python.into(),
            card: Some(order_settings::gpu_support(&machine)),
            files: Libraries::default(),
            included: Vec::new(),
        };
        let shown = serde_json::to_value(store.view(&release)).unwrap();
        let rows = shown["rows"].as_array().unwrap();
        rows.iter().filter(|row| row["recommended"] == true)
            .map(|row| row["id"].as_str().unwrap().to_owned())
            .collect::<Vec<_>>()
    };
    assert_eq!(taken("NVIDIA GeForce RTX 5080", "blackwell", true), ["dlss", "neural-rendering"]);
    assert_eq!(
        taken("NVIDIA GeForce RTX 4080", "ada", true),
        ["dlss", "neural-rendering-opennr", "mfg-unlocker"]
    );
    assert_eq!(taken("NVIDIA GeForce RTX 3080", "ampere", true), ["dlss", "neural-rendering-opennr"]);
    assert!(taken("AMD Radeon RX 7900 XTX", "unknown", false).is_empty());
    assert!(!fixture.root.exists(), "looking writes nothing");
}

#[test]
fn neural_rendering_and_frame_warp_from_the_launcher_do_not_displace_each_other() {
    let fixture = Fixture::new();
    let folder = |name: &str, file: &str| {
        let folder = fixture.owner.join(name);
        fs::create_dir_all(&folder).unwrap();
        fs::write(folder.join(file), "x").unwrap();
        folder
    };
    let managed = Managed {
        neural: Some(folder("nr", "nvngx_dlssnr.dll")),
        warp: Some(folder("warp", "nvngx_latewarp.dll")),
        ..Managed::default()
    };
    let managed = managed.for_release(PYTHON).keeping_warp("", PYTHON);
    let release = fixture.owner.join("release");
    let files = Libraries::read_managed(&release, "", &managed);
    assert!(files.nr.is_some() && files.warp.is_some());
    let install = order_settings::Install::read_managed(&release, "", &managed);
    assert!(install.neural && install.warp && !install.warp_displaced);
}
