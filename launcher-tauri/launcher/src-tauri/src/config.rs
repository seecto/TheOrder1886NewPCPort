//! `launcher-config.json`: the launcher's own preferences and what its pages show of the game's
//! settings.
use std::{
    collections::BTreeMap,
    fs,
    path::{Path, PathBuf},
};

use anyhow::{Context, Result, ensure};
use serde::{Deserialize, Serialize};

use crate::settings::{self, DEFAULT};

const FILE: &str = "launcher-config.json";

pub const THEME_TOKENS: &[&str] = &[
    "bg",
    "bg-elevated",
    "surface",
    "surface-hover",
    "border",
    "border-strong",
    "fg",
    "fg-muted",
    "fg-subtle",
    "accent",
    "accent-fg",
    "ok",
    "warn",
    "danger",
];

const THEME_PRESETS: &[&str] = &["ember", "obsidian", "paper", "ocean", "zinc", "chalk"];
const DLSS_PRESETS: &[&str] = &["default", "auto", "M", "L", "K", "J"];
pub const SUPPORTED_LANGUAGES: &[&str] = &[
    "auto", "ar", "en", "zh-CN", "zh-TW", "es", "pt-BR", "fr", "de", "ru", "it", "pl", "tr", "ja", "ko", "vi",
];

#[derive(Clone, Debug, Default, Deserialize, PartialEq, Serialize)]
#[serde(default, rename_all = "camelCase")]
pub struct Paths {
    pub game_dir: PathBuf,
    pub runtime_exe: PathBuf,
    pub data_dir: PathBuf,
    pub cache_dir: PathBuf,
    pub bindings: PathBuf,
}

#[derive(Clone, Debug, Deserialize, PartialEq, Serialize)]
#[serde(default, rename_all = "camelCase")]
pub struct LaunchOptions {
    pub resolution: String,
    pub dlss_preset: String,
    /// DLSS 5 Neural Rendering: `off`, `builtin` or `uplift` (the ReShade add-on).
    pub dlss5: String,
    pub vsync: bool,
}

impl Default for LaunchOptions {
    fn default() -> Self {
        Self {
            resolution: DEFAULT.into(),
            dlss_preset: DEFAULT.into(),
            dlss5: "off".into(),
            vsync: false,
        }
    }
}

#[derive(Clone, Debug, Deserialize, PartialEq, Serialize)]
#[serde(default)]
pub struct Theme {
    pub preset: String,
    pub colors: settings::Values,
}

impl Default for Theme {
    fn default() -> Self {
        Self {
            preset: "ember".into(),
            colors: Default::default(),
        }
    }
}

#[derive(Clone, Debug, Default, Deserialize, PartialEq, Serialize)]
#[serde(default)]
pub struct SettingsProfile {
    pub launch: LaunchOptions,
    pub settings: settings::Values,
}

fn default_language() -> String {
    "auto".into()
}

#[derive(Clone, Debug, Deserialize, PartialEq, Serialize)]
#[serde(default)]
pub struct Config {
    pub paths: Paths,
    pub launch: LaunchOptions,
    // The active profile's values are the game's own; only the other names are listed.
    #[serde(rename = "activeProfile")]
    pub active_profile: String,
    pub profiles: BTreeMap<String, SettingsProfile>,
    pub theme: Theme,
    #[serde(default = "default_language")]
    pub language: String,
    #[serde(rename = "rememberWindowState")]
    pub remember_window_state: bool,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            paths: Paths::default(),
            launch: LaunchOptions::default(),
            active_profile: "Default".into(),
            profiles: BTreeMap::new(),
            theme: Theme::default(),
            language: default_language(),
            remember_window_state: true,
        }
    }
}

impl Config {
    /// Read saved settings without repairing anything. Window restoration uses this before
    /// bootstrap.
    pub fn read_saved(base: &Path) -> Result<Option<Self>> {
        let path = base.join(FILE);
        match fs::read(&path) {
            Ok(bytes) => Self::parse_saved(&bytes)
                .map(Some)
                .with_context(|| format!("Reading {}", path.display())),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(None),
            Err(error) => Err(error).with_context(|| format!("Opening {}", path.display())),
        }
    }

    fn parse_saved(bytes: &[u8]) -> Result<Self> {
        // Windows editors may add a UTF-8 byte order mark on each save.
        let json = std::str::from_utf8(bytes)?;
        Ok(serde_json::from_str(json.trim_start_matches('\u{feff}'))?)
    }

    /// Replaces values this build rejects, so that one of them cannot block every save.
    fn repair(&mut self) -> bool {
        let before = self.clone();
        let defaults = Self::default();
        if !SUPPORTED_LANGUAGES.contains(&self.language.as_str()) {
            self.language = defaults.language;
        }
        let launch = &mut self.launch;
        if !resolution_supported(&launch.resolution) {
            launch.resolution = DEFAULT.into();
        }
        if !DLSS_PRESETS.contains(&launch.dlss_preset.as_str()) {
            launch.dlss_preset = DEFAULT.into();
        }
        if !THEME_PRESETS.contains(&self.theme.preset.as_str()) {
            self.theme.preset = defaults.theme.preset;
        }
        self.theme.colors.retain(|key, value| valid_theme_color(key, value));
        let changed = *self != before;
        if changed {
            eprintln!("Repaired invalid values in the launcher config");
        }
        changed
    }

    pub fn load(base: &Path) -> Result<Self> {
        let Some(mut config) = Self::read_saved(base)? else {
            return Ok(Self::default());
        };
        if config.repair() && let Err(error) = config.save(base) {
            eprintln!("Could not save repaired launcher config: {error:#}");
        }
        Ok(config)
    }

    pub fn save(&self, base: &Path) -> Result<()> {
        ensure!(
            SUPPORTED_LANGUAGES.contains(&self.language.as_str()),
            "Choose a supported launcher language"
        );
        let mut bytes = serde_json::to_vec_pretty(self)?;
        bytes.push(b'\n');
        write_config(&base.join(FILE), &bytes)
    }
}

fn resolution_supported(value: &str) -> bool {
    value == DEFAULT
        || settings::definitions()
            .iter()
            .any(|def| def.key == "resolution" && def.choices.iter().any(|choice| choice == value))
}

fn valid_theme_color(key: &str, value: &str) -> bool {
    let digits = value.strip_prefix('#').unwrap_or("");
    THEME_TOKENS.contains(&key)
        && digits.len() == 6
        && digits.bytes().all(|digit| digit.is_ascii_hexdigit())
}

fn read_existing(path: &Path) -> Result<Option<Vec<u8>>> {
    // A scanner can briefly hold the file open, as persist_staged already
    // allows for on replace; give reads the same bounded retry so a save
    // that used to succeed does not start failing on a transient lock.
    let mut retries = 20;
    loop {
        match fs::read(path) {
            Ok(bytes) => return Ok(Some(bytes)),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(error)
                if error.kind() == std::io::ErrorKind::PermissionDenied && retries > 0 =>
            {
                retries -= 1;
                std::thread::sleep(std::time::Duration::from_millis(25));
            }
            Err(error) => {
                return Err(error).with_context(|| format!("Opening {}", path.display()));
            }
        }
    }
}

fn write_config(path: &Path, bytes: &[u8]) -> Result<()> {
    let existing = read_existing(path)?;
    // Parseable settings with invalid values are repaired on load.
    if let Some(original) = &existing && Config::parse_saved(original).is_err() {
        backup_unreadable(path, original)?;
    }
    let staged = settings::stage_write(path, bytes)?;
    // An editor can change the file outside the launcher lock. Recheck
    // before every replacement attempt, including retries after a lock.
    settings::persist_staged(staged, path, || {
        ensure!(
            read_existing(path)? == existing,
            "{} changed while saving; refusing to overwrite it",
            path.display()
        );
        Ok(())
    })
}

/// Bootstrap falls back to defaults on a parse error. Preserve the original
/// bytes before the first save so the user can still repair the file.
fn backup_unreadable(path: &Path, bytes: &[u8]) -> Result<()> {
    use std::io::Write;

    for index in 0u64.. {
        let name = if index == 0 {
            format!("{FILE}.bak")
        } else {
            format!("{FILE}.bak.{index}")
        };
        let backup = path.with_file_name(name);
        let context = || format!("Preserving unreadable {} as {}", path.display(), backup.display());
        let mut file = match fs::File::create_new(&backup) {
            Ok(file) => file,
            Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
            Err(error) => return Err(error).with_context(context),
        };
        if let Err(error) = file.write_all(bytes).and_then(|()| file.sync_all()) {
            drop(file);
            let _ = fs::remove_file(&backup);
            return Err(error).with_context(context);
        }
        eprintln!("Preserved unreadable {} as {}", path.display(), backup.display());
        return Ok(());
    }
    unreachable!("a free backup name always exists")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_missing_file_gives_the_defaults() {
        let temp = tempfile::tempdir().unwrap();
        assert_eq!(Config::load(temp.path()).unwrap(), Config::default());
        assert!(!temp.path().join(FILE).exists());
    }

    #[test]
    fn extra_keys_are_ignored_and_invalid_values_are_repaired() {
        let temp = tempfile::tempdir().unwrap();
        let path = temp.path().join(FILE);
        fs::write(&path, "\u{feff}{\"paths\":{\"gameDir\":\"G\",\"other\":\"\"},\
            \"launch\":{\"other\":1,\"vsync\":true,\"resolution\":\"1x1\"},\
            \"language\":\"fr\",\"theme\":{\"preset\":\"unknown\",\"colors\":{\"bg\":\"red\"}}}").unwrap();
        let config = Config::load(temp.path()).unwrap();
        assert_eq!(config.paths.game_dir, PathBuf::from("G"));
        assert!(config.launch.vsync);
        assert_eq!(config.launch.resolution, DEFAULT);
        assert_eq!(config.language, "fr");
        assert_eq!(config.theme, Theme::default());
        assert_eq!(Config::read_saved(temp.path()).unwrap().unwrap(), config);
    }

    #[test]
    fn an_unreadable_file_is_kept_before_it_is_replaced() {
        let temp = tempfile::tempdir().unwrap();
        fs::write(temp.path().join(FILE), "{").unwrap();
        assert!(Config::load(temp.path()).is_err());
        Config::default().save(temp.path()).unwrap();
        assert_eq!(fs::read_to_string(temp.path().join("launcher-config.json.bak")).unwrap(), "{");
    }

    #[test]
    fn a_language_the_launcher_lacks_is_not_saved() {
        let temp = tempfile::tempdir().unwrap();
        let config = Config { language: "not a language".into(), ..Config::default() };
        assert!(config.save(temp.path()).is_err());
    }
}
