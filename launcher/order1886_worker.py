#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Allowlisted JSON-lines adapter for the Go launcher and existing Order helpers."""
from __future__ import annotations

import argparse
import contextlib
import copy
import io
import json
import os
from pathlib import Path
import re
import sys
import threading
import time
import uuid

PROJECT_ROOT = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent.parent))
if str(PROJECT_ROOT) not in sys.path:
    sys.path.insert(0, str(PROJECT_ROOT))
import order1886
from launcher import order1886_common as legacy
from launcher.order1886_lang import LANGUAGES, table
from launcher.order1886_options import FIELDS, PAGES
from scripts import order1886_builds as builds
from scripts import order1886_live as live

# The tested 4K profile (engineering/runs/preview-837f238/Play-Preview.cmd): what the launcher
# starts from in an engineering workspace until the player chooses otherwise.
DEVELOPMENT_DEFAULTS = {"render_width": 3840, "output_resolution": "3840x2160",
                        "presentation_filter": "linear", "display_mode": "borderless", "frame_rate": 60,
                        "vsync": True, "show_fps": False, "anisotropy": 16, "async_shaders": False,
                        "shadow_quality": "high", "ambient_occlusion": True, "reflections": True,
                        "temporal": "dlss", "ray_traced_ambient": True, "player_paths": True,
                        "automatic_updates": False}
# Read by the launcher itself; changing one never needs the game restarted.
LAUNCHER_ONLY = frozenset(("build", "release_script", "ui_language", "automatic_updates",
                           "update_channel", "trophy_key"))
# What the Defaults and My settings profiles cover: the picture and its speed, never paths,
# the build choice or the player's bindings.
PROFILE_PAGES = frozenset(("graphics", "performance"))
PROFILE_KINDS = frozenset(("boolean", "select", "range", "number"))
MY_SETTINGS_FILE = "my-settings.json"

MAX_REQUEST = 64 * 1024
METHODS = frozenset(("state.get", "settings.set", "settings.reset", "settings.profile", "session.start", "session.stop",
                     "saves.list", "saves.backup", "saves.restore", "saves.import", "cache.clear", "mods.list",
                     "steam.add", "shortcut.create", "updates.preflight", "performance.report", "performance.live",
                     "patches.list", "patches.apply"))
FIELD_BY_KEY = {item["key"]: item for item in FIELDS}


def validate_patch(values):
    if not isinstance(values, dict) or not values:
        raise ValueError("Provide a non-empty settings object.")
    for key, value in values.items():
        item = FIELD_BY_KEY.get(key)
        if item is None:
            raise ValueError("Unknown player setting: " + str(key))
        if not item["available"]:
            raise ValueError(item["label"] + ": " + item["reason"])
        kind = item["kind"]
        if kind == "select":
            choice = next((c for c in item["choices"] if type(c["value"]) is type(value) and c["value"] == value), None)
            if choice is None or not choice["available"]:
                raise ValueError(item["label"] + ": " + (choice["reason"] if choice else "unsupported value"))
        elif kind == "dynamic":
            if not isinstance(value, str) or len(value) > 128:
                raise ValueError(item["label"] + " must be a name from the list.")
        elif kind == "range":
            if type(value) not in (int, float) or not item["minimum"] <= value <= item["maximum"]:
                raise ValueError(item["label"] + " is outside the supported range.")
        elif kind == "boolean" and type(value) is not bool:
            raise ValueError(item["label"] + " must be a boolean.")
        elif kind == "number":
            if type(value) is not int or not item["minimum"] <= value <= item["maximum"]:
                raise ValueError(item["label"] + " is outside the supported range.")
            if value % item.get("multiple", 1):
                raise ValueError(f'{item["label"]} must be a multiple of {item["multiple"]}.')
        elif kind in ("directory", "file", "text"):
            if not isinstance(value, str) or len(value) > 4096 or any(c in value for c in ("\0", "\r", "\n")):
                raise ValueError(item["label"] + " must be a valid path or text.")
            if key == "runtime" and value.strip():
                # A wrong pick used to save fine and only fail at Play (#127).
                order1886.find_runtime(value.strip())
        elif kind == "secret":
            from scripts.order1886_trophy_text import parse_key
            if not isinstance(value, str):
                raise ValueError(item["label"] + " must be text.")
            parse_key(value)
        elif kind == "order":
            order1886.mods.validate_config(Path("."), False, value)
        elif kind == "patches":
            from scripts.order1886_patches import validate_selection
            validate_selection(value)
        elif kind == "bindings":
            order1886.inputs.validate(value, item["input_kind"])


class Worker:
    def __init__(self, state: Path, installation: Path, emit=None):
        self.state = Path(state).absolute()
        self.installation = Path(installation).resolve()
        self.emit = emit or (lambda event, data: None)
        self.thread = None
        self.cancelled = threading.Event()
        self.stop_file = None
        self.busy = False
        self.logfile = None
        self.last_exit = None
        self.log_tail = []
        self._runtime_support = None
        self._state_locked = False
        # What the running session was started with: build, settings and whether it re-reads files.
        self.running = None
        self.process_id = None
        self.started_at = 0.0
        self.workspace = builds.find_workspace(self.installation)
        # Legacy helper defaults remain unchanged; explicit installation/state paths
        # support both source runs and a worker under the portable bin directory.
        legacy.ROOT = self.installation
        order1886.INSTALL_ROOT = self.installation

    @contextlib.contextmanager
    def state_lock(self):
        """Hold the player-session lock for a state write, once per nested use.

        `require_idle` only sees this worker's own sessions; the OS lock is the only thing that
        also excludes a direct-play game or another launcher. Reentrancy keeps a caller already
        inside the lock from deadlocking on a second handle.
        """
        # During our own session the backend holds the OS lock; settings are still saved.
        if self._state_locked or self.busy:
            yield
            return
        self.state.mkdir(parents=True, exist_ok=True)
        with order1886.session_lock(self.state):
            self._state_locked = True
            try:
                yield
            finally:
                self._state_locked = False

    def settings(self):
        saved = legacy.read_settings(self.state / "settings.json")
        profile = DEVELOPMENT_DEFAULTS if self.workspace is not None else {}
        values = legacy.load_launch_settings(self.state, {**profile, **saved})
        # A game folder that is gone (a moved drive) falls back to one that is there.
        if values["game_dir"] and not (self.installation / values["game_dir"]).is_dir():
            found = order1886.default_game_dir()
            if found.is_dir():
                values["game_dir"] = str(found)
        # A change made in the in-game menu lives in runtime.ini; adopt it once so both
        # surfaces agree instead of the next Play silently discarding it.
        imported = order1886.menu_settings_import(self.state, values)
        if imported:
            values.update(imported)
            with self.state_lock():
                legacy.save_settings(self.state / "settings.json", values)
        return values

    def default_settings(self):
        """The tested profile's value of every setting the two profiles cover."""
        defaults = legacy.load_launch_settings(
            self.state, dict(DEVELOPMENT_DEFAULTS) if self.workspace is not None else {})
        return {f["key"]: defaults.get(f["key"], f["default"]) for f in FIELDS
                if f["page"] in PROFILE_PAGES and f["kind"] in PROFILE_KINDS and f["available"]
                and f["key"] not in LAUNCHER_ONLY}

    def my_settings(self, defaults):
        """The saved profile, without anything this version no longer accepts."""
        saved = {}
        for key, value in legacy.read_settings(self.state / MY_SETTINGS_FILE).items():
            if key in defaults:
                try:
                    validate_patch({key: value})
                except ValueError:
                    continue
                saved[key] = value
        return saved

    def profile_patch(self, name):
        defaults = self.default_settings()
        values = self.settings()
        current = {key: values.get(key, value) for key, value in defaults.items()}
        if name == "mine":
            saved = self.my_settings(defaults)
            if not saved:
                raise ValueError("Nothing is saved as My settings yet.")
            return saved
        if name not in ("default", "save"):
            raise ValueError("Unknown settings profile.")
        # Leaving your own values for the defaults keeps them as My settings.
        if name == "save" or current != defaults:
            with self.state_lock():
                legacy.save_settings(self.state / MY_SETTINGS_FILE, current)
        return current if name == "save" else defaults

    def readback_policy_reason(self, values, policy):
        return self.native_option_reason(values, policy)

    def native_option_reason(self, values, option):
        requested = values.get("runtime", "")
        def signature(runtime):
            receipt = runtime.with_name("runtime-build.json")
            return tuple((p.stat().st_size, p.stat().st_mtime_ns)
                         for p in (runtime, receipt)) + (order1886.sha256(receipt),)
        try:
            runtime = order1886.find_runtime_path(requested or None)
            if runtime is None:
                return "Select a verified native runtime declaring support for this option first."
            stamp = signature(runtime)
            if self._runtime_support is not None:
                previous, previous_runtime, previous_stamp, reasons = self._runtime_support
                if requested == previous and runtime == previous_runtime and previous_stamp == stamp:
                    return reasons[option]
            order1886.find_runtime(runtime)
            reasons = {}
            for candidate in ("selective", "precise", "performance_capture", "htile_control",
                              "effect_toggles"):
                try:
                    if candidate == "performance_capture":
                        order1886.validate_performance_capture(runtime, True)
                    elif candidate == "htile_control":
                        order1886.validate_htile_control(runtime, True)
                    elif candidate == "effect_toggles":
                        order1886.validate_effect_toggle_support(runtime)
                    else:
                        order1886.validate_readback_policy(runtime, candidate)
                    reasons[candidate] = ""
                except ValueError as exc:
                    reasons[candidate] = str(exc)
            if signature(runtime) != stamp:
                return "Runtime files changed while checking options. Try again."
            self._runtime_support = requested, runtime, stamp, reasons
            return reasons[option]
        except (OSError, ValueError) as exc:
            return "This runtime option is unavailable: " + str(exc)

    def build_list(self):
        return builds.builds(self.installation, self.workspace)

    def selected_build(self, values, available=None):
        """The chosen build, or the first one that can be started. None outside a workspace."""
        available = self.build_list() if available is None else available
        chosen = next((b for b in available if b["id"] == values.get("build")), None)
        return chosen or next((b for b in available if not b["reason"]), None)

    def live_support(self, values, build):
        """Whether a session of this build would re-read the launcher's files."""
        if build is not None and build["id"] != builds.DEVELOPMENT:
            return build["live"]
        try:
            runtime = order1886.find_runtime(values.get("runtime") or None)
            return runtime is not None and (order1886.runtime_identity(runtime)["build"] or {}).get(
                "live_controls") is True
        except (OSError, ValueError):
            return False

    def live_keys(self, values, build):
        """The settings a change to which shows in the running (or next) session at once."""
        session = self.running if self.busy else None
        if session is not None:
            supported, build, values = session["live"], session["build"], session["values"]
        else:
            supported = self.live_support(values, build)
        if not supported:
            return frozenset()
        occlusion = values.get("ambient_occlusion", False)
        keys = set(live.LIVE_KEYS)
        # Mailbox presentation replaces the VSync choice in the runtime.
        if values.get("player_paths", False):
            keys.discard("vsync")
        release = build is not None and build["id"] != builds.DEVELOPMENT
        # A live release's script starts with occlusion on, whatever the launcher's own box says.
        if not release and not occlusion:
            keys = {key for key in keys if key != "ray_traced_ambient" and not key.startswith("ao_")}
        if build is not None and not build.get("live_reflections"):
            keys.discard("reflection_strength")
        return frozenset(keys)

    def annotate(self, fields, values, available):
        """Mark every field for the selected build and say what a running game still waits for."""
        build = self.selected_build(values, available)
        keys = self.live_keys(values, build)
        release = build is not None and build["id"] != builds.DEVELOPMENT
        shown = []
        for item in fields:
            key = item["key"]
            if item["kind"] == "dynamic":
                if not available or (key == "release_script" and not (release and build["scripts"])):
                    continue
                item["kind"] = "select"
                item["choices"] = ([{"value": b["id"], "label": b["label"] + (" — not launchable" if b["reason"] else ""),
                                     "available": not b["reason"], "reason": b["reason"]} for b in available]
                                   if key == "build" else
                                   [{"value": name, "label": name, "available": True, "reason": ""}
                                    for name in build["scripts"]])
                if key == "build" and build is not None:
                    values["build"] = build["id"]
                if key == "release_script" and values.get(key) not in build["scripts"]:
                    values[key] = self.default_script(build)
            item["applies"] = "launcher" if key in LAUNCHER_ONLY else "now" if key in keys else "restart"
            if release and key not in LAUNCHER_ONLY and key not in keys and item["page"] in (
                    "graphics", "performance", "controls"):
                item["locked"] = build["label"] + (": change the settings marked Applies now; its script fixes the greyed ones."
                                                   if keys else " starts with the settings fixed in its own script.")
            if key == "vsync" and values.get("player_paths", False):
                item["note"] = "No effect while Player performance paths is on: the runtime presents with Mailbox."
            if key == "async_shaders":
                item["note"] = "No effect with this runtime: it prepares shaders first and compiles in place."
            shown.append(item)
        waiting = []
        if self.busy and self.running is not None and not release:
            started = self.running["values"]
            waiting = [item["label"] for item in shown
                       if item["key"] not in LAUNCHER_ONLY and item["key"] not in keys
                       and values.get(item["key"]) != started.get(item["key"])]
        return shown, waiting, build

    @staticmethod
    def default_script(build):
        plain = "Play-" + build["id"] + ".cmd"
        return plain if plain in build["scripts"] else (build["scripts"] or [""])[0]

    def apply_live(self, values):
        """Rewrite the files of the running session, if it reads them."""
        session = self.running
        if not self.busy or session is None or not session["live"]:
            return
        if session["build"] is not None and session["build"]["id"] != builds.DEVELOPMENT:
            # A release keeps its script's occlusion state until the player changes the switch.
            if values.get("ray_traced_ambient") != session["values"].get("ray_traced_ambient"):
                session["switched"] = True
            live.write_files(session["state"], values, session["frame_rate"],
                             ambient=session.get("switched", False))
            return
        live.write_files(session["state"], values, session["values"].get("frame_rate", 30))

    def live_status(self):
        session = self.running if self.busy else None
        if session is None:
            return {"running": False, "frames": None, "reason": "No game is running."}
        frames = builds.frame_rate(session["state"] / "logs", self.started_at - 5)
        reason = ("" if frames else
                  "The runtime prints its frame rate only with Record performance data on (needs restart). "
                  "The in-game overlay (F9) shows it at any time.")
        return {"running": True, "frames": frames, "reason": reason}

    def snapshot(self):
        values = self.settings()
        fields = copy.deepcopy(FIELDS)
        try:
            runtime = order1886.find_runtime(values.get("runtime") or None)
            if runtime is None:
                raise ValueError("Select a verified native runtime to choose custom inputs.")
            input_catalog, input_reason = order1886.input_catalog(runtime), ""
        except (OSError, ValueError) as exc:
            input_catalog, input_reason = None, str(exc)
        for item in fields:
            if item["kind"] == "bindings":
                item["reason"] = input_reason
                if input_catalog is not None:
                    kind = item["input_kind"]
                    defaults = {row["id"]: row[kind + "_default"] for row in input_catalog["buttons"]}
                    for button in item["buttons"]:
                        button["default"] = defaults[button["id"]]
                    item["choices"] = [{"value": name, "label": name,
                                        "available": not bool(order1886.inputs.source_reason(name, kind)),
                                        "reason": order1886.inputs.source_reason(name, kind)}
                                       for name in input_catalog[kind + "_sources"]]
                    item["choices"].insert(0, {"value": order1886.inputs.UNBOUND,
                                               "label": "No digital source", "available": True, "reason": ""})
                try:
                    order1886.inputs.validate(values.get(item["key"], {}), item["input_kind"], input_catalog)
                except ValueError as exc:
                    item["reason"] = "Saved bindings need attention: " + str(exc) + " Reset this section or replace invalid inputs."
            if item["key"] == "performance_capture":
                reason = self.native_option_reason(values, "performance_capture")
                item.update(available=not bool(reason) or values.get("performance_capture") is True,
                            reason=reason)
            if item["key"] == "readbacks":
                for choice in item["choices"]:
                    if choice["value"] in ("selective", "precise"):
                        reason = self.readback_policy_reason(values, choice["value"])
                        choice.update(available=not bool(reason), reason=reason)
        game = Path(values.get("game_dir") or order1886.default_game_dir())
        if not game.is_absolute():
            game = self.installation / game
        try:
            metadata = order1886.inspect_game(game)
            experimental = order1886.editions.experimental(metadata["TITLE_ID"])
            readiness = {"ready": True, "metadata": metadata, "experimental": experimental,
                         "message": "Game files found (experimental edition)" if experimental else "Game files found"}
        except (OSError, ValueError) as exc:
            readiness = {"ready": False, "message": str(exc), "metadata": {}, "experimental": False}
        from scripts import order1886_trophy_history
        trophy_error = ""
        try:
            trophies = order1886_trophy_history.read(
                self.state, readiness["metadata"].get("TITLE_ID", order1886.TITLE_ID))
        except (OSError, ValueError) as exc:
            trophies, trophy_error = [], str(exc)
        trophy_catalog, trophy_catalog_error = [], ""
        if readiness["ready"]:
            earned = {row["id"] for row in trophies}
            try:
                trophy_catalog = order1886_trophy_history.catalog(game, earned)
            except (OSError, ValueError) as exc:
                trophy_catalog_error = "Installed achievement artwork is unavailable: " + str(exc)
            # Names and descriptions come from the player's own game, decrypted with the trophy
            # key they entered (shadPS4's method). Hidden trophies stay secret until earned.
            try:
                language = order1886.SYSTEM_LANGUAGES.get(values.get("ui_language", "en"), 1)
                text = order1886_trophy_history.catalog_text(game, values.get("trophy_key", ""), language)
            except (OSError, ValueError, ImportError) as exc:
                text, trophy_catalog_error = {}, "Trophy names are unavailable: " + str(exc)
            for row in trophy_catalog:
                info = text.get(row["id"])
                if info:
                    secret = info["hidden"] and row["id"] not in earned
                    row.update(grade=info["grade"], hidden=info["hidden"],
                               name="" if secret else info["name"], detail="" if secret else info["detail"])
        else:
            trophy_catalog_error = "Select a valid game folder to show installed achievement artwork."
        available = self.build_list()
        fields, waiting, build = self.annotate(fields, values, available)
        return {"version": 1, "settings": values, "fields": fields, "pages": PAGES,
                "trophies": trophies, "trophy_error": trophy_error,
                "trophy_catalog": trophy_catalog, "trophy_catalog_error": trophy_catalog_error,
                "languages": LANGUAGES, "translations": table(values.get("ui_language", "en")),
                "game": readiness, "state_dir": str(self.state), "installation": str(self.installation),
                "builds": available, "build": build, "restart_needed": waiting,
                "ao_presets": {name: live.preset_values(name) for name in live.AO_PRESETS},
                "defaults": self.default_settings(),
                "my_settings": self.my_settings(self.default_settings()),
                "busy": self.busy, "logfile": str(self.logfile) if self.logfile else "",
                "last_exit": self.last_exit, "logs": self.log_tail[-100:],
                "timing": self.timing(values),
                "patches": self.patch_catalogue(values),
                "backups": order1886.save_backup.list_backups(self.state),
                "saves_dir": str(self.state / "savedata"),
                "acceptance": "Development preview — gold gameplay and provider qualification remain open."}

    def patch_catalogue(self, values):
        """Catalogue rows the launcher shows: the built-ins point at their own settings."""
        from scripts.order1886_patches import BUILTIN_IDS, RECIPES, identity_error
        try:
            metadata = order1886.inspect_game(Path(values.get("game_dir") or "."))
        except (OSError, ValueError):
            metadata = None
        rows = []
        for item in RECIPES:
            builtin = item["id"] in BUILTIN_IDS
            if builtin:
                reason = "Configured by the game frame rate or framing setting, not by a patch selection."
            elif metadata is None:
                reason = "Select a valid game folder to check this recipe."
            else:
                reason = identity_error(item, metadata) or ""
            rows.append({"id": item["id"], "title": item["title"],
                         "description": item["description"], "builtin": builtin,
                         "available": not reason and not builtin, "reason": reason,
                         "warning": item.get("warning", "")})
        return rows
    def timing(self, values):
        """Report engine rate, presentation cadence, host cap and VSync as resolved."""
        try:
            return order1886.timing_profile(values)
        except ValueError as exc:
            return {"error": str(exc)}

    def game_folder(self):
        """The selected game folder, resolved the way every other worker path is."""
        game = Path(self.settings().get("game_dir") or order1886.default_game_dir())
        return (game if game.is_absolute() else self.installation / game).resolve()

    def guest_executable(self, game):
        """The selected executable's bytes and metadata, or a reason they are unavailable."""
        try:
            metadata = order1886.inspect_game(game)
            executable = (game / "eboot.bin").read_bytes()
        except (OSError, ValueError) as exc:
            return {}, b"", str(exc)
        return metadata, executable, ""

    def list_patches(self):
        """Every version-checked recipe with its applicability; reads, never writes."""
        from scripts import order1886_patches as catalogue
        game = self.game_folder()
        metadata, executable, problem = self.guest_executable(game)
        recipes = ([catalogue.describe(item, problem) for item in catalogue.RECIPES] if problem
                   else catalogue.catalogue(executable, metadata))
        return {"recipes": recipes, "game": {"ready": not problem, "folder": str(game),
                                             "message": problem or "Game files found",
                                             "metadata": metadata}}

    def apply_patch(self, params):
        """Derive a patched copy of the selected executable; the game folder is only read."""
        self.confirm(params)
        from scripts import order1886_patches as recipes
        identifier = params.get("id")
        if not isinstance(identifier, str):
            raise ValueError("Provide the id of a patch recipe to apply.")
        recipe = recipes.recipe(identifier)
        self.safe_state()
        game = self.game_folder()
        metadata, executable, problem = self.guest_executable(game)
        if problem:
            raise ValueError(problem)
        destination = (self.state / "patched" / (recipe["id"] + ".bin")).resolve()
        if destination == game or game in destination.parents:
            raise ValueError("A derived patch image belongs outside the selected game folder.")
        with self.state_lock():
            return recipes.apply_recipe_bytes(recipe, recipes.decode(recipe, executable),
                                              destination, metadata)

    def require_idle(self):
        if self.busy:
            raise ValueError("Stop the current session before changing settings or player data.")

    def confirm(self, params):
        if params.get("confirmed") is not True:
            raise ValueError("This operation requires explicit confirmation.")

    def safe_state(self):
        game = Path(self.settings()["game_dir"])
        game = (game if game.is_absolute() else self.installation / game).resolve()
        state = self.state.resolve()
        if state == game or game in state.parents:
            raise ValueError("Launcher state must be outside the selected game folder.")

    def restore(self, name):
        self.safe_state()
        self.state.mkdir(parents=True, exist_ok=True)
        with order1886.session_lock(self.state):
            return order1886.save_backup.restore(self.state, name)

    def put(self, event):
        kind, data = event
        if kind == "line":
            if len(data) > 2048:
                data = data[:2048] + "\n[Full output is retained in the session log.]\n"
            self.log_tail.append(data)
            self.log_tail = self.log_tail[-200:]
        elif kind == "started":
            self.process_id = data
        elif kind == "done":
            self.last_exit = data[0]
            self.busy = False
            self.running = None
            self.process_id = None
        self.emit(kind, data)

    def start(self, params):
        self.require_idle()
        mode = params.get("mode", "play")
        if mode not in ("play", "verify", "prepare"):
            raise ValueError("Unsupported session mode.")
        backup = params.get("backup", "")
        if backup:
            if mode != "play":
                raise ValueError("Restore-on-Play is only available for a play session.")
            self.confirm(params)
        values = self.settings()
        validate_patch({key: value for key, value in values.items()
                        if key in FIELD_BY_KEY and FIELD_BY_KEY[key]["available"]})
        self.safe_state()
        build = self.selected_build(values)
        if build is not None and build["reason"]:
            raise ValueError(build["label"] + ": " + build["reason"])
        if build is not None and build["id"] != builds.DEVELOPMENT:
            if mode != "play" or backup:
                raise ValueError("A release is only played. Choose the Development build for this.")
            return self.start_release(values, build)
        if mode == "play":
            legacy.validate_launch_game(Path(values["game_dir"]), values)
        else:
            order1886.inspect_game(values["game_dir"])
        token = uuid.uuid4().hex
        stop = self.state / ("stop-" + token)
        command = legacy.backend_command(values, mode="play" if mode == "prepare" else mode,
                                         state=self.state, stop_file=stop)
        if mode == "prepare":
            command.append("--prepare-only")
        supported = mode == "play" and self.live_support(values, build)
        if backup:
            self.restore(backup)
        self.state.mkdir(parents=True, exist_ok=True)
        if supported:
            live.write_files(self.state, values, values.get("frame_rate", 30))
            command += ["--live-controls", "1"]
        self.running = {"build": build, "values": dict(values), "live": supported, "state": self.state}
        return self.launch(command, stop, mode, self.installation)

    def start_release(self, values, build):
        """Run the release's own script; only its state folder receives the live files."""
        script = values.get("release_script")
        if script not in build["scripts"]:
            script = self.default_script(build)
        folder = Path(build["folder"])
        state = Path(build["state"]) if build["state"] else self.state
        self.state.mkdir(parents=True, exist_ok=True)
        environment = None
        supported = build["live"] and state.is_dir()
        engine_fps = 0
        if supported:
            # The script's own rate: the launcher's frame cap can only throttle below it.
            found = re.search(r"--frame-rate (\d+)", (folder / script).read_text(errors="replace"))
            engine_fps = int(found.group(1)) if found else 30
            live.write_files(state, values, engine_fps, ambient=False)
            environment = {**os.environ, "ORDER1886_RT_TUNING": str(state / live.TUNING_FILE),
                           "ORDER1886_LIVE_SETTINGS": str(state / live.SETTINGS_FILE)}
        self.running = {"build": build, "values": dict(values), "live": supported, "state": state,
                        "frame_rate": engine_fps}
        command = [os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", str(folder / script)]
        return self.launch(command, self.state / ("stop-" + uuid.uuid4().hex), "play", folder, environment)

    def launch(self, command, stop, mode, cwd, environment=None):
        self.stop_file = stop
        self.logfile = self.state / ("launcher-" + time.strftime("%Y%m%d-%H%M%S") + "-" + uuid.uuid4().hex[:8] + ".log")
        self.cancelled = threading.Event()
        self.busy = True
        self.last_exit = None
        self.process_id = None
        self.started_at = time.time()
        self.thread = threading.Thread(target=legacy.session_worker,
            args=(command, self.logfile, self, self.cancelled, stop, mode, cwd, environment), daemon=True)
        self.thread.start()
        return {"started": True, "logfile": str(self.logfile)}

    def report(self, params):
        """Summarize this state's newest frame traces. Read-only, and it decides nothing."""
        from scripts import order1886_perf_report as perf
        count = params.get("count", 1)
        if type(count) is not int or not 1 <= count <= perf.MAX_TRACES:
            raise ValueError("A performance report reads between 1 and %d recordings at a time."
                             % perf.MAX_TRACES)
        logs = self.state / "logs"
        paths = sorted(logs.glob("performance-*.csv"),
                       key=lambda path: path.stat().st_mtime_ns, reverse=True)
        if not paths:
            raise ValueError("No performance recording found: %s holds no performance-*.csv. "
                             "Turn on System > Record performance data, play the scene, and quit the "
                             "game normally so the trace is closed." % logs)
        return perf.summarize(paths[:count])

    def dispatch(self, method, params):
        if method not in METHODS:
            raise ValueError("Unknown worker method.")
        if not isinstance(params, dict):
            raise ValueError("Request params must be an object.")
        if method == "state.get":
            return self.snapshot()
        if method == "performance.report":
            return self.report(params)
        if method == "session.start":
            return self.start(params)
        if method == "performance.live":
            return self.live_status()
        if method == "session.stop" and self.busy and self.running is not None and (
                (self.running["build"] or {}).get("id", builds.DEVELOPMENT) != builds.DEVELOPMENT):
            # A release script takes no stop file: close the game window it opened.
            found = builds.runtime_processes(self.process_id) if self.process_id else []
            if not [pid for pid in found if order1886.request_runtime_close(pid)]:
                raise ValueError("The release is still starting. Stop it again once the game window is open.")
            return {"stopping": True}
        if method == "session.stop":
            self.cancelled.set()
            if self.busy and self.stop_file is not None:
                self.stop_file.touch()
            return {"stopping": self.busy}
        if method == "saves.list":
            return order1886.save_backup.list_backups(self.state)
        if method == "mods.list":
            values = self.settings()
            return order1886.mods.discover(order1886.mods.resolve_root(values.get("mods_dir", ""), self.installation))
        if method == "patches.list":
            return self.list_patches()
        if method not in ("settings.set", "settings.profile"):
            self.require_idle()
        if method == "patches.apply":
            return self.apply_patch(params)
        if method == "updates.preflight":
            self.safe_state()
            self.state.mkdir(parents=True, exist_ok=True)
            # The helper must reacquire and hold this lock across replacement.
            with order1886.session_lock(self.state):
                return {"ready": True}
        if method in ("settings.set", "settings.reset", "settings.profile"):
            patch = (self.profile_patch(params.get("name")) if method == "settings.profile"
                     else params.get("values"))
            if method == "settings.reset":
                page = params.get("page")
                if page not in {p["id"] for p in PAGES}:
                    raise ValueError("Unknown settings page.")
                defaults = legacy.load_launch_settings(
                    self.state, dict(DEVELOPMENT_DEFAULTS) if self.workspace is not None else {})
                patch = {f["key"]: defaults.get(f["key"], f["default"]) for f in FIELDS
                         if f["page"] == page and f["available"]}
            validate_patch(patch)
            values = {**self.settings(), **patch}
            mapping_keys = {kind + '_bindings' for kind in ('keyboard', 'controller')}
            if mapping_keys & patch.keys() or 'runtime' in patch:
                selected = {key: values.get(key, {}) for key in mapping_keys
                            if key in patch or 'runtime' in patch}
                runtime = order1886.find_runtime(values.get('runtime') or None) if any(selected.values()) else None
                order1886.validate_input_settings(runtime, selected)
            if ({"runtime", "readbacks"} & patch.keys() and
                    values.get("readbacks") in ("selective", "precise")):
                reason = self.readback_policy_reason(values, values["readbacks"])
                if reason:
                    raise ValueError(reason)
            if ({"runtime", "performance_capture"} & patch.keys() and
                    values.get("performance_capture")):
                reason = self.native_option_reason(values, "performance_capture")
                if reason:
                    raise ValueError(reason)
            if ({"runtime", "htile_unqualified"} & patch.keys() and
                    values.get("htile_unqualified")):
                reason = self.native_option_reason(values, "htile_control")
                if reason:
                    raise ValueError(reason)
            if ({"runtime", "synchronous_recording", "texture_update_locking"} & patch.keys() and
                    (values.get("synchronous_recording") or values.get("texture_update_locking"))):
                reason = self.native_option_reason(values, "effect_toggles")
                if reason:
                    raise ValueError(reason)
            order1886.mods.validate_config(order1886.mods.resolve_root(values.get("mods_dir", ""), self.installation),
                                          values.get("mods_enabled", False), values.get("mod_order", []))
            with self.state_lock():
                legacy.save_settings(self.state / "settings.json", values)
            self.apply_live(values)
            return self.snapshot()
        if method == "saves.restore":
            self.confirm(params)
            self.restore(params.get("name", ""))
        elif method == "saves.import":
            self.confirm(params)
            self.safe_state()
            source = params.get("path")
            if not isinstance(source, str) or not source:
                raise ValueError("Choose the folder that holds the saves to import.")
            self.state.mkdir(parents=True, exist_ok=True)
            with order1886.session_lock(self.state):
                order1886.save_backup.import_saves(self.state, source)
        elif method == "saves.backup":
            self.safe_state()
            self.state.mkdir(parents=True, exist_ok=True)
            with order1886.session_lock(self.state):
                if order1886.save_backup.backup(self.state) is None:
                    raise ValueError("No saves yet. Start a game and create a save first.")
        elif method == "cache.clear":
            self.confirm(params)
            self.safe_state()
            from scripts.order1886_cache import clear_shader_cache
            clear_shader_cache(self.state)
        elif method == "steam.add":
            from scripts.order1886_steam import add_to_steam
            return {"path": str(add_to_steam(self.installation, state=self.state))}
        elif method == "shortcut.create":
            return {"path": str(legacy.create_desktop_shortcut(self.installation))}
        return self.snapshot()

    def close(self):
        if self.busy:
            try:
                self.dispatch("session.stop", {})
            except ValueError:
                return  # A release that has no window yet keeps running.
            if self.thread:
                self.thread.join(timeout=15)


def serve(worker, source, output):
    lock = threading.Lock()

    def send(value):
        with lock:
            output.write(json.dumps(value, ensure_ascii=False, allow_nan=False) + "\n")
            output.flush()

    worker.emit = lambda event, data: send({"version": 1, "event": event, "data": data})
    try:
        while True:
            line = source.readline(MAX_REQUEST + 2)
            if not line:
                break
            request_id = None
            try:
                if len(line.encode("utf-8")) > MAX_REQUEST:
                    if not line.endswith("\n"):
                        while True:
                            tail = source.readline(MAX_REQUEST + 2)
                            if not tail or tail.endswith("\n"):
                                break
                    raise ValueError("Worker request exceeds 64 KiB.")
                request = json.loads(line)
                if not isinstance(request, dict):
                    raise ValueError("Request must be an object.")
                request_id = request.get("id")
                if (type(request_id) not in (str, int) or type(request.get("version")) is not int
                        or request["version"] != 1):
                    raise ValueError("Require protocol version 1 and a string or integer id.")
                result = worker.dispatch(request.get("method"), request.get("params", {}))
                send({"version": 1, "id": request_id, "result": result})
            except (ValueError, TypeError, OSError, RuntimeError) as exc:
                send({"version": 1, "id": request_id, "error": {"message": str(exc)}})
            except Exception as exc:  # noqa: BLE001 - a bug in one method must not end the session
                # Anything else is a defect inside a method. Answering with an error keeps the
                # launcher usable and its session stoppable; exiting here would look like a
                # lost worker while the game may still be running.
                import traceback
                traceback.print_exc()
                send({"version": 1, "id": request_id,
                      "error": {"message": f"{type(exc).__name__}: {exc}"}})
    finally:
        worker.close()


def frozen_installation_root(executable):
    """The package folder of a frozen worker: bin/order1886-worker.exe on Windows, and on Linux
    PyInstaller's one-directory bin/order1886-worker/order1886-worker (launcher-go pkgpath.Worker)."""
    folder = executable.parent
    return folder.parent.parent if folder.name == "order1886-worker" else folder.parent


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if args and args[0] == "--run-backend":
        if getattr(sys, "frozen", False):
            order1886.INSTALL_ROOT = frozen_installation_root(Path(sys.executable).resolve())
        return order1886.main(args[1:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--state-dir", type=Path, required=True)
    parser.add_argument("--installation-root", type=Path, default=PROJECT_ROOT)
    options = parser.parse_args(args)
    if sys.stdout is None or sys.stdin is None:
        raise RuntimeError("The worker needs dedicated protocol pipes.")
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stdin.reconfigure(encoding="utf-8")
    serve(Worker(options.state_dir, options.installation_root), sys.stdin, sys.stdout)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

