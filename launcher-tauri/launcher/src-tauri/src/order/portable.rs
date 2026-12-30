//! The flat Order package. Only paths resolved for this invocation go into the child.
use std::{env, fs, path::{Path, PathBuf}, process::Command};

use order_settings::{layout, Active, Managed, PORTABLE_DEFAULTS, PORTABLE_RELEASE};

use super::{Release, default_state};

pub(super) fn release(root: &Path) -> Option<Release> {
    let receipt: serde_json::Value =
        serde_json::from_slice(&fs::read(root.join(layout::MANIFEST)).ok()?).ok()?;
    if receipt["portable"] != true
        || receipt["release"] != PORTABLE_RELEASE
        || ![
            "scripts/order1886.py",
            "bin/_internal/python/bin/python.exe",
            "bin/order1886-runtime.exe",
        ]
        .iter()
        .all(|file| root.join(file).is_file())
    {
        return None;
    }
    Some(Release {
        id: PORTABLE_RELEASE.into(),
        detail: receipt["feature"].as_str().unwrap_or_default().into(),
        candidate: false,
    })
}

/// The runtime versions this package holds: the one in `bin` and older ones under `versions`.
#[derive(serde::Serialize, Clone, PartialEq, Debug)]
pub(crate) struct Versions {
    /// The version in `bin`.
    pub current: String,
    /// The version Play and Prepare shaders use.
    pub selected: String,
    /// Every usable version, newest first.
    pub versions: Vec<String>,
}

const CHOICE: &str = "order-version.json";

fn current_version(root: &Path) -> String {
    fs::read(root.join(layout::MANIFEST))
        .ok()
        .and_then(|bytes| serde_json::from_slice::<serde_json::Value>(&bytes).ok())
        .and_then(|manifest| manifest["version"].as_str().map(str::to_owned))
        .filter(|name| layout::version_number(name).is_some())
        .unwrap_or_else(|| layout::VERSION.into())
}

/// An unknown or removed choice falls back to the version in `bin`.
pub(super) fn versions(root: &Path) -> Versions {
    let current = current_version(root);
    let mut versions: Vec<String> = fs::read_dir(layout::versions(root))
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|entry| {
            let name = entry.file_name().into_string().ok()?;
            let usable = layout::version_number(&name).is_some()
                && ["order1886-runtime.exe", "runtime-build.json"]
                    .iter()
                    .all(|file| entry.path().join(file).is_file());
            usable.then_some(name)
        })
        .filter(|name| *name != current)
        .collect();
    versions.push(current.clone());
    versions.sort_by_key(|name| std::cmp::Reverse(layout::version_number(name)));
    let selected = fs::read(layout::configs(root).join(CHOICE))
        .ok()
        .and_then(|bytes| serde_json::from_slice::<serde_json::Value>(&bytes).ok())
        .and_then(|choice| choice["version"].as_str().map(str::to_owned))
        .filter(|name| versions.contains(name))
        .unwrap_or_else(|| current.clone());
    Versions { current, selected, versions }
}

pub(super) fn select(root: &Path, version: &str) -> Result<(), String> {
    if !versions(root).versions.iter().any(|name| name == version) {
        return Err("That version is not in this package.".into());
    }
    let folder = layout::configs(root);
    fs::create_dir_all(&folder).map_err(|e| format!("{}: {e}", folder.display()))?;
    let text = serde_json::json!({ "version": version }).to_string();
    fs::write(folder.join(CHOICE), text).map_err(|e| e.to_string())
}

/// Where the selected version's runtime and its build record are.
pub(super) fn runtime_dir(root: &Path) -> PathBuf {
    let found = versions(root);
    if found.selected == found.current {
        root.join("bin")
    } else {
        layout::versions(root).join(found.selected)
    }
}

/// Each version keeps its own shaders below the chosen (or the package's) shader folder.
pub(super) fn shader_dir(root: &Path, base: &Path) -> PathBuf {
    base.join(versions(root).selected)
}

/// A launcher selection takes precedence over an inherited setting, then the bundled version.
pub(super) fn runtimes(root: &Path, mut managed: Managed) -> Managed {
    if managed.neural.is_some() && managed.warp.is_some() {
        return managed;
    }
    let runtimes = root.join("runtimes");
    let selected = Active::read(&runtimes).selected;
    let nvidia = runtimes.join("nvidia");
    let fallback = |variable: &str, component: &str, version: &str| {
        // Never restore a selection that failed the runtime store's integrity check.
        if selected.contains_key(component) {
            return None;
        }
        Some(
            env::var_os(variable)
                .filter(|v| !v.is_empty())
                .map(Into::into)
                .unwrap_or_else(|| nvidia.join(component).join(version)),
        )
    };
    managed.neural = managed
        .neural
        .or_else(|| fallback("ORDER1886_NR_DIR", "neural-rendering", "310.9.16"));
    // Frame Warp's library ships in `bin`. A chosen copy, then an inherited folder, goes first.
    let bin = root.join("bin");
    managed.warp = managed.warp.or_else(|| {
        env::var_os("ORDER1886_WARP_DIR")
            .filter(|v| !v.is_empty() && !selected.contains_key("frame-warp"))
            .map(Into::into)
            .or_else(|| bin.join("nvngx_latewarp.dll").is_file().then(|| bin.clone()))
            .or_else(|| fallback("ORDER1886_WARP_DIR", "frame-warp", "310.7"))
    });
    managed
}

pub(super) fn command(root: &Path, extra: &[String], managed: Managed) -> Result<Command, String> {
    let system = env::var_os("SystemRoot").ok_or("Windows SystemRoot is missing.")?;
    let internal = root.join("bin").join("_internal");
    let cache = shader_dir(root, &layout::shaders(root)).join("driver");
    let temp = layout::launcher_state(root).join("tmp");
    for dir in [&temp, &cache] {
        fs::create_dir_all(dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    }
    let bin = internal.join("python").join("bin");
    let python = bin.join("python.exe");
    let out = root.join("bin");
    let path = env::join_paths([
        bin,
        out.clone(),
        Path::new(&system).join("System32"),
        system.into(),
    ])
    .map_err(|e| e.to_string())?;
    let managed = managed.for_arguments(&format!("{PORTABLE_DEFAULTS} {}", extra.join(" ")));
    let mut command = Command::new(&python);
    // Python gives inherited folder overrides priority over argv. Only the launcher's
    // validated folder choices (added afterwards) may redirect saves or shader data.
    for key in [
        "ORDER1886_STATE_DIR",
        "ORDER1886_SAVE_DIR",
        "ORDER1886_GAME_DIR",
        "ORDER1886_SHADER_DIR",
        "ORDER1886_KEY_BINDINGS_FILE",
        "ORDER1886_NR_DIR",
        "ORDER1886_WARP_DIR",
    ] {
        if env::var_os(key).is_some() {
            command.env_remove(key);
        }
    }
    command
        .current_dir(root)
        .env("REPO", root)
        .env("PROJECT", root)
        .env("ENG", root)
        .env("PYTHON", python)
        .env("TEMP", &temp)
        .env("TMP", &temp)
        .env("TMPDIR", temp)
        .env("PYTHONDONTWRITEBYTECODE", "1")
        .env("ORDER1886_SAVE_DIR", layout::gamedata(root))
        // An older runtime under `versions` loads the same DLLs from `bin`.
        .env("ORDER1886_DLL_DIR", &out)
        .env("__GL_SHADER_DISK_CACHE", "1")
        .env("__GL_SHADER_DISK_CACHE_PATH", cache)
        .env("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1")
        .env("MSYS2_ROOT", root)
        .envs(managed.environment())
        .env("PATH", path)
        .env_remove("MSYSTEM")
        .env_remove("PYTHONHOME")
        .env("PYTHONNOUSERSITE", "1")
        .env("PYTHONPATH", internal.join("pylib"))
        .env_remove("PYTHONPYCACHEPREFIX")
        .env("PYTHONUSERBASE", internal.join("python"))
        .env(
            "LIBUNICORN_PATH",
            internal.join("pylib").join("unicorn").join("lib"),
        )
        .arg(root.join("scripts").join("order1886.py"))
        .arg("--game-dir")
        .arg(root.join("TheOrder1886PKG").join("CUSA00076"))
        .arg("--runtime")
        .arg(runtime_dir(root).join("order1886-runtime.exe"))
        .arg("--state-dir")
        .arg(default_state(root, PORTABLE_RELEASE))
        .args(PORTABLE_DEFAULTS.split_ascii_whitespace())
        // Scripted starts quote the empty --disable-effects value for cmd.exe.
        .args(
            extra
                .iter()
                .map(|arg| if arg == "\"\"" { "" } else { arg.as_str() }),
        );
    Ok(command)
}

#[cfg(all(test, feature = "order-portable", windows))]
mod tests {
    use super::*;
    use crate::order::{data_key, release_folder, releases, settings_source};
    use order_settings::{Install, Map, launch_options};
    use std::{collections::BTreeMap, ffi::OsStr};

    #[test]
    fn flat_release_moves_with_the_launcher_and_needs_no_scripts() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path().join("original");
        for name in [
            "bin/_internal/python/bin/python.exe",
            "bin/order1886-runtime.exe",
            "scripts/order1886.py",
        ] {
            let path = root.join(name);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, "test").unwrap();
        }
        let receipt = root.join("package-manifest.json");
        fs::write(&receipt, r#"{"portable":true,"release":"../other"}"#).unwrap();
        assert!(releases(&root).is_empty());
        fs::write(
            &receipt,
            r#"{"portable":true,"release":"R04.0-multi-hardware","feature":"Test"}"#,
        )
        .unwrap();
        let moved = temp.path().join("Games & 100% portable");
        fs::rename(root, &moved).unwrap();
        let listed = releases(&moved);
        assert_eq!(listed.len(), 1);
        let item = &listed[0];
        assert_eq!(item.id, PORTABLE_RELEASE);
        assert_eq!(item.detail, "Test");
        assert!(!item.candidate);
        assert_eq!(release_folder(&moved, &item.id), moved);
        assert_eq!(
            settings_source(&moved, &item.id),
            moved.join("package-manifest.json")
        );
        assert_eq!(data_key(&moved, &item.id), "dataDir");
        fs::remove_file(moved.join("bin/_internal/python/bin/python.exe")).unwrap();
        assert!(releases(&moved).is_empty());
    }

    #[test]
    fn direct_start_uses_bundled_python_and_local_state() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path().join("Games & 100% portable");
        let install = Install {
            python: "'--frame-rate'".into(),
            dlss: true,
            ..Install::default()
        };
        let (_, extra, rate) = launch_options(
            PORTABLE_RELEASE,
            PORTABLE_DEFAULTS,
            &Map::new(),
            &install,
            false,
        )
        .unwrap();
        assert!(extra.is_empty());
        assert_eq!(rate, 60);
        let cmd = command(&root, &extra, runtimes(&root, Managed::default())).unwrap();
        assert_eq!(
            cmd.get_program(),
            root.join(r"bin\_internal\python\bin\python.exe").as_os_str()
        );
        assert_eq!(cmd.get_current_dir(), Some(root.as_path()));
        let mut args = cmd.get_args();
        assert_eq!(args.next(), Some(root.join("scripts").join("order1886.py").as_os_str()));
        for (key, relative) in [
            ("--game-dir", r"TheOrder1886PKG\CUSA00076"),
            ("--runtime", r"bin\order1886-runtime.exe"),
            (
                "--state-dir",
                r"settings\port",
            ),
        ] {
            assert_eq!(args.next(), Some(OsStr::new(key)));
            assert_eq!(args.next(), Some(root.join(relative).as_os_str()));
        }
        assert!(args.eq(PORTABLE_DEFAULTS.split_ascii_whitespace().map(OsStr::new)));
        let vars: BTreeMap<_, _> = cmd
            .get_envs()
            .map(|(k, v)| (k.to_str().unwrap(), v))
            .collect();
        for key in [
            "ORDER1886_STATE_DIR",
            "ORDER1886_GAME_DIR",
            "ORDER1886_SHADER_DIR",
            "ORDER1886_KEY_BINDINGS_FILE",
        ] {
            if env::var_os(key).is_some() {
                assert_eq!(vars[key], None);
            }
        }
        for key in ["MSYSTEM", "PYTHONHOME", "PYTHONPYCACHEPREFIX"] {
            assert_eq!(vars[key], None);
        }
        for key in ["TEMP", "TMP", "TMPDIR"] {
            assert_eq!(vars[key], Some(root.join(r"settings\launcher\tmp").as_os_str()));
        }
        let cache = layout::shaders(&root).join(layout::VERSION).join("driver");
        assert_eq!(vars["__GL_SHADER_DISK_CACHE_PATH"], Some(cache.as_os_str()));
        assert!(cache.is_dir() && root.join("settings/launcher/tmp").is_dir());
        let path = env::split_paths(vars["PATH"].unwrap()).collect::<Vec<_>>();
        assert_eq!(path.len(), 4);
        assert_eq!(path[..2], [root.join("bin/_internal/python/bin"), root.join("bin")]);
    }

    #[test]
    fn each_version_runs_its_own_runtime_and_shader_folder_with_the_dlls_in_bin() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path().join("game");
        fs::create_dir_all(root.join("bin")).unwrap();
        fs::write(root.join(layout::MANIFEST), r#"{"portable":true,"version":"v0.5.0"}"#).unwrap();
        for (name, complete) in [("v0.4.0", true), ("v0.3.0", false), ("notes", true)] {
            let folder = layout::versions(&root).join(name);
            fs::create_dir_all(&folder).unwrap();
            fs::write(folder.join("order1886-runtime.exe"), name).unwrap();
            if complete {
                fs::write(folder.join("runtime-build.json"), "{}").unwrap();
            }
        }
        let found = versions(&root);
        assert_eq!(found.current, "v0.5.0");
        assert_eq!(found.selected, "v0.5.0");
        assert_eq!(found.versions, ["v0.5.0", "v0.4.0"]);
        assert_eq!(runtime_dir(&root), root.join("bin"));
        assert!(select(&root, "v0.3.0").is_err() && select(&root, "../x").is_err());
        select(&root, "v0.4.0").unwrap();
        assert_eq!(versions(&root).selected, "v0.4.0");
        assert_eq!(runtime_dir(&root), layout::versions(&root).join("v0.4.0"));
        assert_eq!(
            shader_dir(&root, &layout::shaders(&root)),
            layout::shaders(&root).join("v0.4.0")
        );
        let cmd = command(&root, &[], Managed::default()).unwrap();
        let args: Vec<_> = cmd.get_args().collect();
        let runtime = layout::versions(&root).join(r"v0.4.0").join("order1886-runtime.exe");
        assert!(args.contains(&runtime.as_os_str()));
        let vars: BTreeMap<_, _> = cmd.get_envs().map(|(k, v)| (k.to_str().unwrap(), v)).collect();
        assert_eq!(vars["ORDER1886_DLL_DIR"], Some(root.join("bin").as_os_str()));
        assert_eq!(
            vars["__GL_SHADER_DISK_CACHE_PATH"],
            Some(layout::shaders(&root).join(r"v0.4.0").join("driver").as_os_str())
        );
        // A removed version falls back to the one in bin.
        fs::remove_dir_all(layout::versions(&root).join("v0.4.0")).unwrap();
        assert_eq!(versions(&root).selected, "v0.5.0");
    }

    #[test]
    fn a_rejected_runtime_does_not_return_as_a_default() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        let store = crate::order_runtimes::Store {
            root: root.join("runtimes"),
            manifest: order_settings::manifest(),
            signer: |_| unreachable!(),
        };
        let folder = store.root.join("nvidia/frame-warp/310.7");
        fs::create_dir_all(&folder).unwrap();
        fs::write(folder.join("nvngx_latewarp.dll"), "bad").unwrap();
        fs::write(folder.join("receipt.json"), "{}").unwrap();
        fs::write(
            store.root.join("active.json"),
            r#"{"selected":{"frame-warp":"310.7"}}"#,
        )
        .unwrap();
        let (managed, notes) = store.for_start("ORDER1886_WARP_DIR");
        assert!(managed.warp.is_none() && !notes.is_empty());
        let cmd = command(root, &[], runtimes(root, managed)).unwrap();
        assert!(
            !cmd.get_envs()
                .any(|(k, v)| k == "ORDER1886_WARP_DIR" && v.is_some())
        );
    }

    #[test]
    fn the_shipped_frame_warp_library_serves_without_any_download() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        let bin = root.join("bin");
        fs::create_dir_all(&bin).unwrap();
        fs::write(bin.join("nvngx_latewarp.dll"), "x").unwrap();
        let shipped = |managed: Managed| runtimes(root, managed).warp;
        if env::var_os("ORDER1886_WARP_DIR").is_none() {
            assert_eq!(shipped(Managed::default()), Some(bin.clone()));
            // Downloaded neural rendering has a folder of its own, without Frame Warp's library.
            let neural = Some(root.join("runtimes").join("nr"));
            let managed = runtimes(root, Managed { neural: neural.clone(), ..Managed::default() });
            assert_eq!((managed.neural.clone(), managed.warp.clone()), (neural, Some(bin.clone())));
            let cmd = command(root, &[], managed).unwrap();
            assert!(cmd.get_envs().any(|(k, v)| k == "ORDER1886_WARP_DIR" && v == Some(bin.as_os_str())));
            // A choice that failed its check gives way to the package's own.
            fs::create_dir_all(root.join("runtimes")).unwrap();
            let active = r#"{"selected":{"frame-warp":"310.7"}}"#;
            fs::write(root.join("runtimes").join("active.json"), active).unwrap();
            assert_eq!(shipped(Managed::default()), Some(bin.clone()));
        }
        let chosen = Some(root.join("chosen"));
        assert_eq!(shipped(Managed { warp: chosen.clone(), ..Managed::default() }), chosen);
    }

    #[test]
    fn direct_start_appends_choices_and_prepare_without_a_patched_file() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        let install = Install {
            python: "'--frame-rate' '--prepare-shaders'".into(),
            dlss: true,
            ..Install::default()
        };
        let changed = [("frame_rate".to_owned(), "30".to_owned())].into();
        let (_, mut extra, rate) = launch_options(
            PORTABLE_RELEASE,
            PORTABLE_DEFAULTS,
            &changed,
            &install,
            true,
        )
        .unwrap();
        assert_eq!(rate, 30);
        assert_eq!(extra, ["--frame-rate", "30", "--prepare-shaders", "1"]);
        extra.extend(["--disable-effects", "\"\"", "--frame-generation", "2"].map(String::from));
        let selected = Managed {
            neural: Some(root.join("selected")),
            mfg: Some(root.join("unlocker")),
            ..Managed::default()
        };
        let cmd = command(root, &extra, runtimes(root, selected)).unwrap();
        let args: Vec<_> = cmd.get_args().map(|s| s.to_str().unwrap()).collect();
        assert!(args.ends_with(&[
            "--frame-rate",
            "30",
            "--prepare-shaders",
            "1",
            "--disable-effects",
            "",
            "--frame-generation",
            "2"
        ]));
        let vars: BTreeMap<_, _> = cmd
            .get_envs()
            .map(|(k, v)| (k.to_str().unwrap(), v))
            .collect();
        assert_eq!(
            vars["ORDER1886_NR_DIR"],
            Some(root.join("selected").as_os_str())
        );
        assert_eq!(
            vars["ORDER1886_MFG_UNLOCKER_DIR"],
            Some(root.join("unlocker").as_os_str())
        );
        assert!(!root.join("tmp/order-graphics/play.cmd").exists());
    }
}
