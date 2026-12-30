//! The Order: 1886's F10 menu: the launcher's own menu drawing (`order-overlay`) over the settings
//! that change while the game runs. The game only shows the picture and passes input on.
//! What works together is the launcher's own check (`order_settings::check`).

use std::{collections::BTreeMap, fs, path::PathBuf, sync::Mutex, time::{Duration, Instant}};

use order_overlay::settings::{Control, Info, Row, SIZE, Setting, SettingsView, Status, Tag, Target};
use order_overlay::{KeyHint, Point, Theme};
use order_settings::{DEFAULT, Install, Managed, Map, Profiles, Rule, changed, check, effective, engine_rate, live_files,
    save, start_arguments};
use serde::{Deserialize, Serialize};

/// The panel's header, which the mouse drags.
const HEADER: f32 = 58.0;
/// The Order's icon over the mark at the header's left: 96 x 96 straight RGBA.
const ICON: &[u8] = include_bytes!("icon-96.rgba");
/// The mark's square in the panel's design units.
const MARK: [f32; 3] = [26.0, 15.0, 28.0];
/// The close-game button, left of the header's "Close": x, y, width, height in design units.
const POWER: [f32; 4] = [SIZE.width - 196.0, 12.0, 58.0, 34.0];
/// The close-game button's state: idle, reached with the pad or keys, or pressed once.
const IDLE: u8 = 0;
const FOCUSED: u8 = 1;
const ARMED: u8 = 2;
const OPACITY: &str = "menu_opacity";
/// Rows about the profiles themselves, not settings.
const PROFILE: &str = "@profile";
const PROFILE_NEW: &str = "@profile_new";
const PROFILE_DELETE: &str = "@profile_delete";
const PANEL_SIZE: &str = "menu_size";
/// The panel's size as a share of the largest that fits, in steps so the game is not
/// handed a new picture size on every mouse move.
const SMALLEST: u32 = 35;
const LARGEST: u32 = 100;
const SIZE_STEP: u32 = 5;
/// The bottom right corner, which the mouse drags to resize.
const CORNER: f32 = 30.0;
const REPEAT_AFTER: Duration = Duration::from_millis(400);
const REPEAT_EVERY: Duration = Duration::from_millis(90);

/// Actions, as the game numbers them.
mod action {
    pub const UP: i32 = 0;
    pub const DOWN: i32 = 1;
    pub const LEFT: i32 = 2;
    pub const RIGHT: i32 = 3;
    pub const CONFIRM: i32 = 4;
    pub const BACK: i32 = 5;
    pub const PREVIOUS_TAB: i32 = 6;
    pub const NEXT_TAB: i32 = 7;
    pub const RESET: i32 = 8;
    pub const TOGGLE: i32 = 9;
}

#[derive(Clone)]
enum Kind {
    Switch { on: String, off: String },
    Choices { values: Vec<(String, String)>, slider: bool },
    Range { min: f64, max: f64, step: f64 },
    Profile,
    Button(&'static str),
}

struct Item {
    tab: String,
    group: String,
    key: String,
    label: String,
    about: String,
    kind: Kind,
}

/// What the selected Framing does; the launcher says the same (`FRAMING` in its `order-ui.ts`).
fn framing_help(key: &str, value: Option<&String>) -> Option<&'static str> {
    if key != "bar_fill" {
        return None;
    }
    Some(match value.map(String::as_str) {
        Some("1") => "Zoom: fills the screen with the middle of the picture. About 13% is cut from each side.",
        Some("2") => "Stretch: fills the screen with the whole picture. Everything looks about 35% taller.",
        _ => "Original: the game's wide picture with black bars. 16:9 is in the launcher and can flash and blink.",
    })
}

/// The launcher's tab for one of The Order's own settings (`orderTabOf` in its `order-ui.ts`).
fn own_tab(key: &str, group: &str) -> &'static str {
    const FINE_TUNING: [&str; 7] = ["ao_length", "ao_rays", "ao_specular", "ao_march", "ao_normals", "ao_passes", "ao_radius"];
    if ["aspect_ratio", "bar_fill", "presentation_filter"].contains(&key) {
        "Display"
    } else if FINE_TUNING.contains(&key) || ["Performance", "Controls"].contains(&group) {
        "Advanced"
    } else {
        "Graphics"
    }
}

/// The settings that change while the game runs, from the one supported list.
fn items() -> Vec<Item> {
    let list: serde_json::Value = serde_json::from_str(order_settings::LIST).expect("order-supported.json");
    let mut items = Vec::new();
    for source in ["menu", "own"] {
        for entry in list[source].as_array().into_iter().flatten() {
            if entry["applies"] != "live" {
                continue;
            }
            let text = |name: &str| entry[name].as_str().unwrap_or_default().to_owned();
            let values: Vec<(String, String)> = serde_json::from_value(entry["choices"].clone()).unwrap_or_default();
            let kind = if values.is_empty() {
                let number = |name: &str| entry[name].as_f64().unwrap_or(0.0);
                Kind::Range { min: number("min"), max: number("max"), step: number("step") }
            } else if values.len() == 2 && (values[0].0 == "on" || values[0].0 == "1") && (values[1].0 == "off" || values[1].0 == "0") {
                Kind::Switch { on: values[0].0.clone(), off: values[1].0.clone() }
            } else {
                Kind::Choices { values, slider: entry["slider"] == true }
            };
            let tab = if source == "own" { own_tab(&text("key"), &text("group")).to_owned() } else { text("tab") };
            items.push(Item { tab, group: text("group"), key: text("key"), label: text("label"), about: text("desc"), kind });
        }
    }
    // The menu's own look sits with the screen overlays.
    let at = items.iter().rposition(|i| i.tab == "Display").map_or(0, |i| i + 1);
    items.insert(at, Item {
        tab: "Display".into(),
        group: "This menu".into(),
        key: OPACITY.into(),
        label: "Menu opacity".into(),
        about: "How solid this menu is. Lower shows more of the game behind it.".into(),
        kind: Kind::Range { min: 20.0, max: 100.0, step: 5.0 },
    });
    items.insert(at, Item {
        tab: "Display".into(),
        group: "This menu".into(),
        key: PANEL_SIZE.into(),
        label: "Menu size".into(),
        about: "Smaller shows more of the game. You can also drag the menu's bottom right corner.".into(),
        kind: Kind::Range { min: SMALLEST.into(), max: LARGEST.into(), step: SIZE_STEP.into() },
    });
    for (key, label, about, kind) in [
        (PROFILE, "Settings profile", "The same profiles as in the launcher. Changes save to the selected one; Default is the release's own settings.", Kind::Profile),
        (PROFILE_NEW, "Save as a new profile", "Copies the selected settings into a new profile and selects it. Rename, export and import are in the launcher.", Kind::Button("Save")),
        (PROFILE_DELETE, "Delete this profile", "Removes the selected profile and returns to Default. Press twice.", Kind::Button("Delete")),
    ] {
        items.push(Item { tab: "Profiles".into(), group: "Profiles".into(), key: key.into(), label: label.into(), about: about.into(), kind });
    }
    // Tabs appear in item order; keep the launcher's, with each tab's rows as listed.
    items.sort_by_key(|item| ["Graphics", "Display", "Advanced", "Profiles"].iter().position(|t| *t == item.tab));
    items
}

/// Where the panel is (a share of the free room), how solid and how large.
#[derive(Serialize, Deserialize, Clone, Copy)]
#[serde(default)]
struct Look {
    x: f32,
    y: f32,
    opacity: u32,
    size: u32,
}

impl Default for Look {
    fn default() -> Self {
        // Small and in a corner, so the game stays in view while tweaking.
        Self { x: 1.0, y: 1.0, opacity: 90, size: 60 }
    }
}

enum Drag {
    Panel { grab: [f32; 2] },
    /// The row, and where the panel was when the drag began: resizing moves the slider.
    Slider { row: usize, origin: [f32; 2], scale: f32 },
    Size { origin: [f32; 2] },
    Scrollbar,
}

struct Menu {
    items: Vec<Item>,
    tabs: Vec<String>,
    script: String,
    /// What the release has, for the rules.
    install: Install,
    store: PathBuf,
    state: PathBuf,
    /// The engine rate this session was started with.
    engine: u32,
    /// The release's own values, and those with the player's changes.
    release: Map,
    values: Map,
    /// How settings that depend on each other stand for those changes.
    rules: BTreeMap<String, Rule>,
    look: Look,
    open: bool,
    tab: usize,
    selected: usize,
    scroll: f32,
    hover: Option<Target>,
    drag: Option<Drag>,
    repeat: Option<(i32, Instant)>,
    screen: [f32; 2],
    dirty: bool,
    version: u32,
    pixels: Vec<u8>,
    size: [u32; 2],
    view: Option<SettingsView>,
    /// The item behind each row of the view.
    rows: Vec<Option<usize>>,
    reveal: bool,
    /// Delete was pressed once.
    armed: bool,
    power: u8,
    /// The player closed the game from the menu; read once by the engine.
    quit: bool,
}

fn merged(script: &str, saved: &Map) -> Map {
    let values = effective(script, saved);
    values.rows.into_iter().chain(values.own).collect()
}

impl Menu {
    fn new(script: String, install: Install, store: PathBuf, state: PathBuf) -> Self {
        let items = items();
        let mut tabs: Vec<String> = Vec::new();
        for item in &items {
            if !tabs.contains(&item.tab) {
                tabs.push(item.tab.clone());
            }
        }
        let release = merged(&script, &Map::new());
        // The menu is made as the game starts, so the stored choices are the ones it started with.
        let engine = engine_rate(&script, &start_arguments(&script, &changed(&store), &install).1);
        let look = fs::read_to_string(store.with_file_name("order-menu.json"))
            .ok()
            .and_then(|text| serde_json::from_str(&text).ok())
            .unwrap_or_default();
        let mut menu = Self {
            items, tabs, script, install, store, state, engine, release, values: Map::new(), rules: BTreeMap::new(), look,
            open: false, tab: 0, selected: 0, scroll: 0.0, hover: None, drag: None, repeat: None,
            screen: [1920.0, 1080.0], dirty: true, version: 0, pixels: Vec::new(), size: [0, 0],
            view: None, rows: Vec::new(), reveal: true, armed: false, power: IDLE, quit: false,
        };
        menu.take(&changed(&menu.store));
        menu
    }

    /// Take the player's choices: what the rows show and how they stand. Returns what the game
    /// can take of them; the stored choices are not touched.
    fn take(&mut self, saved: &Map) -> Map {
        self.values = merged(&self.script, saved);
        let checked = check(&self.script, saved, &self.install);
        self.rules = checked.rules;
        checked.sent
    }

    /// Take the choices and hand what the game can use to the running game.
    fn apply(&mut self, saved: &Map) {
        let sent = self.take(saved);
        let _ = live_files(&self.script, &sent, self.engine, &self.state);
    }

    /// The scale at which the panel is as large as fits.
    fn full_scale(&self) -> f32 {
        (self.screen[1] / 720.0).min(self.screen[0] / SIZE.width).max(0.5)
    }

    fn scale(&self) -> f32 {
        self.full_scale() * self.look.size.clamp(SMALLEST, LARGEST) as f32 / 100.0
    }

    /// Size the panel so its corner follows the mouse, its top left staying put.
    fn resize(&mut self, origin: [f32; 2], x: f32, y: f32) {
        let full = self.full_scale();
        let wanted = ((x - origin[0]) / (SIZE.width * full)).max((y - origin[1]) / (SIZE.height * full)) * 100.0;
        let size = ((wanted / SIZE_STEP as f32).round().max(0.0) as u32 * SIZE_STEP).clamp(SMALLEST, LARGEST);
        if size == self.look.size {
            return;
        }
        self.look.size = size;
        let scale = self.scale();
        self.look.x = (origin[0] / (self.screen[0] - SIZE.width * scale).max(1.0)).clamp(0.0, 1.0);
        self.look.y = (origin[1] / (self.screen[1] - SIZE.height * scale).max(1.0)).clamp(0.0, 1.0);
        self.dirty = true;
    }

    /// Take the selected profile's values and hand the live ones to the running game.
    fn reload(&mut self) {
        self.apply(&changed(&self.store));
        self.dirty = true;
    }

    fn press(&mut self, index: usize) {
        let armed = std::mem::take(&mut self.armed);
        match self.items[index].key.as_str() {
            PROFILE_NEW => {
                let _ = Profiles::create(&self.store, None);
            }
            PROFILE_DELETE if armed => {
                let _ = Profiles::delete(&self.store);
            }
            PROFILE_DELETE => {
                self.armed = Profiles::load(&self.store).active != DEFAULT;
                self.dirty = true;
                return;
            }
            _ => return,
        }
        self.reload();
    }

    /// The menu's own look: not a game setting.
    fn own_look(key: &str) -> bool {
        key == OPACITY || key == PANEL_SIZE || key.starts_with('@')
    }

    /// The panel's top left corner on screen.
    fn origin(&self) -> [f32; 2] {
        let scale = self.scale();
        [(self.screen[0] - SIZE.width * scale).max(0.0) * self.look.x,
         (self.screen[1] - SIZE.height * scale).max(0.0) * self.look.y]
    }

    fn value(&self, item: &Item) -> String {
        if item.key == OPACITY {
            return self.look.opacity.to_string();
        }
        if item.key == PANEL_SIZE {
            return self.look.size.to_string();
        }
        let forced = self.rules.get(&item.key).and_then(|rule| rule.value.as_ref());
        forced.or_else(|| self.values.get(&item.key)).cloned().unwrap_or_default()
    }

    /// The row cannot be used; only going back to the release's own value can.
    fn locked(&self, index: usize) -> bool {
        self.rules.get(&self.items[index].key).is_some_and(|rule| rule.locked)
    }

    /// Whether the rules rule this choice out.
    fn barred(&self, index: usize, value: &str) -> bool {
        self.rules.get(&self.items[index].key).is_some_and(|rule| rule.blocked.contains_key(value))
    }

    fn keep_look(&self) {
        if let Ok(text) = serde_json::to_string(&self.look) {
            let _ = fs::write(self.store.with_file_name("order-menu.json"), text);
        }
    }

    /// Save a choice and hand it to the running game; "default" forgets it.
    fn set(&mut self, index: usize, value: String) {
        let item = &self.items[index];
        if item.key.starts_with('@') {
            // "default" on the profile row: back to the release's own settings.
            if item.key == PROFILE {
                let name = if value == "default" { DEFAULT } else { &value };
                if Profiles::load(&self.store).active != name && Profiles::select(&self.store, name).is_ok() {
                    self.reload();
                }
            }
            return;
        }
        let number = |fallback: u32| value.parse::<f32>().map_or(fallback, |v| v.round() as u32);
        if item.key == OPACITY {
            self.look.opacity = number(Look::default().opacity).clamp(20, 100);
            self.keep_look();
        } else if item.key == PANEL_SIZE {
            self.look.size = number(Look::default().size).clamp(SMALLEST, LARGEST);
            self.keep_look();
        } else {
            if self.values.get(&item.key) == Some(&value)
                || value != "default" && (self.locked(index) || self.barred(index, &value))
            {
                return;
            }
            let changes: Map = [(item.key.clone(), value)].into();
            if let Ok(saved) = save(&self.store, &self.script, &changes) {
                self.apply(&saved);
            }
        }
        self.dirty = true;
    }

    /// Where the value stands on a slider or stepper: (position, count).
    fn position(&self, item: &Item) -> (usize, usize) {
        let value = self.value(item);
        match &item.kind {
            Kind::Switch { on, .. } => (usize::from(&value == on), 2),
            Kind::Choices { values, .. } => (values.iter().position(|(v, _)| *v == value).unwrap_or(0), values.len()),
            Kind::Range { min, max, step } => {
                let count = ((max - min) / step).round() as usize + 1;
                let at = ((value.parse::<f64>().unwrap_or(*min) - min) / step).round().max(0.0) as usize;
                (at.min(count - 1), count)
            }
            Kind::Profile => {
                let found = Profiles::load(&self.store);
                let names = found.names();
                (names.iter().position(|n| *n == found.active).unwrap_or(0), names.len())
            }
            Kind::Button(_) => (0, 1),
        }
    }

    /// The value at a position of a row's control; a button has none.
    fn choice(&self, index: usize, position: usize) -> Option<String> {
        Some(match &self.items[index].kind {
            Kind::Switch { on, off } => if position > 0 { on.clone() } else { off.clone() },
            Kind::Choices { values, .. } => values[position.min(values.len() - 1)].0.clone(),
            Kind::Range { min, step, .. } => {
                // Short figures: 0.1 steps must not read 0.30000000000000004.
                let number = ((min + step * position as f64) * 1000.0).round() / 1000.0;
                number.to_string()
            }
            Kind::Profile => Profiles::load(&self.store).names().swap_remove(position),
            Kind::Button(_) => return None,
        })
    }

    fn put(&mut self, index: usize, position: usize) {
        if !self.locked(index) && let Some(value) = self.choice(index, position) {
            self.set(index, value);
        }
    }

    fn step(&mut self, index: usize, by: isize, wrap: bool) {
        // Confirm (which wraps) presses a button; left and right do not.
        if matches!(self.items[index].kind, Kind::Button(_)) {
            if wrap {
                self.press(index);
            }
            return;
        }
        if self.locked(index) {
            return;
        }
        let (at, count) = self.position(&self.items[index]);
        let mut next = at as isize;
        // Past the choices the rules rule out, to the next one that can be picked.
        for _ in 1..count {
            next += by;
            if wrap {
                next = next.rem_euclid(count as isize);
            } else if !(0..count as isize).contains(&next) {
                return;
            }
            if self.choice(index, next as usize).is_some_and(|value| !self.barred(index, &value)) {
                return self.put(index, next as usize);
            }
        }
    }

    fn drag_slider(&mut self, row: usize, at: Point) {
        let (Some(view), Some(Some(index))) = (&self.view, self.rows.get(row)) else { return };
        let fraction = view.slider_fraction(row, at);
        let index = *index;
        let count = self.position(&self.items[index]).1;
        self.put(index, (fraction * (count - 1) as f32).round() as usize);
    }

    fn selected_item(&self) -> Option<usize> {
        self.rows.get(self.selected).copied().flatten()
    }

    fn select(&mut self, by: isize) {
        self.armed = false;
        let rows: Vec<usize> = (0..self.rows.len()).filter(|&r| self.rows[r].is_some()).collect();
        if rows.is_empty() {
            return;
        }
        let at = rows.iter().position(|&r| r == self.selected).unwrap_or(0) as isize;
        self.selected = rows[(at + by).rem_euclid(rows.len() as isize) as usize];
        self.reveal = true;
        self.dirty = true;
    }

    fn show_tab(&mut self, tab: usize) {
        self.tab = tab % self.tabs.len();
        self.armed = false;
        self.selected = 0;
        self.scroll = 0.0;
        self.rows.clear();
        self.dirty = true;
    }

    fn open(&mut self, open: bool) {
        self.open = open;
        self.armed = false;
        self.power = IDLE;
        self.drag = None;
        self.hover = None;
        self.repeat = None;
        if open {
            // The launcher may have changed something since.
            self.take(&changed(&self.store));
            self.dirty = true;
        }
    }

    fn act(&mut self, code: i32) {
        if code == action::TOGGLE {
            let open = !self.open;
            return self.open(open);
        }
        if !self.open {
            return;
        }
        // A step right after opening needs the rows.
        self.build();
        // Up from the first row reaches the close-game button; anything but Confirm leaves it.
        if self.power != IDLE {
            if code == action::CONFIRM {
                self.press_power();
            } else {
                self.power = IDLE;
                self.dirty = true;
            }
            return;
        }
        match code {
            action::UP if self.rows.iter().position(Option::is_some) == Some(self.selected) => {
                self.power = FOCUSED;
                self.scroll = 0.0;
                self.dirty = true;
            }
            action::UP => self.select(-1),
            action::DOWN => self.select(1),
            action::BACK => self.open(false),
            action::PREVIOUS_TAB => self.show_tab(self.tab + self.tabs.len() - 1),
            action::NEXT_TAB => self.show_tab(self.tab + 1),
            _ => {
                let Some(index) = self.selected_item() else { return };
                match code {
                    action::LEFT => self.step(index, -1, false),
                    action::RIGHT => self.step(index, 1, false),
                    action::CONFIRM => self.step(index, 1, true),
                    action::RESET => self.set(index, "default".into()),
                    _ => {}
                }
            }
        }
    }

    fn press_power(&mut self) {
        if self.power == ARMED {
            self.quit = true;
            self.open(false);
        } else {
            self.power = ARMED;
            self.dirty = true;
        }
    }

    /// A key or button going down or up; a held direction repeats.
    fn input(&mut self, code: i32, down: bool) {
        if !down {
            if self.repeat.is_some_and(|(held, _)| held == code) {
                self.repeat = None;
            }
            return;
        }
        if self.open && code <= action::RIGHT {
            self.repeat = Some((code, Instant::now() + REPEAT_AFTER));
        }
        self.hover = None;
        self.act(code);
    }

    /// `kind`: 0 moved, 1 pressed, 2 released, 3 wheel (turns up positive).
    fn mouse(&mut self, kind: i32, x: f32, y: f32, wheel: f32) {
        if !self.open {
            return;
        }
        self.build();
        let (origin, scale) = match self.drag {
            Some(Drag::Slider { origin, scale, .. }) => (origin, scale),
            _ => (self.origin(), self.scale()),
        };
        let at = Point::new((x - origin[0]) / scale, (y - origin[1]) / scale);
        if kind == 1 {
            let [left, top, width, height] = POWER;
            if (left..left + width).contains(&at.x) && (top..top + height).contains(&at.y) {
                return self.press_power();
            }
            if std::mem::replace(&mut self.power, IDLE) != IDLE {
                self.dirty = true;
            }
        }
        let target = self.view.as_ref().and_then(|view| view.target(at));
        match kind {
            0 => match self.drag {
                Some(Drag::Panel { grab }) => {
                    let free = [(self.screen[0] - SIZE.width * scale).max(1.0), (self.screen[1] - SIZE.height * scale).max(1.0)];
                    self.look.x = ((x - grab[0]) / free[0]).clamp(0.0, 1.0);
                    self.look.y = ((y - grab[1]) / free[1]).clamp(0.0, 1.0);
                }
                Some(Drag::Slider { row, .. }) => self.drag_slider(row, at),
                Some(Drag::Size { origin }) => self.resize(origin, x, y),
                Some(Drag::Scrollbar) => {
                    if let Some(view) = &self.view {
                        self.scroll = view.scroll_at(at);
                        self.dirty = true;
                    }
                }
                None => {
                    if self.hover != target {
                        self.hover = target;
                        self.dirty = true;
                    }
                }
            },
            1 if (SIZE.width - CORNER..SIZE.width).contains(&at.x) && (SIZE.height - CORNER..SIZE.height).contains(&at.y) => {
                self.drag = Some(Drag::Size { origin });
            }
            1 => match target {
                Some(Target::Tab(tab)) => self.show_tab(tab),
                Some(Target::Close) => self.open(false),
                Some(Target::Reset) => {
                    if let Some(index) = self.selected_item() {
                        self.set(index, "default".into());
                    }
                }
                Some(Target::Scrollbar(scroll)) => {
                    self.scroll = scroll;
                    self.drag = Some(Drag::Scrollbar);
                    self.dirty = true;
                }
                Some(Target::Row(row) | Target::Previous(row) | Target::Next(row) | Target::Switch(row)
                    | Target::Slider(row, _) | Target::Press(row)) => {
                    let Some(Some(index)) = self.rows.get(row).copied() else { return };
                    self.selected = row;
                    self.dirty = true;
                    match target {
                        Some(Target::Previous(_)) => self.step(index, -1, false),
                        Some(Target::Next(_)) => self.step(index, 1, false),
                        Some(Target::Switch(_)) => self.step(index, 1, true),
                        Some(Target::Slider(..)) => {
                            self.drag = Some(Drag::Slider { row, origin, scale });
                            self.drag_slider(row, at);
                        }
                        Some(Target::Press(_)) => self.press(index),
                        _ => {}
                    }
                }
                None => {
                    if at.x >= 0.0 && at.x < SIZE.width && at.y >= 0.0 && at.y < HEADER {
                        self.drag = Some(Drag::Panel { grab: [x - origin[0], y - origin[1]] });
                    }
                }
            },
            2 => {
                if matches!(self.drag.take(), Some(Drag::Panel { .. } | Drag::Size { .. })) {
                    self.keep_look();
                }
            }
            3 => {
                let most = self.view.as_ref().map_or(0.0, |view| view.scroll_most());
                self.scroll = (self.scroll - wheel * 44.0).clamp(0.0, most);
                self.dirty = true;
            }
            _ => {}
        }
    }

    fn row(&self, item: &Item) -> Setting {
        let (at, count) = self.position(item);
        let value = self.value(item);
        let locked = self.rules.get(&item.key).is_some_and(|rule| rule.locked);
        let control = match &item.kind {
            // Shown, not changeable: dimmed, with the reason beside the description.
            Kind::Switch { on, .. } if locked => Control::Fixed(if &value == on { "On" } else { "Off" }.into()),
            Kind::Choices { values, .. } if locked => Control::Fixed(
                values.iter().find(|(v, _)| *v == value).map_or(value, |(_, label)| label.clone()),
            ),
            Kind::Range { .. } if locked => Control::Fixed(value),
            Kind::Switch { on, .. } => Control::Switch(&value == on),
            Kind::Choices { values, slider } => {
                let shown = values.get(at).map_or_else(|| value.clone(), |(_, label)| label.clone());
                if *slider {
                    Control::Slider { value: shown, fraction: at as f32 / (count - 1).max(1) as f32 }
                } else {
                    Control::Stepper { value: shown, index: at, count }
                }
            }
            Kind::Range { .. } => Control::Slider { value, fraction: at as f32 / (count - 1).max(1) as f32 },
            Kind::Profile => Control::Stepper { value: Profiles::load(&self.store).active, index: at, count },
            Kind::Button(text) => Control::Button(
                if item.key == PROFILE_DELETE && self.armed { "Press again" } else { text }.into(),
            ),
        };
        let changed = self.differs(item);
        Setting { label: item.label.clone(), control, changed, tag: locked.then(|| Tag::from("Locked")) }
    }

    /// Whether a row differs from the release's own value; a slider's "2" and "2.0" do not.
    fn differs(&self, item: &Item) -> bool {
        if Self::own_look(&item.key) {
            return false;
        }
        let (now, release) = (self.values.get(&item.key), self.release.get(&item.key));
        let number = |value: Option<&String>| value.and_then(|v| v.parse::<f64>().ok());
        match (&item.kind, number(now), number(release)) {
            (Kind::Range { .. }, Some(now), Some(release)) => now != release,
            _ => now != release,
        }
    }

    fn build(&mut self) {
        let tab = &self.tabs[self.tab];
        let (mut rows, mut map, mut group) = (Vec::new(), Vec::new(), "");
        for (index, item) in self.items.iter().enumerate().filter(|(_, i)| &i.tab == tab) {
            if item.group != group {
                group = &item.group;
                // Where changes on this page go.
                let note = rows.is_empty().then(|| format!("Profile: {}", Profiles::load(&self.store).active));
                rows.push(Row::Heading { title: item.group.clone(), note, major: false });
                map.push(None);
            }
            rows.push(Row::Setting(self.row(item)));
            map.push(Some(index));
        }
        if map.get(self.selected).copied().flatten().is_none() {
            self.selected = map.iter().position(Option::is_some).unwrap_or(0);
        }
        let info = map.get(self.selected).copied().flatten().map(|index| {
            let item = &self.items[index];
            let changed = self.differs(item);
            Info {
                title: item.label.clone(),
                // Why it is locked or limited, and what to change.
                notice: self.rules.get(&item.key).and_then(|rule| {
                    Some(&rule.note).filter(|note| !note.is_empty()).or_else(|| rule.blocked.values().next()).cloned()
                }),
                about: framing_help(&item.key, self.values.get(&item.key)).map_or_else(|| item.about.clone(), str::to_owned),
                facts: vec![("Applies".into(), if item.key == PROFILE {
                    "Now; the rest at next start".into()
                } else {
                    "Now".into()
                })],
                reset: changed,
            }
        });
        self.rows = map;
        let hint = |keys: &[&str], action: &str| KeyHint {
            keys: keys.iter().map(|k| (*k).into()).collect(),
            action: action.into(),
        };
        let mut view = SettingsView {
            version: "TheOrder1886".into(),
            tabs: self.tabs.clone(),
            tab: self.tab,
            limiter: None,
            fps: None,
            vram: None,
            rows,
            selected: self.selected,
            scroll: self.scroll,
            info: info.unwrap_or_default(),
            status: (self.power != IDLE).then(|| Status {
                text: if self.power == ARMED { "Press again to close the game" } else { "Close game" }.into(),
                problem: self.power == ARMED,
            }),
            hints: vec![hint(&["↑", "↓"], "Move"), hint(&["←", "→"], "Change"), hint(&["Tab"], "Next tab"), hint(&["F10"], "Hide")],
            hover: self.hover,
        };
        view.scroll = view.scroll.min(view.scroll_most());
        if std::mem::take(&mut self.reveal) {
            view.scroll = view.scroll_to(self.selected);
        }
        self.scroll = view.scroll;
        self.view = Some(view);
    }

    /// The panel's straight-alpha RGBA, redrawn only after a change.
    fn draw(&mut self, width: f32, height: f32) {
        if self.screen != [width, height] {
            self.screen = [width, height];
            self.dirty = true;
        }
        if let Some((code, due)) = self.repeat
            && Instant::now() >= due
        {
            self.repeat = Some((code, due + REPEAT_EVERY));
            self.act(code);
        }
        if !std::mem::take(&mut self.dirty) {
            return;
        }
        self.build();
        let Some(view) = &self.view else { return };
        let picture = view.draw_with_opacity(&Theme::parse(""), self.scale(), self.look.opacity);
        self.pixels.clear();
        self.pixels.reserve(picture.pixels.len() * 4);
        for y in 0..picture.height {
            let inside = picture.span(y);
            for x in 0..picture.width {
                let at = (y * picture.width + x) as usize;
                let alpha = if inside.contains(&x) { picture.alpha[at] } else { 0 };
                let straight = |c: u8| (u32::from(c) * 255 / u32::from(alpha.max(1))).min(255) as u8;
                let [r, g, b] = picture.pixels[at];
                self.pixels.extend([straight(r), straight(g), straight(b), alpha]);
            }
        }
        brand(&mut self.pixels, picture.width, picture.width as f32 / SIZE.width);
        grip(&mut self.pixels, picture.width, picture.height, picture.width as f32 / SIZE.width);
        power(&mut self.pixels, picture.width, picture.width as f32 / SIZE.width, self.power);
        self.size = [picture.width, picture.height];
        self.version = self.version.wrapping_add(1);
    }
}

/// Paint The Order's icon where the panel draws its mark.
fn brand(pixels: &mut [u8], width: u32, scale: f32) {
    let [x0, y0, side] = MARK.map(|v| (v * scale).round() as usize);
    let width = width as usize;
    let at = |x: usize, y: usize| (y * width + x) * 4;
    // The header's own colour, just outside the mark.
    let mut ground = [0; 4];
    ground.copy_from_slice(&pixels[at(x0 - 3, y0)..at(x0 - 3, y0) + 4]);
    for y in 0..side + 2 {
        for x in 0..side + 2 {
            let target = at(x0 + x - 1, y0 + y - 1);
            pixels[target..target + 4].copy_from_slice(&ground);
        }
    }
    for y in 0..side {
        for x in 0..side {
            let source = ((y * 96 / side) * 96 + x * 96 / side) * 4;
            let alpha = u32::from(ICON[source + 3]);
            let target = at(x0 + x, y0 + y);
            for c in 0..3 {
                let mixed = u32::from(ICON[source + c]) * alpha + u32::from(ground[c]) * (255 - alpha);
                pixels[target + c] = (mixed / 255) as u8;
            }
        }
    }
}

/// Mark the corner that resizes: three short diagonal lines.
fn grip(pixels: &mut [u8], width: u32, height: u32, scale: f32) {
    let side = (16.0 * scale).round() as usize;
    let inset = (7.0 * scale).round() as usize;
    let thick = (1.5 * scale).round().max(1.0) as usize;
    let gap = (side / 3).max(thick + 1);
    for down in 0..side {
        for right in 0..side {
            // Distance from the corner along the diagonal.
            let from_corner = (side - 1 - down) + (side - 1 - right);
            if from_corner < side && from_corner % gap < thick {
                let (x, y) = (width as usize - inset - side + right, height as usize - inset - side + down);
                let at = (y * width as usize + x) * 4;
                pixels[at..at + 4].copy_from_slice(&[200, 196, 190, 255]);
            }
        }
    }
}

/// The close-game button: a red pill with the power sign; framed once reached, brighter once
/// pressed.
fn power(pixels: &mut [u8], width: u32, scale: f32, state: u8) {
    let [left, top, wide, high] = POWER;
    let fill: [u8; 3] = if state == ARMED { [232, 52, 40] } else { [150, 38, 32] };
    let (cx, cy) = (left + wide / 2.0, top + high / 2.0);
    let (ring, thick) = (9.0, 2.6);
    let rows = (top * scale) as usize..((top + high) * scale) as usize;
    for y in rows {
        for x in (left * scale) as usize..((left + wide) * scale) as usize {
            let (px, py) = ((x as f32 + 0.5) / scale, (y as f32 + 0.5) / scale);
            // How far outside the pill the pixel is; its ends are half circles.
            let half = high / 2.0;
            let nearest = px.clamp(left + half, left + wide - half);
            let out = (px - nearest).hypot(py - cy) - half;
            if out > 0.0 {
                continue;
            }
            let (dx, dy) = (px - cx, py - cy - 1.0);
            let circle = (dx.hypot(dy) - ring).abs() <= thick / 2.0 && !(dy < 0.0 && dx.abs() < 4.5);
            let stem = dx.abs() <= thick / 2.0 && (-ring - 2.5..=-1.0).contains(&dy);
            let colour = if circle || stem || (state != IDLE && out > -2.0) { [255, 255, 255] } else { fill };
            let at = (y * width as usize + x) * 4;
            pixels[at..at + 4].copy_from_slice(&[colour[0], colour[1], colour[2], 255]);
        }
    }
}

static MENU: Mutex<Option<Menu>> = Mutex::new(None);

/// The menu the launcher set up for this start; `None` without it.
fn from_environment() -> Option<Menu> {
    let variable = |name: &str| std::env::var_os(name).map(PathBuf::from);
    let file = variable("ORDER1886_MENU_SCRIPT")?;
    // A standalone launcher passes its receipt through the existing menu protocol.
    let script = if file.ends_with(order_settings::layout::MANIFEST) {
        order_settings::PORTABLE_DEFAULTS.to_owned()
    } else {
        fs::read_to_string(&file).ok()?
    };
    let release = file.parent()?;
    let python = std::fs::read_to_string(order_settings::layout::port_script(release)).unwrap_or_default();
    let mut managed = Managed::beside(&variable("ORDER1886_MENU_STORE")?).for_release(&python);
    // In the game `ORDER1886_NR_DIR` can already name the managed folder, which has no Frame Warp
    // library. The start says where that is in `ORDER1886_WARP_DIR` (order1886.py:
    // `frame_warp_environment`).
    if managed.warp.is_none() && python.contains("ORDER1886_WARP_DIR") {
        managed.warp = variable("ORDER1886_WARP_DIR").filter(|folder| !folder.as_os_str().is_empty());
    }
    // What the launcher chose for this card is what it named at start, and only that.
    managed.nr_compat = variable("ORDER1886_NR_COMPAT_DIR").filter(|folder| !folder.as_os_str().is_empty());
    managed.mfg = variable("ORDER1886_MFG_UNLOCKER_DIR").filter(|folder| !folder.as_os_str().is_empty());
    managed.int8_mode = order_settings::INT8_MODES
        .into_iter()
        .find(|mode| std::env::var("ORDER1886_DLSS_INT8_MODE").is_ok_and(|named| named == *mode));
    let install = Install::read_managed(release, &script, &managed);
    let state = variable("ORDER1886_LIVE_SETTINGS")?.parent()?.to_owned();
    Some(Menu::new(script, install, variable("ORDER1886_MENU_STORE")?, state))
}

fn with<T>(f: impl FnOnce(&mut Menu) -> T) -> Option<T> {
    let mut menu = MENU.lock().ok()?;
    if menu.is_none() {
        *menu = from_environment();
    }
    menu.as_mut().map(f)
}

#[repr(C)]
pub struct Frame {
    pub version: u32,
    pub width: u32,
    pub height: u32,
    pub x: f32,
    pub y: f32,
}

/// 1 while the menu is up.
#[unsafe(no_mangle)]
pub extern "C" fn order_menu_open() -> i32 {
    with(|m| i32::from(m.open)).unwrap_or(0)
}

/// 1, once, after the player chose to close the game.
#[unsafe(no_mangle)]
pub extern "C" fn order_menu_quit() -> i32 {
    with(|m| i32::from(std::mem::take(&mut m.quit))).unwrap_or(0)
}

#[unsafe(no_mangle)]
pub extern "C" fn order_menu_input(code: i32, down: i32) {
    with(|m| m.input(code, down != 0));
}

#[unsafe(no_mangle)]
pub extern "C" fn order_menu_mouse(kind: i32, x: f32, y: f32, wheel: f32) {
    with(|m| m.mouse(kind, x, y, wheel));
}

/// The picture to show on a screen of this size, or null while closed. The pointer stays
/// valid until the next call, from the same thread.
///
/// # Safety
/// `frame` must point to a writable [`Frame`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn order_menu_frame(width: f32, height: f32, frame: *mut Frame) -> *const u8 {
    with(|m| {
        if !m.open {
            return std::ptr::null();
        }
        m.draw(width, height);
        let origin = m.origin();
        // SAFETY: the caller passes a writable Frame.
        unsafe { *frame = Frame { version: m.version, width: m.size[0], height: m.size[1], x: origin[0], y: origin[1] } };
        m.pixels.as_ptr()
    })
    .unwrap_or(std::ptr::null())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A release with DLSS and Frame Warp that takes the arguments these tests touch.
    fn install() -> Install {
        let python = ["temporal", "frame-generation", "frame-warp", "frame-warp-reach", "reflex", "sharpness",
            "sharpener", "frame-rate", "vsync", "display-mode", "show-fps"]
            .map(|name| format!("add_argument('--{name}')\n"))
            .concat();
        Install { python, dlss: true, warp: true, ..Install::default() }
    }

    fn press(menu: &mut Menu, code: i32) {
        menu.input(code, true);
        menu.input(code, false);
    }

    /// Open the page with `key` and select its row.
    fn go(menu: &mut Menu, key: &str) -> usize {
        let index = menu.items.iter().position(|i| i.key == key).unwrap();
        let tab = menu.tabs.iter().position(|t| *t == menu.items[index].tab).unwrap();
        menu.show_tab(tab);
        menu.build();
        menu.selected = menu.rows.iter().position(|row| *row == Some(index)).unwrap();
        menu.build();
        index
    }

    fn shown(menu: &mut Menu) -> (Setting, Option<String>) {
        menu.build();
        let view = menu.view.as_ref().unwrap();
        let Row::Setting(setting) = &view.rows[view.selected] else { panic!("a heading is selected") };
        (setting.clone(), view.info.notice.clone())
    }

    /// The only test that reads or sets the process environment.
    #[test]
    fn a_managed_neural_folder_leaves_frame_warp_in_the_running_game() {
        use order_settings::{Component, manifest};

        let dir = std::env::temp_dir().join(format!("order-menu-warp-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let (release, own, runtimes) = (dir.join("release"), dir.join("own"), dir.join("runtimes"));
        let component: &Component = manifest().components.iter().find(|c| c.id == "neural-rendering").unwrap();
        let neural = Managed::folder(&runtimes, component, &component.version);
        for folder in [&release.join("out"), &own, &neural] {
            fs::create_dir_all(folder).unwrap();
        }
        for file in &component.files {
            fs::write(neural.join(&file.name), "x").unwrap();
        }
        fs::write(runtimes.join("active.json"),
            format!(r#"{{"selected":{{"neural-rendering":"{}"}}}}"#, component.version)).unwrap();
        fs::write(own.join("nvngx_latewarp.dll"), "x").unwrap();
        fs::write(release.join("out/nvngx_dlss.dll"), "x").unwrap();
        fs::write(release.join("out/order1886_dlss.dll"), "x").unwrap();
        fs::write(release.join("order1886.py"), install().python + "ORDER1886_NR_DIR ORDER1886_WARP_DIR").unwrap();
        let script = "x order1886.py --temporal dlss --frame-rate 60 --render-width 3840 \
            --output-resolution 3840x2160 --live-controls 1";
        fs::write(release.join("play.cmd"), script).unwrap();
        let store = dir.join("order-settings.json");
        save(&store, script, &[("frame_warp".to_owned(), "on".to_owned())].into()).unwrap();

        // As the game is started: ORDER1886_NR_DIR is already the managed folder.
        let variables = [
            ("ORDER1886_MENU_SCRIPT", release.join("play.cmd")),
            ("ORDER1886_MENU_STORE", store.clone()),
            ("ORDER1886_LIVE_SETTINGS", dir.join("live-settings.txt")),
            ("ORDER1886_NR_DIR", neural.clone()),
            ("ORDER1886_WARP_DIR", own.clone()),
        ];
        for (name, value) in &variables {
            // SAFETY: no other test of this crate reads or writes the environment.
            unsafe { std::env::set_var(name, value) };
        }
        let menu = from_environment();
        // The flat package identifies the release by its manifest, without a Play script.
        let receipt = release.join("package-manifest.json");
        fs::write(&receipt, r#"{"portable":true,"release":"R04.0-multi-hardware"}"#).unwrap();
        fs::remove_file(release.join("play.cmd")).unwrap();
        // SAFETY: this is the only test using these variables.
        unsafe { std::env::set_var("ORDER1886_MENU_SCRIPT", &receipt) };
        let portable = from_environment().unwrap();
        assert_eq!(portable.script, order_settings::PORTABLE_DEFAULTS);
        assert!(portable.install.neural && portable.install.warp);
        for (name, _) in &variables {
            // SAFETY: as above.
            unsafe { std::env::remove_var(name) };
        }
        let mut menu = menu.unwrap();
        assert!(menu.install.neural && menu.install.warp && !menu.install.warp_displaced);
        menu.apply(&changed(&store));
        let live = fs::read_to_string(dir.join("live-settings.txt")).unwrap();
        assert!(live.contains("fw 1\n"), "{live}");
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn settings_that_do_not_work_together_are_locked_and_the_choice_is_kept() {
        let dir = std::env::temp_dir().join(format!("order-menu-rules-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let store = dir.join("order-settings.json");
        let script = "x order1886.py --temporal dlss --frame-rate 60 --render-width 3840 \
            --output-resolution 3840x2160 --live-controls 1".to_owned();
        let both: Map = [("frame_generation", "2x"), ("frame_warp", "on")].map(|(k, v)| (k.into(), v.into())).into();
        save(&store, &script, &both).unwrap();
        let mut menu = Menu::new(script, install(), store.clone(), dir.clone());
        let live = || fs::read_to_string(dir.join("live-settings.txt")).unwrap();
        menu.input(action::TOGGLE, true);

        // Frame Warp is stored on, shows Off, and no input changes it.
        go(&mut menu, "frame_warp");
        let (row, notice) = shown(&mut menu);
        assert_eq!(row.control, Control::Fixed("Off".into()));
        assert!(row.tag.is_some() && notice.unwrap().contains("Set Frame generation to Off"));
        for code in [action::LEFT, action::RIGHT, action::CONFIRM] {
            press(&mut menu, code);
        }
        assert_eq!(changed(&store)["frame_warp"], "on");

        // Another change writes the live file without the warp, and keeps the stored choice.
        go(&mut menu, "vsync");
        press(&mut menu, action::CONFIRM);
        assert!(live().contains("fg 1\n") && live().contains("fw 0\n") && live().contains("reflex 1\n"), "{}", live());
        assert_eq!(changed(&store)["frame_warp"], "on");

        // Reflex cannot be switched off while frames are generated.
        let reflex = go(&mut menu, "reflex");
        assert_eq!(menu.value(&menu.items[reflex]), "on");
        press(&mut menu, action::LEFT);
        assert_eq!(menu.value(&menu.items[reflex]), "on");
        assert!(!changed(&store).contains_key("reflex"));
        press(&mut menu, action::RIGHT);
        assert_eq!(changed(&store)["reflex"], "boost");

        // Frame generation off: the stored warp comes back.
        go(&mut menu, "frame_generation");
        press(&mut menu, action::LEFT);
        assert!(live().contains("fg 0\n") && live().contains("fw 1\n"), "{}", live());
        go(&mut menu, "frame_warp");
        assert_eq!(shown(&mut menu).0.control, Control::Stepper { value: "On".into(), index: 1, count: 2 });

        // Sharpness raised in the menu frees the filter.
        go(&mut menu, "upscaler_sharpener");
        assert!(shown(&mut menu).0.tag.is_some());
        go(&mut menu, "upscaler_sharpening");
        press(&mut menu, action::RIGHT);
        go(&mut menu, "upscaler_sharpener");
        assert!(shown(&mut menu).0.tag.is_none());

        // A locked row can still be returned to the release's own value.
        go(&mut menu, "frame_generation");
        press(&mut menu, action::RIGHT);
        go(&mut menu, "frame_warp");
        press(&mut menu, action::RESET);
        assert!(!changed(&store).contains_key("frame_warp"));
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_session_started_at_120_keeps_its_limit_in_game() {
        let dir = std::env::temp_dir().join(format!("order-menu-rate-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let store = dir.join("order-settings.json");
        let script = "x order1886.py --frame-rate 60 --vsync 1 --live-controls 1".to_owned();
        save(&store, &script, &[("frame_rate".to_owned(), "120".to_owned())].into()).unwrap();
        let mut menu = Menu::new(script, install(), store, dir.clone());
        menu.input(action::TOGGLE, true);
        go(&mut menu, "vsync");
        press(&mut menu, action::CONFIRM);
        let live = fs::read_to_string(dir.join("live-settings.txt")).unwrap();
        assert!(live.contains("fps_limit 120\n"), "{live}");
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn closing_the_game_takes_two_presses() {
        let dir = std::env::temp_dir().join(format!("order-menu-power-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let mut menu = Menu::new(order_settings::PORTABLE_DEFAULTS.to_owned(), install(), dir.join("store.json"), dir.clone());
        press(&mut menu, action::TOGGLE);
        press(&mut menu, action::UP); // from the first row
        assert_eq!(menu.power, FOCUSED);
        press(&mut menu, action::CONFIRM);
        assert!(menu.power == ARMED && !menu.quit);
        press(&mut menu, action::DOWN); // anything else cancels
        assert!(menu.power == IDLE && !menu.quit && menu.open);
        press(&mut menu, action::UP);
        press(&mut menu, action::CONFIRM);
        menu.draw(1920.0, 1080.0);
        fs::write(dir.join("panel.bin"), [&menu.size[0].to_le_bytes()[..], &menu.size[1].to_le_bytes(), &menu.pixels].concat()).unwrap();
        // The mouse: the same two presses on the button.
        let (origin, scale) = (menu.origin(), menu.scale());
        let click = |menu: &mut Menu| {
            menu.mouse(1, origin[0] + (POWER[0] + POWER[2] / 2.0) * scale, origin[1] + (POWER[1] + POWER[3] / 2.0) * scale, 0.0)
        };
        click(&mut menu);
        assert!(menu.quit && !menu.open);
    }

    #[test]
    fn only_live_settings_show_and_a_change_reaches_the_game() {
        let dir = std::env::temp_dir().join(format!("order-menu-test-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let script = "x order1886.py --frame-rate 60 --vsync 1 --ambient-occlusion 1 --live-controls 1".to_owned();
        let mut menu = Menu::new(script, install(), dir.join("order-settings.json"), dir.clone());
        assert!(menu.items.iter().all(|i| !["resolution", "upscaler", "ambient_occlusion", "ray_traced_ambient", "motion_blur"].contains(&i.key.as_str())));
        menu.input(action::TOGGLE, true);
        menu.draw(1920.0, 1080.0);
        assert!(menu.open && !menu.pixels.is_empty());
        // Sharpness is the first row: one step right.
        menu.input(action::RIGHT, true);
        menu.input(action::RIGHT, false);
        assert!(fs::read_to_string(dir.join("live-settings.txt")).unwrap().contains("rcas_strength 10"));
        assert!(!fs::read_to_string(dir.join("live-tuning.txt")).unwrap().contains("ambient"));
        menu.input(action::RESET, true);
        assert!(Profiles::load(&dir.join("order-settings.json")).values().is_empty());
        // Dragging the header moves the panel and is remembered.
        let (origin, scale) = (menu.origin(), menu.scale());
        let grab = (origin[0] + 40.0 * scale, origin[1] + 8.0 * scale);
        menu.mouse(1, grab.0, grab.1, 0.0);
        menu.mouse(0, 0.0, 0.0, 0.0);
        menu.mouse(2, 0.0, 0.0, 0.0);
        assert_eq!(menu.origin(), [0.0, 0.0]);
        assert!(dir.join("order-menu.json").is_file());
        // Dragging the corner resizes it, the top left staying where it was.
        menu.draw(1920.0, 1080.0);
        let (before, scale) = (menu.origin(), menu.scale());
        let corner = (before[0] + (SIZE.width - 5.0) * scale, before[1] + (SIZE.height - 5.0) * scale);
        menu.mouse(1, corner.0, corner.1, 0.0);
        menu.mouse(0, 0.0, 0.0, 0.0);
        menu.mouse(2, 0.0, 0.0, 0.0);
        assert_eq!((menu.look.size, menu.origin()), (SMALLEST, before));
        for (tab, name) in menu.tabs.clone().iter().enumerate() {
            menu.show_tab(tab);
            menu.draw(1920.0, 1080.0);
            if let Some(folder) = std::env::var_os("ORDER_MENU_PREVIEW") {
                let file = PathBuf::from(folder).join(format!("{name}-{}x{}.rgba", menu.size[0], menu.size[1]));
                fs::write(file, &menu.pixels).unwrap();
            }
        }
        // Profiles: save a copy, change it, go back to Default and delete it.
        menu.show_tab(menu.tabs.iter().position(|t| t == "Profiles").unwrap());
        menu.input(action::DOWN, true);
        menu.input(action::DOWN, false);
        menu.input(action::CONFIRM, true);
        let saved = Profiles::load(&menu.store);
        assert_eq!(saved.names(), [DEFAULT, "Profile 1", "Profile 2"]);
        menu.show_tab(0);
        menu.input(action::RIGHT, true);
        menu.input(action::RIGHT, false);
        menu.show_tab(menu.tabs.iter().position(|t| t == "Profiles").unwrap());
        menu.input(action::RESET, true);
        assert!(fs::read_to_string(dir.join("live-settings.txt")).unwrap().contains("rcas_strength 0"));
        menu.input(action::RIGHT, true);
        menu.input(action::RIGHT, false);
        menu.input(action::RIGHT, true);
        menu.input(action::RIGHT, false);
        assert!(fs::read_to_string(dir.join("live-settings.txt")).unwrap().contains("rcas_strength 10"));
        menu.input(action::DOWN, true);
        menu.input(action::DOWN, false);
        menu.input(action::DOWN, true);
        menu.input(action::DOWN, false);
        menu.input(action::CONFIRM, true);
        menu.input(action::CONFIRM, true);
        assert_eq!(Profiles::load(&menu.store).names(), [DEFAULT, "Profile 1"]);
        menu.input(action::BACK, true);
        assert!(!menu.open);
        fs::remove_dir_all(dir).unwrap();
    }
}
