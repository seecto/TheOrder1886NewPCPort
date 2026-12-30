# SPDX-License-Identifier: GPL-2.0-or-later
"""The Order: 1886 launch path using the repository's native PS4 loader.

Prepared images contain PS4 code; optional timing changes are hash-bound derived patches.
State and configuration belong to this title.
An import audit or a successful process exit is never treated as gameplay proof.
"""
from __future__ import annotations

import argparse
import contextlib
import datetime as dt
import functools
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
INSTALL_ROOT = Path(sys.executable).resolve().parent if getattr(sys, 'frozen', False) else ROOT
STATE = ROOT / 'settings' / 'port'
GAMEDATA = ROOT / 'gamedata'  # saves, trophies and the prepared game files
sys.path.insert(0, str(ROOT / 'bin' / '_internal' / 'pylib'))
SCRIPTS = ROOT / 'scripts'
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))
import prepare
import link_modules
import save_backup
import order1886_scene as scene
import order1886_frame_rate as timing
import order1886_display as display
import order1886_resolution as resolution
import order1886_shadows as shadows
import order1886_post_effects as post_effects
import order1886_mods as mods
import order1886_input as inputs
import order1886_patches as patch_catalogue
import order1886_editions as editions
import order1886_prompts as prompts
import order1886_live as live
import guest_memory

TITLE_ID = editions.VERIFIED_TITLE_ID  # the default folder name; every edition is accepted
RUNTIME_ABI = 'order1886-native-1'
SHADER_CACHE_ABI = 'native-ps4-v1'
# OrbisSystemParamLanguage: pt is Brazilian Portuguese; zh is Simplified Chinese.
SYSTEM_LANGUAGES = {'en': 1, 'ru': 8, 'ar': 21, 'es': 3, 'pt': 17, 'fr': 2,
                    'de': 4, 'it': 5, 'pl': 16, 'tr': 19, 'zh': 11, 'ja': 0, 'ko': 9}
REQUIRED_FILES = ('eboot.bin', 'sce_sys/param.sfo', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx')


def emit_status(message, *, error=False, fallback=None):
    """A detached console must not replace the runtime's result or its diagnostics."""
    primary, secondary = ('stderr', 'stdout') if error else ('stdout', 'stderr')
    failed = False
    for name in (primary, secondary):
        stream = getattr(sys, name)
        if stream is None:
            failed = True
            continue
        try:
            print(message, file=stream, flush=True)
            if not failed:
                return
            break
        except (OSError, ValueError):
            # Retire the dead stream so Python's final flush cannot change exit 0/23 to 120.
            failed = True
            for other in ('stdout', 'stderr'):
                if getattr(sys, other) is stream:
                    setattr(sys, other, None)
            if hasattr(stream, 'close'):
                try:
                    stream.close()
                except (OSError, ValueError):
                    pass
    if failed and fallback is not None:
        if hasattr(fallback, 'write'):
            fallback.write(message + '\n')
            fallback.flush()
        else:
            path = Path(fallback)
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open('a', encoding='utf-8') as log:
                log.write(message + '\n')


def save_dir():
    return Path(os.environ.get('ORDER1886_SAVE_DIR') or GAMEDATA).resolve()


def default_game_dir():
    return ROOT / 'TheOrder1886PKG' / TITLE_ID


def inspect_game(game):
    game = Path(game).expanduser().resolve()
    for name in REQUIRED_FILES:
        file = game / name
        if not file.is_file() or file.stat().st_size == 0:
            raise ValueError(f'Missing or empty game file: {file}')
    metadata = prepare.load_sfo(game / 'sce_sys/param.sfo')
    if not editions.supported(metadata.get('TITLE_ID')):
        raise ValueError(f'Expected The Order: 1886 ({", ".join(editions.TITLE_IDS)}), '
                         f'found {metadata.get("TITLE_ID", "unknown title")}')
    if not (game / '_data').is_dir() or not (game / 'archivemap.bin').is_file():
        raise ValueError('The Order game content is incomplete: _data and archivemap.bin are required.')
    return metadata


def find_runtime_path(explicit=None):
    """Locate the selected executable; identity verification belongs to find_runtime."""
    if explicit:
        path = Path(explicit).expanduser().resolve()
        if not path.is_file():
            raise ValueError(f'Runtime executable not found: {path}')
        return path
    name = 'order1886-runtime.exe' if os.name == 'nt' else 'order1886-runtime'
    bases = (INSTALL_ROOT,) if getattr(sys, 'frozen', False) else tuple(dict.fromkeys((INSTALL_ROOT, ROOT)))
    candidates = [base / folder / name for base in bases
                  for folder in ('bin', 'out')]
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()
    return None


def find_runtime(explicit=None):
    path = find_runtime_path(explicit)
    if path is None:
        return None
    build = runtime_identity(path)['build']
    if not build or build.get('game_profile') != 'order1886' or build.get('runtime_abi') != RUNTIME_ABI:
        raise ValueError(f'{path.name} is not a verified Order runtime: {runtime_rejection(path, build)} '
                         "Clear System > Runtime executable to use the installation's runtime.")
    return path


def runtime_rejection(path, build):
    """Why find_runtime refused path, in words a player can act on."""
    if path.stem.lower().startswith('order1886-worker'):
        return "it is the launcher's helper program, not the game runtime (order1886-runtime.exe)."
    sidecar = path.with_name('runtime-build.json')
    if not sidecar.is_file():
        return f'{sidecar.name} is missing beside it; the runtime and its build record must stay together.'
    if not build:
        return f'it does not match the {sidecar.name} beside it (files from different builds or a modified file); reinstall the package.'
    return f'it was built for {build.get("game_profile")!r} / {build.get("runtime_abi")!r}, not this launcher ({RUNTIME_ABI}).'


def sha256(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


@functools.lru_cache(maxsize=4)
def _runtime_sha256(path, size, mtime_ns, file_id):
    return sha256(path)


def runtime_identity(runtime):
    runtime = Path(runtime).resolve()
    # The launcher polls state.get, which identifies the 129 MB runtime each time;
    # rehash only when the file is replaced or rewritten.
    status = runtime.stat()
    digest = _runtime_sha256(str(runtime), status.st_size, status.st_mtime_ns, status.st_ino)
    try:
        build = json.loads(runtime.with_name('runtime-build.json').read_text(encoding='utf-8'))
        if not isinstance(build, dict) or build.get('runtime_sha256') != digest:
            build = None
    except (OSError, ValueError):
        build = None
    return {'runtime': str(runtime), 'runtime_sha256': digest, 'build': build}


def write_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + '.tmp')
    temporary.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    temporary.replace(path)


def prepare_game(game, out, frame_rate=30, aspect_ratio='original', patches=(), disabled_effects=(),
                 render_width=resolution.NATIVE_WIDTH, scene_access=False, shadow_quality='original',
                 msaa=resolution.RETAIL_MSAA):
    game, out = Path(game).resolve(), Path(out).resolve()
    metadata = inspect_game(game)
    scene_source = scene.verify_source(game / "eboot.bin", metadata) if scene_access else None
    # Prevent accidental writes to the extracted game, even with custom CLI arguments.
    if out == game or game in out.parents:
        raise ValueError('Prepared images must be stored outside the game folder.')
    # Refuse an unusable selection before any work: a recipe is bound to this build.
    selected_patches = patch_catalogue.select(patches, metadata)
    profile = timing.validate_source(game / 'eboot.bin', frame_rate, metadata)
    display_profile = display.validate_source(game / 'eboot.bin', aspect_ratio, metadata)
    effects_profile = post_effects.validate_source(game / 'eboot.bin', disabled_effects, metadata)
    resolution_profile = resolution.validate_source(game / 'eboot.bin', render_width, metadata, aspect_ratio, msaa)
    shadow_profile = shadows.validate_source(game / 'eboot.bin', shadow_quality, metadata, render_width, aspect_ratio, msaa)
    fingerprint = {name: sha256(game / name) for name in REQUIRED_FILES}
    for name in ('prepare.py', 'link_modules.py', 'link_libc.py', 'order1886_frame_rate.py', 'order1886_display.py',
                 'order1886_post_effects.py', 'order1886_editions.py', 'order1886_resolution.py', 'order1886_shadows.py'):
        fingerprint['tool/' + name] = sha256(SCRIPTS / name)
    fingerprint.update(scene_access=scene_access, scene_recipe=sha256(SCRIPTS / "order1886_scene.py"), frame_rate=profile['engine_fps'], host_fps_limit=profile['host_fps_limit'],
                       frame_rate_recipe_sha256=profile['recipe_sha256'], runtime_abi=RUNTIME_ABI,
                       preparation_schema=3, aspect_ratio=aspect_ratio,
                       display_recipe_sha256=display_profile['recipe_sha256'],
                       disabled_effects=effects_profile['disabled'],
                       post_effects_recipe_sha256=effects_profile['recipe_sha256'],
                       resolution_recipe_sha256=resolution_profile['recipe_sha256'],
                       shadow_recipe_sha256=shadow_profile['recipe_sha256'],
                       patches=patch_catalogue.patch_fingerprint(selected_patches))
    manifest = out / 'prepared.json'
    try:
        previous = json.loads(manifest.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        previous = {}
    image = out / 'boot-linked.bin'
    if (previous.get('inputs') == fingerprint and previous.get('game') == str(game)
            and image.is_file() and previous.get('image_sha256') == sha256(image)
            and (frame_rate == 30 or previous.get('frame_rate_profile', {}).get('applied') is True)
            and (aspect_ratio == 'original' or previous.get('display_profile', {}).get('applied') is True)
            and (not effects_profile['disabled'] or previous.get('post_effects_profile', {}).get('applied') is True)
            and (resolution.is_original(render_width, msaa)
                 or previous.get('resolution_profile', {}).get('applied') is True)
            and (shadow_quality == 'original' or previous.get('shadow_profile', {}).get('applied') is True)):
        emit_status('Prepared image verified; reusing cached image.', fallback=out.parent / 'logs/backend.log')
        return previous
    out.mkdir(parents=True, exist_ok=True)
    # Invalidate before writing, so interrupted preparation cannot reuse a partial image.
    manifest.unlink(missing_ok=True)
    prepare.prepare(game, out)
    profile = timing.apply_prepared(out / 'boot.bin', profile)
    display_profile = display.apply_prepared(out / 'boot.bin', display_profile)
    effects_profile = post_effects.apply_prepared(out / 'boot.bin', effects_profile)
    resolution_profile = resolution.apply_prepared(out / 'boot.bin', resolution_profile)
    shadow_profile = shadows.apply_prepared(out / 'boot.bin', shadow_profile)
    # Catalogued recipes edit the derived image, never the guest executable; the fingerprint
    # already binds that image to the eboot.bin hash it was produced from.
    applied_patches = patch_catalogue.apply_to_prepared(out / 'boot.bin', selected_patches, metadata)
    scene_profile = scene.apply_prepared(out / "boot.bin", scene_source) if scene_access else {"enabled": False}
    link_modules.link(game, out)
    result = {'scene_access': scene_profile, 'game': str(game), 'title_id': metadata['TITLE_ID'], 'inputs': fingerprint,
              'frame_rate_profile': profile,
              'display_profile': display_profile,
              'post_effects_profile': effects_profile,
              'resolution_profile': resolution_profile,
              'shadow_profile': shadow_profile,
              'catalogue_patches': applied_patches,
              'image_sha256': sha256(image), 'status': 'prepared; gameplay unverified'}
    write_json(manifest, result)
    return result


def validate_readback_policy(runtime, policy):
    if policy not in ('relaxed', 'selective', 'precise'):
        raise ValueError('GPU readback policy must be relaxed, selective or precise')
    if policy in ('selective', 'precise'):
        build = runtime_identity(runtime)['build'] or {}
        policies = build.get('readback_policies', [])
        if not isinstance(policies, list) or policy not in policies:
            raise ValueError(f'{policy.title()} readbacks require a matching native runtime build declaring {policy} support. Rebuild or select a newer runtime.')


def validate_performance_capture(runtime, enabled):
    if type(enabled) not in (bool, int) or enabled not in (False, True):
        raise ValueError('Performance recording must be on or off')
    if enabled and (runtime_identity(runtime).get('build') or {}).get('performance_capture') is not True:
        raise ValueError('Performance recording requires a matching native runtime declaring capture support. Rebuild or select a newer runtime.')


def validate_htile_control(runtime, enabled):
    if type(enabled) not in (bool, int) or enabled not in (False, True):
        raise ValueError('HTILE control must be on or off')
    if enabled and (runtime_identity(runtime).get('build') or {}).get('htile_control') is not True:
        raise ValueError('HTILE control requires a matching native runtime declaring it. Rebuild or select a newer runtime.')


# Live runtime switches. The runtime re-reads the decimal mask in the file named by
# ORDER1886_TOGGLE_FILE every 250 ms (src/runtime_memory.c) and switches off the
# optimization each set bit names (gpu/shim/ps4_toggles.h). Only bits the Order renderer
# still acts on are offered here: SceneHalfRes and the TAA bits are declared in that
# header but read nowhere, and SceneMipBias only scales TemporalUpscaler::SceneMipBias(),
# which the Order baseline returns as 0 (order1886_render_baseline.h). Delivering those
# would offer a control nothing honours.
EFFECT_TOGGLES = {
    # Player setting: (mask bit the runtime reads, label used in refusals). The enum mixes
    # the two spellings, so take the values from it rather than from a bit index:
    # ThreadedRecording is 16 (1 << 4) and UpdateImageFastPath is 1 << 30.
    'synchronous_recording': (1 << 4, 'Synchronous command recording'),  # Ps4Toggle::ThreadedRecording
    'texture_update_locking': (1 << 30, 'Locked texture update checks'),  # Ps4Toggle::UpdateImageFastPath
}
EFFECT_TOGGLE_FILE = 'effect-toggles.txt'


def validate_effect_toggle_support(runtime):
    """The selected runtime must declare that it reads the live toggle file it is given."""
    if (runtime_identity(runtime).get('build') or {}).get('effect_toggles') is not True:
        raise ValueError('Effect toggles require a matching native runtime declaring the live '
                         'toggle file. Rebuild or select a newer runtime.')


def validate_effect_toggles(runtime, toggles):
    """Refuse anything but real booleans, and refuse enabling on an undeclaring runtime."""
    if not isinstance(toggles, dict) or set(toggles) - set(EFFECT_TOGGLES):
        raise ValueError('Unknown effect toggle')
    mask = 0
    for name, (bit, label) in EFFECT_TOGGLES.items():
        value = toggles.get(name, False)
        if type(value) is not bool:
            raise ValueError(f'{label} must be on or off')
        if value:
            mask |= bit
    if mask:
        validate_effect_toggle_support(runtime)
    return mask


def effect_toggle_mask(runtime, settings):
    """Resolve the requested switches to the runtime's own mask."""
    return validate_effect_toggles(runtime, {name: settings.get(name, False)
                                             for name in EFFECT_TOGGLES})


def effect_toggle_environment(user, mask):
    """Deliver the mask through the file the runtime already re-reads, and nothing else."""
    path = Path(user) / EFFECT_TOGGLE_FILE
    if not mask:
        # An all-off launch is the existing launch path: no file, so no watcher starts.
        path.unlink(missing_ok=True)
        return {}
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(f'{mask}\n', encoding='utf-8')
    return {'ORDER1886_TOGGLE_FILE': str(path)}


def live_control_environment(runtime, user, enabled):
    """The files a running game re-reads; the launcher that asks for them writes them."""
    if type(enabled) not in (bool, int) or enabled not in (0, 1):
        raise ValueError('Live controls must be 0 or 1')
    if not enabled:
        return {}
    if (runtime_identity(runtime).get('build') or {}).get('live_controls') is not True:
        raise ValueError('Live controls require a matching native runtime declaring them. '
                         'Rebuild or select a newer runtime.')
    return {'ORDER1886_RT_TUNING': str(Path(user) / live.TUNING_FILE),
            'ORDER1886_LIVE_SETTINGS': str(Path(user) / live.SETTINGS_FILE)}


def validate_in_game_menu(enabled):
    """The in-game menu stays opt-in: it is unqualified for gameplay on this title."""
    if type(enabled) is not bool:
        raise ValueError('The in-game menu must be on or off')
    return enabled


def validate_fps_cap(settings):
    """Presentation cap only: it can throttle the present thread, never the engine."""
    value = settings.get('fps_cap', 120)
    if type(value) is not int or not 30 <= value <= 240:
        raise ValueError('Presentation frame cap must be a whole number from 30 to 240')
    return value


def timing_profile(settings):
    """Resolve engine rate, presentation cadence, host cap and VSync for diagnostics."""
    engine = timing.validate_frame_rate(settings.get('frame_rate', 30))
    cap = validate_fps_cap(settings)
    # The cap only ever throttles: the engine rate wins while it is the lower value,
    # so the shipped default of 120 leaves pacing exactly as it was.
    limit = cap if engine == 0 else min(engine, cap)
    return {'engine_fps': engine, 'fps_cap': cap, 'fps_limit': limit,
            'vblank_hz': 60, 'vsync': bool(settings.get('vsync', True))}


# Diagnostic switches that change no game behaviour; everything else ORDER1886_* is
# set from the player's settings only.
DIAGNOSTIC_ENVIRONMENT = frozenset({'ORDER1886_DIAG_RESOURCE_SHARPS', 'ORDER1886_FATAL_DUMP',
                                    'ORDER1886_GPU_LOG', 'ORDER1886_PERF_DIAG',
                                    # Raw upscaler inputs and outputs, on a trigger file.
                                    'ORDER1886_RESOLVE_DUMP',
                                    # The film pass before and after neural rendering, likewise.
                                    'ORDER1886_NR_DUMP',
                                    # Back buffers and the generated frame on a trigger file, and
                                    # NGX's own log.
                                    'ORDER1886_FG_DUMP', 'ORDER1886_FG_STATS', 'ORDER1886_NGX_LOG',
                                    # The picture without the interface, made for frame dumps.
                                    'ORDER1886_UI_SPLIT',
                                    # The presented frame on a trigger file, and the per-frame pass census.
                                    'ORDER1886_FRAME_DUMP_TRIGGER', 'ORDER1886_DUMP_DIR', 'ORDER1886_FRAME_AUDIT',
                                    # Guest and SPIR-V shader binaries under the state folder.
                                    'ORDER1886_DUMP_SHADERS',
                                    # Unattended tests: scripted pad, GPU timings, direct F8.
                                    'ORDER1886_PAD_FILE', 'ORDER1886_GPU_PROFILE',
                                    'ORDER1886_GPU_PROFILE_LINES', 'ORDER1886_RT_CONTROL',
                                    'ORDER1886_SCENE_CENSUS', 'ORDER1886_RT_KEEP_FRAMES', 'ORDER1886_RT_TUNING',
                                    # Reach test: "tint" with --reflections 0; the option itself sets "1".
                                    'ORDER1886_REFLECTIONS',
                                    # Opt-in shader barrier for NVIDIA, off unless set to 1.
                                    'ORDER1886_SSBO_BARRIER'})


# The launcher's F10 menu uses its library, the player's settings and the release manifest.
MENU_ENVIRONMENT = frozenset(('ORDER1886_MENU_DLL', 'ORDER1886_MENU_STORE', 'ORDER1886_MENU_SCRIPT'))
# scripts/order1886_build_shaders.py: translate the game's programs into the shader store, then close.
REBUILD_ENVIRONMENT = frozenset(('ORDER1886_REBUILD_DIR', 'ORDER1886_REBUILD_EXPORT',
                                 'ORDER1886_REBUILD_SECONDS'))


def laptop():
    """True on a Windows machine with a lid, where two graphics cards commonly share one screen."""
    if os.name != 'nt':
        return False
    import ctypes
    capabilities = (ctypes.c_ubyte * 256)()  # SYSTEM_POWER_CAPABILITIES; its third byte is LidPresent
    return bool(ctypes.windll.powrprof.GetPwrCapabilities(capabilities)) and bool(capabilities[2])


def runtime_process_environment(runtime, inherited=None):
    runtime = Path(runtime).resolve()
    source = os.environ if inherited is None else inherited
    env = {k: v for k, v in source.items()
           if not k.upper().startswith('ORDER1886_') or k in DIAGNOSTIC_ENVIRONMENT | MENU_ENVIRONMENT
           | REBUILD_ENVIRONMENT}
    env['PATH'] = str(runtime.parent) + os.pathsep + env.get('PATH', '')
    # AMD's switchable-graphics Vulkan layer can hide a laptop's NVIDIA card from the game
    # (Supermedo/bloodborne_pc ec6f5b3). A value the player set stays.
    if laptop():
        env.setdefault('DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1', '1')
    return env


def input_catalog(runtime, inherited=None):
    if (runtime_identity(runtime).get('build') or {}).get('input_remapping') is not True:
        raise ValueError('Custom bindings require a matching native runtime declaring input remapping support.')
    return inputs.read_catalog(runtime, runtime_process_environment(runtime, inherited))


def validate_input_settings(runtime, settings, inherited=None):
    maps = {kind: settings.get(kind + '_bindings', {}) for kind in ('keyboard', 'controller')}
    for kind, mapping in maps.items():
        inputs.validate(mapping, kind)
    if any(maps.values()) and runtime is None:
        raise ValueError('Select a verified native runtime before using custom bindings.')
    catalog = input_catalog(runtime, inherited) if any(maps.values()) else None
    return {('ORDER1886_KEY_MAP' if kind == 'keyboard' else 'ORDER1886_PAD_MAP'):
            inputs.encode(mapping, kind, catalog) for kind, mapping in maps.items()}


def validate_ray_tracing_switch(settings, key, label):
    enabled = settings.get(key, 0)
    if type(enabled) not in (bool, int) or enabled not in (0, 1):
        raise ValueError(label + ' must be 0 or 1')
    if enabled and settings.get('ambient_occlusion', 0) not in (True, 1):
        raise ValueError(label + ' requires --ambient-occlusion 1')
    return bool(enabled)


def validate_ray_traced_ambient(settings):
    return validate_ray_tracing_switch(settings, 'ray_traced_ambient', 'Ray-traced ambient occlusion')


def validate_ray_tracing_keys(settings):
    """F8 switches ray-traced ambient occlusion during play."""
    return validate_ray_tracing_switch(settings, 'ray_tracing_switch', 'Ray-tracing switch keys')


def ray_tracing_environment(ambient, live=False):
    """Every selector, on or off: the runtime's own default for RT_AO is on.

    With the switch key everything ray tracing needs is prepared, even if it starts off.
    """
    return {'ORDER1886_RT': str(int(ambient or live)), 'ORDER1886_RT_AO': str(int(ambient)),
            'ORDER1886_RT_SWITCH': str(int(live)),
            'ORDER1886_REBLUR': '0', 'ORDER1886_VISUAL_AO_SERIAL': '0'}


class ArgumentParser(argparse.ArgumentParser):
    """Ray tracing is on wherever the ambient occlusion it extends is; each flag can turn it off."""

    def parse_known_args(self, args=None, namespace=None):
        parsed, rest = super().parse_known_args(args, namespace)
        for name in ('ray_traced_ambient', 'ray_tracing_switch'):
            if getattr(parsed, name) is None:
                setattr(parsed, name, int(bool(parsed.ambient_occlusion)))
        return parsed, rest


def validate_player_enhancements(settings):
    values = {}
    for key in ('level_recipes', 'reflection_coverage', 'menu_preload', 'pad_snapshot', 'mailbox_pacing',
                'menu_read_ahead', 'keep_menu_caches', 'successor_drain', 'device_staging_prewarm'):
        value = settings.get(key, 0)
        if type(value) not in (bool, int) or value not in (0, 1):
            raise ValueError('--' + key.replace('_', '-') + ' must be 0 or 1')
        values[key] = bool(value)
    if values['menu_preload'] and not values['level_recipes']:
        raise ValueError('--menu-preload requires --level-recipes 1')
    if values['reflection_coverage'] and settings.get('reflections', 0) not in (True, 1):
        raise ValueError('Reflection coverage requires --reflections 1')
    return values


def dlss_output_size(settings):
    """The scene size DLSS Super Resolution reconstructs to, or None when the option is off."""
    output = settings.get('dlss_output', 'off')
    if output == 'off':
        return None
    if output not in DLSS_OUTPUTS:
        raise ValueError('Invalid DLSS output')
    width = int(output.partition('x')[0])
    render_width = resolution.validate_width(settings.get('render_width', resolution.NATIVE_WIDTH))
    if settings.get('temporal') != 'dlss':
        raise ValueError('--dlss-output requires --temporal dlss')
    if width <= render_width:
        raise ValueError('--dlss-output must be wider than --render-width')
    if settings.get('output_resolution') != output:
        raise ValueError('--dlss-output requires the same --output-resolution')
    return '{}x{}'.format(*resolution.scene_size(width, settings.get('aspect_ratio', 'original')))


def upscaler_extras_environment(settings):
    """Two switches of the upscaler, both off unless chosen: the texture LOD bias of Super
    Resolution, and the repair of the motion the game clips in camera turns."""
    env = {}
    for key, name in (('sr_mip_bias', 'ORDER1886_SR_MIP_BIAS'),
                      ('sr_motion_repair', 'ORDER1886_SR_MOTION_REPAIR')):
        value = settings.get(key, 0)
        if value not in (0, 1):
            raise ValueError('--' + key.replace('_', '-') + ' must be 0 or 1')
        if value:
            env[name] = '1'
    return env


# DLSS 5 neural rendering: the launcher's names for the runtime's numbers.
NEURAL_STYLES = {'standard': 0, 'natural': 1, 'cinematic': 2}
NEURAL_PRESETS = {'auto': 0, 'A': 1, 'B': 2}


# Values a launcher passes only to a release whose script lists them here.
LAUNCHER_CHOICES = ('temporal=auto', 'dlss-preset=auto', 'reflex=auto', 'sharpener=cas',
                    'frame-generation=2', 'frame-generation=3', 'neural-scale', 'neural-passes',
                    'fg-provider=fsr', 'dlss-output=1920x1080')


def resolve_temporal(choice, runtime=None):
    """--temporal auto: DLSS where its libraries sit beside the runtime, else FSR 3.1. The
    runtime itself falls back to FSR 3.1 on a GPU or driver that cannot run DLSS."""
    if choice != 'auto':
        return choice
    path = find_runtime_path(runtime)
    # ORDER1886_DLSS_DIR, when set, is where the bridge looks for NVIDIA's own library.
    folder = os.environ.get('ORDER1886_DLSS_DIR')
    # ORDER1886_DLL_DIR: an older runtime kept apart from the package's DLLs.
    beside = path and Path(os.environ.get('ORDER1886_DLL_DIR') or path.parent)
    if path and (beside / 'order1886_dlss.dll').is_file() \
            and (Path(folder or beside) / 'nvngx_dlss.dll').is_file():
        return 'dlss'
    return 'fsr3'


def neural_environment(settings, source):
    """Neural rendering needs DLSS and a folder holding nvngx_dlssnr.dll (read in place):
    ORDER1886_NR_DIR for NVIDIA's signed file (RTX 50), ORDER1886_NR_COMPAT_DIR for the community
    openNR file (RTX 20, 30 and 40; unsigned, chosen by the player). The bridge picks the route by
    the card; ORDER1886_NR_COMPAT_FORCE=1 puts an RTX 50 card on the openNR one for a test. The
    variables go to the runtime when it is on, or when live controls let the F10 menu switch it
    on; otherwise the run is as it was before the option existed."""
    on = settings.get('neural_rendering', 0)
    if type(on) not in (bool, int) or on not in (0, 1):
        raise ValueError('--neural-rendering must be 0 or 1')
    dlss = settings.get('temporal') == 'dlss'
    folders = {name: source[name] for name in ('ORDER1886_NR_DIR', 'ORDER1886_NR_COMPAT_DIR')
               if source.get(name)}
    if on and not dlss:
        raise ValueError('--neural-rendering requires --temporal dlss')
    if on and not folders:
        raise ValueError('--neural-rendering requires ORDER1886_NR_DIR, the folder holding nvngx_dlssnr.dll '
                         '(or ORDER1886_NR_COMPAT_DIR for openNR on RTX 20, 30 and 40)')
    if not dlss or not folders or not (on or settings.get('live_controls', 0)):
        return {}
    if 'ORDER1886_NR_COMPAT_DIR' in folders and source.get('ORDER1886_NR_COMPAT_FORCE') == '1':
        folders['ORDER1886_NR_COMPAT_FORCE'] = '1'
    skin = str(settings.get('neural_skin', 'auto'))
    percentages = {'STRENGTH': settings.get('neural_strength', 100),
                   'DETAIL': settings.get('neural_detail', 100),
                   'LOCAL_TONE': settings.get('neural_local_tone', 0),
                   'SKIN': -1 if skin == 'auto' else int(skin)}
    for name, value in percentages.items():
        if not (0 <= int(value) <= 100 or name == 'SKIN' and value == -1):
            raise ValueError('Neural rendering percentages must be 0 to 100')
    # The model's size in percent of the picture, and how often it is applied.
    extras = {}
    for key, name, allowed, default in (('neural_scale', 'ORDER1886_NR_SCALE', (25, 50, 75, 100), 100),
                                        ('neural_passes', 'ORDER1886_NR_PASSES', (1, 2, 3), 1)):
        value = settings.get(key, default)
        if value not in allowed:
            raise ValueError('--{} must be one of {}'.format(key.replace('_', '-'),
                                                             ', '.join(map(str, allowed))))
        if value != default:
            extras[name] = str(value)
    return {**extras, **folders, 'ORDER1886_NR': str(int(on)),
            'ORDER1886_NR_STYLE': str(NEURAL_STYLES[settings.get('neural_style', 'natural')]),
            'ORDER1886_NR_PRESET': str(NEURAL_PRESETS[settings.get('neural_preset', 'auto')]),
            'ORDER1886_NR_AUTO_MASK': str(int(settings.get('neural_auto_mask', 1))),
            **{'ORDER1886_NR_' + name: str(int(value)) for name, value in percentages.items()}}


MOTION_BLUR_MODES = ('off', 'low', 'medium', 'high', 'auto')


def post_effect_selection(settings):
    """Resolve the legacy off list and explicit blur before preparing the guest."""
    disabled = [name.strip() for name in settings.get('disable_effects', '').split(',') if name.strip()]
    mode = settings.get('motion_blur_mode')
    if mode is not None and mode not in MOTION_BLUR_MODES:
        raise ValueError('Invalid motion blur mode')
    if mode == 'off' and 'motion_blur' not in disabled:
        disabled.append('motion_blur')
    elif mode not in (None, 'off') and 'motion_blur' in disabled:
        raise ValueError('--motion-blur conflicts with --disable-effects motion_blur')
    focus = settings.get('experimental_sr_dof', False)
    if focus and (settings.get('dlss_output', 'off') == 'off' or 'depth_of_field' in disabled):
        raise ValueError('--experimental-sr-dof requires --dlss-output and depth_of_field enabled')
    added = []
    if settings.get('dlss_output', 'off') != 'off':
        # Unknown post passes touching live output-size images drop the chain
        # to render size. Only the observed focus variant has an opt-in path.
        if mode not in (None, 'off'):
            raise ValueError('--motion-blur requires the native post chain (no --dlss-output)')
        required_off = ('motion_blur',) if focus else DLSS_OUTPUT_DISABLES
        added = [name for name in required_off if name not in disabled]
        disabled.extend(added)
    return list(post_effects.validate_disabled(disabled)), added


def post_effect_environment(runtime, settings):
    mode = settings.get('motion_blur_mode')
    focus = settings.get('experimental_sr_dof', False)
    if mode in (None, 'off', 'high') and not focus:
        return {}
    post_effect_selection(settings)
    build = runtime_identity(runtime).get('build') or {}
    if focus:
        if build.get('experimental_sr_dof') is not True:
            raise ValueError('Experimental SR depth of field requires a matching runtime')
        return {'ORDER1886_SR_DOF': '1'}
    if build.get('motion_blur_scaling') is not True:
        raise ValueError('Motion blur scaling requires a matching runtime with motion_blur_scaling')
    return {'ORDER1886_MOTION_BLUR': mode}


# DLSS-G, or AMD FSR 3 frame interpolation (2x) on cards without it. Never chosen automatically.
FG_PROVIDERS = ('dlss', 'fsr')


def frame_generation_environment(settings):
    """DLSS Frame Generation needs the DLSS upscaler, whose resolve gives it depth and motion.
    Its variable goes to the runtime when it is on, or when live controls let the F10 menu
    switch it on. The runtime turns Reflex on with it. --fg-hudless also gives it the picture
    without the game's interface; off by default, and sent only when on.

    --fg-provider fsr generates one frame with AMD FSR 3 instead, from the DLSS or FSR 3
    upscaler's guides. The default provider sends nothing."""
    on = settings.get('frame_generation', 0)
    if type(on) not in (bool, int) or on not in (0, 1, 2, 3):
        raise ValueError('--frame-generation must be 0 to 3')
    hudless = settings.get('fg_hudless', 0)
    if type(hudless) not in (bool, int) or hudless not in (0, 1):
        raise ValueError('--fg-hudless must be 0 or 1')
    provider = settings.get('fg_provider') or 'dlss'
    if provider not in FG_PROVIDERS:
        raise ValueError('--fg-provider must be dlss or fsr')
    fsr = provider == 'fsr'
    temporal = settings.get('temporal')
    if fsr and on > 1:
        raise ValueError('--fg-provider fsr is 2x only: --frame-generation must be 0 or 1')
    if fsr and temporal not in TEMPORAL_PROVIDERS:
        raise ValueError('--fg-provider fsr requires --temporal dlss or fsr3')
    usable = fsr or temporal == 'dlss'
    if on and not usable:
        raise ValueError('--frame-generation requires --temporal dlss')
    if not usable or not (on or settings.get('live_controls', 0)):
        return {}
    environment = {'ORDER1886_FG': str(int(on))}
    if fsr:
        environment['ORDER1886_FG_PROVIDER'] = 'fsr'
    if hudless:
        environment['ORDER1886_FG_HUDLESS'] = '1'
    return environment


FRAME_WARP_REACHES = ('1.0', '1.5', '1.9', '2.5', '3.0', '4.0')


def frame_warp_environment(settings, source):
    """Reflex 2 Frame Warp (experimental) turns a finished frame to the game's newer camera right
    before it is shown. It needs DLSS, whose resolve gives it depth, and ORDER1886_NR_DIR, the
    folder holding nvngx_latewarp.dll; the runtime does not warp while frames are generated and
    turns Reflex on with it. Its variables go to the runtime when it is on, or when live controls
    let the F10 menu switch it on. The reach is the most it turns a frame, in degrees."""
    on = settings.get('frame_warp', 0)
    if type(on) not in (bool, int) or on not in (0, 1):
        raise ValueError('--frame-warp must be 0 or 1')
    reach = str(settings.get('frame_warp_reach', '1.9'))
    if reach not in FRAME_WARP_REACHES:
        raise ValueError('--frame-warp-reach must be one of ' + ', '.join(FRAME_WARP_REACHES))
    dlss = settings.get('temporal') == 'dlss'
    # ORDER1886_WARP_DIR, when set, holds nvngx_latewarp.dll in place of ORDER1886_NR_DIR.
    folders = {name: source[name] for name in ('ORDER1886_NR_DIR', 'ORDER1886_WARP_DIR')
               if source.get(name)}
    if on and not dlss:
        raise ValueError('--frame-warp requires --temporal dlss')
    if on and not folders:
        raise ValueError('--frame-warp requires ORDER1886_NR_DIR, the folder holding nvngx_latewarp.dll')
    if not dlss or not folders or not (on or settings.get('live_controls', 0)):
        return {}
    return {**folders, 'ORDER1886_FRAME_WARP': str(int(on)), 'ORDER1886_FRAME_WARP_REACH': reach}


# The community DLSS INT8 package (sdli1995/dlssg_for_sm86) for GeForce RTX 20 and 30, chosen by
# the player: ORDER1886_DLSS_INT8_DIR and ORDER1886_DLSS_INT8_MODE. Only super resolution is taken
# from it. The bridge checks the card and every file's pinned hash before loading anything.
INT8_MODES = ('M-INT8', 'L-INT8', 'M-FP16', 'L-FP16')
INT8_MEMBERS = ('dlssg_sm86.dll', 'dlssg_sm86/backend/sm86_backend.dll', 'dlssg_sm86/kernels/fg_kernels.dll',
                'dlssg_sm86/runtime/nvngx_dlssg.dll', 'dlssg_sm86/sr/nvngx_dlss.dll',
                'dlssg_sm86/sr/sr_kernels.dll', 'dlssg_sm86/rr/nvngx_dlssd.dll',
                'dlssg_sm86/rr/rr_kernels.dll', 'THIRD_PARTY_NOTICES.txt')
# The package ends the process with this code when it cannot run.
INT8_FAILURE = 0xE0D55001
# The bridge's line for a DLSS that did not start while the package was loaded.
INT8_DLSS_FAILED = re.compile(rb'DLSS INT8: DLSS failed with NGX (0x[0-9a-f]{8})')
INT8_FAILED_RECORD = 'dlss-int8-failed.json'
INT8_VARIABLES = ('ORDER1886_DLSS_INT8_DIR', 'ORDER1886_DLSS_INT8_MODE', 'ORDER1886_DLSS_INT8_FORCE')


def int8_environment(settings, source):
    """What the INT8 package adds: nothing unless a mode and its folder are named and DLSS is the
    upscaler."""
    folder, mode = source.get('ORDER1886_DLSS_INT8_DIR', ''), source.get('ORDER1886_DLSS_INT8_MODE', '')
    if not mode:
        return {}
    if mode not in INT8_MODES:
        raise ValueError('ORDER1886_DLSS_INT8_MODE must be one of ' + ', '.join(INT8_MODES))
    if not folder:
        raise ValueError('ORDER1886_DLSS_INT8_MODE requires ORDER1886_DLSS_INT8_DIR, the folder holding '
                         'dlssg_sm86.dll')
    if settings.get('temporal') != 'dlss':
        return {}
    env = {'ORDER1886_DLSS_INT8_DIR': folder, 'ORDER1886_DLSS_INT8_MODE': mode}
    if source.get('ORDER1886_DLSS_INT8_FORCE') == '1':
        env['ORDER1886_DLSS_INT8_FORCE'] = '1'
    return env


def prepare_int8(env, user, say):
    """The environment with the package's files copied into the state folder, where the bridge
    writes its ini and the package its logs, so that the player's runtime folder is never written
    to. After a recorded failure on this card and driver, or when a file is missing, the run goes
    on without INT8."""
    if 'ORDER1886_DLSS_INT8_MODE' not in env:
        return env
    plain = {name: value for name, value in env.items() if name not in INT8_VARIABLES}
    record = Path(user) / INT8_FAILED_RECORD
    try:
        failed = json.loads(record.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        failed = None
    if failed and (failed.get('driver'), failed.get('gpu')) == (display_driver(), display_gpu(env)):
        say(f'DLSS INT8 is off: it failed with {failed.get("code")} on this graphics card and driver. '
            f'DLSS runs without it. To try it again, delete {record}')
        return plain
    source, staged = Path(env['ORDER1886_DLSS_INT8_DIR']), Path(user).resolve() / 'dlss-int8'
    try:
        for name in INT8_MEMBERS:
            found, copy = (source / name).stat(), staged / name
            if not copy.is_file() or (copy.stat().st_size, copy.stat().st_mtime_ns) != (found.st_size,
                                                                                         found.st_mtime_ns):
                copy.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source / name, copy)
    except OSError as error:
        say(f'DLSS INT8 is off: its package in {source} is incomplete or cannot be copied ({error}).')
        return plain
    return {**env, 'ORDER1886_DLSS_INT8_DIR': str(staged)}


def record_int8_failure(env, code, log):
    """Remember that DLSS failed with the INT8 package loaded, so that the next start leaves it out.
    Either the package ended the runtime with 0xe0d55001, or the bridge reported a DLSS that did
    not start. Returns the failure's code, or None."""
    if 'ORDER1886_DLSS_INT8_MODE' not in env:
        return None
    try:
        with open(log, 'rb') as stream:
            # The bridge reports at start-up, far from the end of a long log.
            reported = next(filter(None, map(INT8_DLSS_FAILED.search, stream)), None)
            stream.seek(max(0, stream.seek(0, os.SEEK_END) - 65536))
            ended = b'0xe0d55001' in stream.read().lower()
    except OSError:
        reported, ended = None, False
    if ended or (code is not None and code & 0xFFFFFFFF == INT8_FAILURE):
        failure = '0xe0d55001'
    elif reported:
        failure = reported[1].decode()
    else:
        return None
    write_json(Path(env['ORDER1886_USER_DIR']) / INT8_FAILED_RECORD,
               {'code': failure, 'mode': env['ORDER1886_DLSS_INT8_MODE'], 'driver': display_driver(),
                'gpu': display_gpu(env), 'log': str(log)})
    return failure


# The community MFG Unlocker (dashdogy/MFG-Unlocker) for DLSS Frame Generation 3x and 4x on
# GeForce RTX 40, chosen by the player: ORDER1886_MFG_UNLOCKER_DIR. The bridge checks the cards and
# the file's pinned hash before loading it.
MFG_MEMBER = 'MFGUnlocker.dll'
MFG_VARIABLES = ('ORDER1886_MFG_UNLOCKER_DIR', 'ORDER1886_MFG_UNLOCKER_ASSUME')


def mfg_environment(settings, source):
    """Nothing unless the folder is named and DLSS Frame Generation 3x or 4x is asked for."""
    folder = source.get('ORDER1886_MFG_UNLOCKER_DIR', '')
    if not folder or settings.get('temporal') != 'dlss' or (settings.get('fg_provider') or 'dlss') != 'dlss' \
            or settings.get('frame_generation', 0) not in (2, 3):
        return {}
    env = {'ORDER1886_MFG_UNLOCKER_DIR': folder}
    # Experimental: offer 3x and 4x although the unlocker's log does not show DLSS-G patched.
    if source.get('ORDER1886_MFG_UNLOCKER_ASSUME') == '1':
        env['ORDER1886_MFG_UNLOCKER_ASSUME'] = '1'
    return env


def prepare_mfg(env, user, say):
    """The environment with the library copied into the state folder, so that the player's runtime
    folder is never written to and the unlocker's settings and status files go there. Left out beside
    DLSS INT8 or openNR, and when the file is missing."""
    if 'ORDER1886_MFG_UNLOCKER_DIR' not in env:
        return env
    plain = {name: value for name, value in env.items() if name not in MFG_VARIABLES}
    if 'ORDER1886_DLSS_INT8_MODE' in env or 'ORDER1886_NR_COMPAT_DIR' in env:
        say('MFG Unlocker is off: it is not used together with DLSS INT8 or openNR.')
        return plain
    source, staged = Path(env['ORDER1886_MFG_UNLOCKER_DIR']), Path(user).resolve() / 'mfg-unlocker'
    try:
        found, copy = (source / MFG_MEMBER).stat(), staged / MFG_MEMBER
        if not copy.is_file() or (copy.stat().st_size, copy.stat().st_mtime_ns) != (found.st_size,
                                                                                     found.st_mtime_ns):
            staged.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source / MFG_MEMBER, copy)
    except OSError as error:
        say(f'MFG Unlocker is off: {MFG_MEMBER} in {source} is missing or cannot be copied ({error}).')
        return plain
    return {**env, 'ORDER1886_MFG_UNLOCKER_DIR': str(staged),
            'RTX_MFG_CONFIG_PATH': str(staged / 'RTXMFG-Universal.json'),
            'RTX_MFG_STATUS_PATH': str(staged / 'RTXMFG-Universal.status.json')}


# Optional overrides that reach the runtime only when the caller set them.
HARDWARE_ENVIRONMENT = ('ORDER1886_DLSS_DIR', 'ORDER1886_GPU_UUID', 'ORDER1886_VRAM_RESERVE_MB')


def hardware_environment(source):
    return {name: source[name] for name in HARDWARE_ENVIRONMENT if source.get(name)}


# Hardware policy for smaller PCs. Every limit is far below the reference PC (32 GB, 24 threads),
# which therefore gets none of these variables.
LOW_RAM_MB = 23 * 1024    # a 24 GiB PC reads about 24 300 MiB and keeps the defaults
SMALL_RAM_MB = 16 * 1024  # 16 GiB and less
LOW_THREADS = 12
MIN_THREADS = 6


def available_threads():
    """Hardware threads this process may run on (its affinity mask), as the runtime counts them."""
    if os.name == 'nt':
        import ctypes
        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        kernel.GetProcessAffinityMask.argtypes = [ctypes.c_void_p] + [ctypes.POINTER(ctypes.c_size_t)] * 2
        process, system = ctypes.c_size_t(), ctypes.c_size_t()
        if kernel.GetProcessAffinityMask(kernel.GetCurrentProcess(), ctypes.byref(process),
                                         ctypes.byref(system)) and process.value:
            return bin(process.value).count('1')
    elif hasattr(os, 'sched_getaffinity'):
        return len(os.sched_getaffinity(0))
    return os.cpu_count() or 1


def hardware_policy_environment(physical_mb, threads):
    """What a PC with little RAM or few threads gets beyond the player's settings."""
    env = {}
    low_ram = physical_mb is not None and physical_mb < LOW_RAM_MB
    if low_ram:
        # The game may use 448 MiB of the flexible span; the rest was committed for nothing.
        env['ORDER1886_FLEX_SPAN_MB'] = '640'
    if physical_mb is not None and physical_mb <= SMALL_RAM_MB:
        env['ORDER1886_STAGING_KEEP_MB'] = '256'
    if low_ram or threads < LOW_THREADS:
        warmup, rebuild = 6, max(1, min(8, threads // 2))  # the runtime's own counts
        if threads < LOW_THREADS:  # leave the PC usable while shaders build
            warmup, rebuild = min(warmup, max(1, threads - 2)), max(1, min(rebuild, threads // 2 - 1))
        if low_ram:
            warmup, rebuild = min(warmup, 4), min(rebuild, 4)
        env['ORDER1886_WARMUP_THREADS'] = str(warmup)
        env['ORDER1886_REBUILD_THREADS'] = str(rebuild)
    return env


def stop_reason(log):
    """The runtime's last "STOP:" line, which says in words why it did not run, or None."""
    try:
        with open(log, 'rb') as stream:
            stream.seek(max(0, stream.seek(0, os.SEEK_END) - 65536))
            tail = stream.read().decode('utf-8', 'replace')
    except OSError:
        return None
    return next((line.strip() for line in reversed(tail.splitlines()) if line.startswith('STOP: ')), None)


def runtime_environment(runtime, user, settings=None, inherited=None):
    runtime, user = Path(runtime).resolve(), Path(user).resolve()
    settings = settings or {}
    ray_traced_ambient = validate_ray_traced_ambient(settings)
    ray_tracing_keys = validate_ray_tracing_keys(settings)
    enhancements = validate_player_enhancements(settings)
    readbacks = settings.get('readbacks', 'relaxed')
    validate_readback_policy(runtime, readbacks)
    capture = settings.get('performance_capture', False)
    validate_performance_capture(runtime, capture)
    # The CLI flag is how the launcher setting reaches the backend; either spelling works.
    # An explicit setting wins, so an invalid value still raises; the CLI flag is the
    # fallback spelling the launcher uses.
    htile = settings['htile_unqualified'] if 'htile_unqualified' in settings \
        else settings.get('htile', False)
    validate_htile_control(runtime, htile)
    effect_mask = effect_toggle_mask(runtime, settings)
    # --in-game-menu uses the same dest as the launcher setting, so either source works.
    in_game_menu = validate_in_game_menu(settings.get('in_game_menu', False))
    system_language = settings.get('system_language', 1)
    if type(system_language) is not int or not 0 <= system_language <= 29:
        raise ValueError('System language must be an integer from 0 to 29')
    profile = timing_profile(settings)
    graphics = graphics_settings(settings)
    env = runtime_process_environment(runtime, inherited)
    env.update({
        'ORDER1886_CONFIG': str(user / 'runtime.ini'), 'ORDER1886_USER_DIR': str(user),
        'ORDER1886_GPU_USER_DIR': str(user / 'gpu' / SHADER_CACHE_ABI), 'ORDER1886_GAME_PROFILE': 'order1886',
        'ORDER1886_LANGUAGE': str(system_language),
        'ORDER1886_READBACKS': str({'relaxed': 1, 'selective': 3, 'precise': 2}[readbacks]),
        # Off by default: the HTILE adaptation is unqualified for gameplay, visuals
        # and frame cost, so a player can keep it out of the launch path.
        'ORDER1886_HTILE': '1' if htile else '0',
        # Reuse validated cached pipelines before playback rather than compiling during it,
        # unless the player opted in to warming them up while the game runs.
        'ORDER1886_PIPELINE_BINARIES': '0',
        'ORDER1886_BACKGROUND_WARMUP': '1' if graphics['background_warmup'] else '0',
        'ORDER1886_PARALLEL_WARMUP': '1' if graphics['parallel_warmup'] else '0',
        'ORDER1886_DEFERRED_READBACK': '1' if graphics['speculative_readbacks'] else '0',
        # Keep unverified speculative SRT work off the normal Order launch path.
        'ORDER1886_PREP_WORKERS': '0',
        # Opt-in: the in-game menu and the settings it edits live are unqualified.
        'ORDER1886_SETTINGS_MENU': '1' if in_game_menu else '0',
        'ORDER1886_STREAM_MEMORY': 'cached', 'PYTHONIOENCODING': 'utf-8',
    })
    render_width = resolution.validate_width(settings.get('render_width', resolution.NATIVE_WIDTH))
    # Exact scene extent of the already validated native resolution recipe. This
    # is a startup hint only; the renderer still checks actual first-frame inputs.
    env['ORDER1886_STARTUP_SCENE'] = '{}x{}'.format(
        *resolution.scene_size(render_width, settings.get('aspect_ratio', 'original')))
    shadow_quality = shadows.validate_quality(settings.get('shadow_quality', 'original'))
    msaa = resolution.validate_msaa(settings.get('msaa', resolution.RETAIL_MSAA))
    if not resolution.is_original(render_width, msaa) or shadow_quality != 'original':
        # The render-target stack, the shadow maps and the GPU heap that holds them grow with the settings.
        env['ORDER1886_DMEM_MB'] = str(shadows.dmem_mb(shadow_quality, render_width, settings.get('aspect_ratio', 'original'), msaa))
    if settings.get('ambient_occlusion'):
        env['ORDER1886_AO'] = '1'
    env.update(ray_tracing_environment(ray_traced_ambient, ray_tracing_keys))
    if settings.get('reflections'):
        env['ORDER1886_REFLECTIONS'] = '1'
    # Player profiles opt in explicitly; raw/benchmark launches stay off and
    # inherited development switches cannot override an explicit opt-out.
    for key, enabled in enhancements.items():
        if enabled and key not in ('menu_preload', 'mailbox_pacing', 'device_staging_prewarm'):
            env['ORDER1886_' + key.upper()] = '1'
    if enhancements['device_staging_prewarm'] and render_width in (2560, 3840):
        env['ORDER1886_DEVICE_STAGING_PREWARM'] = str(render_width)
    if enhancements['mailbox_pacing']:
        # FindPresentMode checks surface support and preserves the user's
        # VSync selection as the fallback if Mailbox is unavailable.
        env['ORDER1886_PRESENT_MODE'] = 'mailbox'
    # The player profile enables warm-up and the direct HDR tile transfer
    # with level preload. Bare launches and --level-recipes 0 opt out.
    if enhancements['level_recipes']:
        env['ORDER1886_RECIPE_BACKGROUND_WARMUP'] = '1'
        env['ORDER1886_HDR_ROUND_TRIP_FIX'] = '1'
    if settings.get('temporal', 'off') != 'off':
        env['ORDER1886_UPSCALER'] = settings['temporal']
    if settings.get('temporal') == 'dlss':
        env['ORDER1886_DLSS_PRESET'] = settings.get('dlss_preset', 'K')
    dlss_output = dlss_output_size(settings)
    if dlss_output:
        env['ORDER1886_DLSS_OUTPUT'] = dlss_output
    env.update(upscaler_extras_environment(settings))
    env.update(neural_environment(settings, os.environ if inherited is None else inherited))
    env.update(frame_generation_environment(settings))
    env.update(post_effect_environment(runtime, settings))
    env.update(frame_warp_environment(settings, os.environ if inherited is None else inherited))
    env.update(int8_environment(settings, os.environ if inherited is None else inherited))
    env.update(mfg_environment(settings, os.environ if inherited is None else inherited))
    env.update(hardware_environment(os.environ if inherited is None else inherited))
    env.update(hardware_policy_environment(guest_memory.physical_memory_mb(), available_threads()))
    env['ORDER1886_REFLEX'] = str(live.REFLEX_MODES[settings.get('reflex', 'off')])
    env['ORDER1886_SHARPENER'] = settings.get('sharpener', 'rcas')
    if profile['fps_limit'] is not None:
        env['ORDER1886_FPS_LIMIT'] = str(profile['fps_limit'])
    env['ORDER1886_VBLANK_HZ'] = str(profile['vblank_hz'])
    # Off by default: the runtime keeps running the paths it already runs, and an
    # all-off launch sets no toggle file at all.
    env.update(effect_toggle_environment(user, effect_mask))
    env.update(live_control_environment(runtime, user, settings.get('live_controls', 0)))
    env.update(validate_input_settings(runtime, settings, inherited))
    icon = user / 'window_icon.bmp'
    if icon.is_file():
        env['ORDER1886_WINDOW_ICON'] = str(icon)
    if capture:
        env['ORDER1886_FRAME_STATS'] = '1'
        env['ORDER1886_FRAME_TRACE'] = str(user / 'logs' / f'performance-{uuid.uuid4().hex}.csv')
    if settings and settings.get("level"):
        env["ORDER1886_DEV_SCENE_ACCESS"] = "1"
        env.update(scene.recipe_environment(settings['level'], settings.get('checkpoint'),
                                             profile['engine_fps']))
    elif enhancements['menu_preload']:
        # This only selects the initial pipeline store. The normal title screen,
        # Continue and native level transitions remain in charge of game entry.
        env['ORDER1886_LEVEL_RECIPE_LEVEL'] = 'mnu_010_begin'
        env['ORDER1886_CONTINUE_HINT'] = '1'
    return env


# Launcher "Upscaling" choices the backend honours: Linear or FSR 1 presentation, or a temporal
# provider (FSR 3.1, DLSS) in place of the game's temporal resolve followed by FSR 1 presentation.
TEMPORAL_PROVIDERS = ('fsr3', 'dlss')
PRESENTATION_FILTERS = ('linear', 'fsr1', 'fsr3', 'dlss')


# Keys the in-game menu can change that also exist as launcher settings. The runtime writes
# them into the same runtime.ini the launcher generates, so a menu change would otherwise be
# overwritten by the next Play without anyone noticing.
MENU_SETTING_MAP = {
    'display_mode': ('display_mode', ('windowed', 'borderless', 'fullscreen')),
    'vsync': ('vsync', None),
    'show_fps': ('show_fps', None),
    'presentation_filter': ('presentation_filter', PRESENTATION_FILTERS),
    'mouse_look': ('mouse_look', None),
    'mouse_invert_y': ('mouse_invert_y', None),
    'mouse_sensitivity': ('mouse_sensitivity', None),
}


def menu_settings_import(state, values):
    """Settings the in-game menu changed since the launcher last saved, or an empty dict.

    The runtime writes the menu's choices into runtime.ini. Importing them lets both surfaces
    agree instead of the next Play silently discarding what the player chose mid-session.
    The file is only newer than settings.json after the runtime wrote it, so a launcher change
    made after the last session is never overwritten by stale menu state.
    """
    state = Path(state)
    ini, saved = state / 'runtime.ini', state / 'settings.json'
    # A corrupt file must never block the launcher: unparsable lines are skipped.
    try:
        if ini.stat().st_mtime <= saved.stat().st_mtime:
            return {}
        with ini.open('r', encoding='utf-8', errors='replace') as handle:
            lines = handle.read().splitlines()
    except (OSError, ValueError):
        return {}
    raw = {}
    for line in lines:
        line = line.strip()
        if not line or line.startswith('#') or '=' not in line:
            continue
        key, _, value = line.partition('=')
        raw[key.strip()] = value.strip()
    # The runtime writes a provider as upscaler=<key> beside presentation_filter=fsr1; the launcher
    # holds both in one choice, so read them back as that choice.
    if raw.get('upscaler') in TEMPORAL_PROVIDERS and raw.get('presentation_filter') == 'fsr1':
        raw['presentation_filter'] = raw['upscaler']
    changed = {}
    for key, (setting, allowed) in MENU_SETTING_MAP.items():
        if key not in raw:
            continue
        text = raw[key]
        try:
            if allowed is not None:
                candidate = text
                if candidate not in allowed:
                    continue
            elif key == 'mouse_sensitivity':
                candidate = int(text)
                if not 10 <= candidate <= 500:
                    continue
            else:
                candidate = bool(int(text))
        except ValueError:
            continue
        if setting in ('mouse_sensitivity',) and type(candidate) is not int:
            continue
        if values.get(setting) != candidate:
            changed[setting] = candidate
    # fps_limit is a presentation cap the launcher owns separately: only adopt it when it is
    # one of the engine rates the launcher itself offers.
    try:
        limit = int(raw.get('fps_limit', ''))
    except ValueError:
        limit = None
    if limit in (30, 60) and values.get('frame_rate') != limit:
        changed['frame_rate'] = limit
    return changed

OUTPUT_RESOLUTIONS = ('automatic', '1280x720', '1920x1080', '2560x1440', '3840x2160')
DLSS_OUTPUTS = ('3840x2160', '2560x1440', '1920x1080')
DLSS_OUTPUT_DISABLES = ('motion_blur', 'depth_of_field')
# Launcher key -> default. Booleans arrive as bool from settings.json and as 0/1 from the CLI.
GRAPHICS_DEFAULTS = {'output_resolution': 'automatic', 'sharpness': 0, 'anisotropy': 1, 'frames_queued': 1,
                     'overlay_frametime': True, 'overlay_gpu': False, 'overlay_cpu': False,
                     'overlay_memory': False, 'async_shaders': True, 'background_warmup': False,
                     'parallel_warmup': False, 'speculative_readbacks': False}


def graphics_settings(settings):
    """Validate the launcher's graphics and runtime-path settings; every one reaches the runtime."""
    values = {key: settings.get(key, default) for key, default in GRAPHICS_DEFAULTS.items()}
    if values['output_resolution'] not in OUTPUT_RESOLUTIONS:
        raise ValueError('Invalid output resolution')
    for key, allowed in (('sharpness', range(0, 101)), ('anisotropy', (1, 2, 4, 8, 16)),
                         ('frames_queued', (0, 1, 2))):
        if type(values[key]) is not int or values[key] not in allowed:
            raise ValueError(f'Invalid {key.replace("_", " ")}: {values[key]!r}')
    for key, default in GRAPHICS_DEFAULTS.items():
        if type(default) is bool:
            if values[key] not in (True, False, 0, 1):
                raise ValueError(f'{key.replace("_", " ").capitalize()} must be on or off')
            values[key] = bool(values[key])
    return values


def write_runtime_config(user, settings):
    sensitivity = settings.get('mouse_sensitivity', 100)
    if type(sensitivity) is not int or not 10 <= sensitivity <= 500:
        raise ValueError('Mouse sensitivity must be an integer from 10 to 500 percent')
    mode = settings.get('display_mode', 'windowed')
    if mode not in ('windowed', 'borderless', 'fullscreen'):
        raise ValueError('Invalid display mode')
    presentation_filter = settings.get('presentation_filter', 'fsr1')
    if presentation_filter not in PRESENTATION_FILTERS:
        raise ValueError('Invalid presentation filter')
    # A temporal provider replaces the game's temporal resolve at native size (#10, #11); FSR 1
    # still scales the result to the output, so the runtime gets both keys.
    upscaler = presentation_filter if presentation_filter in TEMPORAL_PROVIDERS else None
    if upscaler:
        presentation_filter = 'fsr1'
    # A render size the game draws itself is presented 1:1: no temporal provider, no FSR.
    render_width = resolution.validate_width(settings.get('render_width', resolution.NATIVE_WIDTH))
    render_resolution = 'native'
    if render_width != resolution.NATIVE_WIDTH:
        presentation_filter, upscaler = 'linear', None
        render_resolution = '{}x{}'.format(*resolution.scene_size(render_width, settings.get('aspect_ratio', 'original')))
    frame_rate = timing.validate_frame_rate(settings.get('frame_rate', 30))
    profile = timing_profile(settings)
    graphics = graphics_settings(settings)
    memory = int(graphics['overlay_memory'])
    values = {'display_mode': mode, 'vsync': int(bool(settings.get('vsync', True))),
              'show_fps': int(bool(settings.get('show_fps', False))),
              'fps_limit': profile['fps_limit'] if profile['fps_limit'] is not None else 0,
              'render_resolution': render_resolution, 'presentation_filter': presentation_filter,
              **({'upscaler': upscaler} if upscaler else {}),
              'output_res': graphics['output_resolution'],
              'rcas': int(graphics['sharpness'] > 0), 'rcas_strength': graphics['sharpness'],
              # The runtime's "off" is 0; the launcher shows it as the game's own 1x.
              'anisotropy': 0 if graphics['anisotropy'] == 1 else graphics['anisotropy'],
              'frames_queued': graphics['frames_queued'],
              'async_shaders': int(graphics['async_shaders']),
              'overlay_fps': 1, 'overlay_frametime': int(graphics['overlay_frametime']),
              'overlay_gpu': int(graphics['overlay_gpu']),
              'overlay_cpu': int(graphics['overlay_cpu']), 'overlay_ram': memory, 'overlay_vram': memory,
              'mouse_look': int(bool(settings.get('mouse_look', True))),
              'mouse_sensitivity': sensitivity,
              'mouse_invert_y': int(bool(settings.get('mouse_invert_y', False)))}
    Path(user).mkdir(parents=True, exist_ok=True)
    (Path(user) / 'runtime.ini').write_text(
        '# The Order: 1886 requested settings; applied timing recipe is recorded in prepared.json.\n'
        + ''.join(f'{k}={v}\n' for k, v in values.items()), encoding='utf-8')


def build_command(runtime, image, game, user, check_imports=False):
    command = [str(Path(runtime).resolve()), str(Path(image).resolve()),
               '--app0', str(Path(game).resolve()), '--user', str(Path(user).resolve()), '--timeout', '0']
    if check_imports:
        command.append('--check-imports')
    return command


def request_runtime_close(pid):
    """Request the runtime's normal window close path before considering force."""
    if os.name != 'nt':
        import signal
        try:
            os.kill(pid, signal.SIGTERM)
            return True
        except ProcessLookupError:
            return False
    import ctypes
    from ctypes import wintypes
    user32 = ctypes.WinDLL('user32', use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = [callback_type, wintypes.LPARAM]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    sent = False

    @callback_type
    def close_window(window, _):
        nonlocal sent
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(window, ctypes.byref(owner))
        if owner.value == pid and user32.PostMessageW(window, 0x0010, 0, 0):
            sent = True
        return True

    user32.EnumWindows(close_window, 0)
    return sent


def run_process(command, env, log, timeout=0, stop_file=None, stop_grace_seconds=5):
    flags = subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0
    started = time.monotonic()
    stop_file = Path(stop_file) if stop_file else None
    timed_out = stop_requested = forced_stop = False
    with Path(log).open('w', encoding='utf-8') as output:
        output.write('Command: ' + json.dumps(command) + '\n')
        output.flush()
        if stop_file and stop_file.exists():
            output.write('Cancelled before runtime start.\n')
            return {'exit_code': 130, 'timed_out': False, 'stop_requested': True,
                    'forced_stop': False, 'elapsed_seconds': 0}
        child = subprocess.Popen(command, cwd=str(Path(env['ORDER1886_USER_DIR'])), env=env,
                                 stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                 creationflags=flags)
        try:
            emit_status(f'Runtime started (PID {child.pid})', fallback=output)
            while child.poll() is None:
                if stop_file and stop_file.exists():
                    stop_requested = True
                    request_runtime_close(child.pid)
                    try:
                        child.wait(timeout=stop_grace_seconds)
                    except subprocess.TimeoutExpired:
                        forced_stop = True
                        child.kill()
                        child.wait()
                    emit_status('Shutdown: forced' if forced_stop else 'Shutdown: graceful', fallback=output)
                    break
                if timeout and time.monotonic() - started >= timeout:
                    timed_out = forced_stop = True
                    child.kill()
                    child.wait()
                    break
                try:
                    child.wait(timeout=0.1)
                except subprocess.TimeoutExpired:
                    pass
            code = 124 if timed_out else 130 if stop_requested else child.returncode
        except BaseException:
            child.kill()
            child.wait()
            raise
    if failure := record_int8_failure(env, child.returncode, log):
        emit_status(f'DLSS INT8 failed ({failure}). The next start runs DLSS without it.', error=True)
    return {'exit_code': code, 'runtime_exit_code': child.returncode, 'timed_out': timed_out,
            'stop_requested': stop_requested, 'forced_stop': forced_stop,
            'elapsed_seconds': round(time.monotonic() - started, 3)}


@contextlib.contextmanager
def session_lock(user):
    """OS-owned lock releases after a crash; prevent concurrent preparation and save writes."""
    file = (Path(user) / 'session.lock').open('a+b')
    try:
        file.seek(0)
        if os.name == 'nt':
            import msvcrt
            if file.read(1) == b'':
                file.write(b'0')
                file.flush()
            file.seek(0)
            msvcrt.locking(file.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as error:
        file.close()
        raise RuntimeError('The Order is already running or being prepared.') from error
    try:
        yield
    finally:
        file.close()


def argument_parser():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--game-dir', type=Path, default=default_game_dir())
    parser.add_argument("--level", help="Development-only native scene name; patch disabled when omitted")
    parser.add_argument("--checkpoint", help="Optional native checkpoint; requires --level")
    parser.add_argument('--runtime', type=Path)
    parser.add_argument('--stop-file', type=Path, help=argparse.SUPPRESS)
    parser.add_argument('--state-dir', type=Path, default=STATE)
    action = parser.add_mutually_exclusive_group()
    action.add_argument('--prepare-only', action='store_true')
    action.add_argument('--check-imports', action='store_true')
    parser.add_argument('--timeout', type=float, default=0, help='Host watchdog in seconds; 0 waits until exit')
    parser.add_argument('--display-mode', choices=['windowed', 'borderless', 'fullscreen'], default='windowed')
    parser.add_argument('--presentation-filter', choices=list(PRESENTATION_FILTERS), default='fsr1',
                        help='Output scaling filter; game rendering and timing stay native')
    parser.add_argument('--frame-rate', type=int, choices=timing.RATES, default=30,
                        help='30 is the native baseline; 60, 90 and 0 (unlocked) are experimental, '
                             'with Chapter 6/9 QTE behaviour unaccepted')
    parser.add_argument('--system-language', type=int, choices=range(30), default=1,
                        help='PS4 system language ID; game requires installed language assets (default: English US)')
    parser.add_argument('--fps-cap', type=int, choices=range(30, 241), default=120,
                        help='Presentation frame cap: throttles the present thread only, never the engine rate')
    parser.add_argument('--aspect-ratio', choices=['original', '16:9'], default='original',
                        help='Experimental full-screen 16:9 or original cinematic aspect; requires restart')
    parser.add_argument('--render-width', type=resolution.validate_width, default=resolution.NATIVE_WIDTH,
                        help='Experimental render width (multiple of 16, 1280-4880, 4192 with 16:9); 1920 is the original size')
    parser.add_argument('--msaa', type=int, choices=resolution.MSAA_MODES, default=resolution.RETAIL_MSAA,
                        help='Scene multisampling; 2 is the original, 4 is experimental')
    parser.add_argument('--shadow-quality', choices=list(shadows.QUALITIES), default='original',
                        help='Experimental shadow-map size: high doubles every map')
    parser.add_argument('--temporal', choices=['off', 'dlss', 'fsr3', 'auto'], default='off',
                        help="Replace the game's temporal resolve with jittered DLSS DLAA or FSR 3.1 native "
                             'anti-aliasing (experimental; needs the provider library beside the runtime). '
                             'auto is DLSS where it is installed, else FSR 3.1')
    parser.add_argument('--dlss-preset', choices=['J', 'K', 'L', 'M', 'auto'], default='K',
                        help="DLSS model preset, used with --temporal dlss; auto is NGX's own choice")
    parser.add_argument('--dlss-output', choices=['off', *DLSS_OUTPUTS], default='off',
                        help='DLSS Super Resolution from the render width to this output, which the rest of the '
                             'frame is then drawn at (experimental; --temporal dlss and the same '
                             '--output-resolution; turns motion blur and depth of field off by default)')
    parser.add_argument('--sr-mip-bias', type=int, choices=[0, 1], default=0,
                        help='With --dlss-output, sample the scene textures at the mip level of the '
                             'output size (LOD bias log2(render / output); experimental)')
    parser.add_argument('--sr-motion-repair', type=int, choices=[0, 1], default=0,
                        help="Where the game clipped its motion vectors, give the upscaler the "
                             "camera's turn instead (experimental)")
    parser.add_argument('--neural-rendering', type=int, choices=[0, 1], default=0,
                        help='DLSS 5 neural rendering over the tonemapped picture (experimental; NVIDIA '
                             '615.0 or later, --temporal dlss and ORDER1886_NR_DIR; RTX 20 to 40: the '
                             'community openNR file in ORDER1886_NR_COMPAT_DIR, driver 610.88 or later)')
    parser.add_argument('--neural-strength', type=int, choices=range(0, 101), default=100,
                        help='How much of neural rendering is blended in, percent')
    parser.add_argument('--neural-style', choices=list(NEURAL_STYLES), default='natural')
    parser.add_argument('--neural-detail', type=int, choices=range(0, 101), default=100,
                        help='Neural rendering local structure strength, percent')
    parser.add_argument('--neural-local-tone', type=int, choices=range(0, 101), default=0,
                        help='Neural rendering local tone strength, percent')
    parser.add_argument('--neural-skin', choices=['auto', *map(str, range(0, 101))], default='auto',
                        metavar='auto|0..100', help='Neural rendering skin detail strength')
    parser.add_argument('--neural-auto-mask', type=int, choices=[0, 1], default=1)
    parser.add_argument('--neural-preset', choices=list(NEURAL_PRESETS), default='auto')
    parser.add_argument('--neural-scale', type=int, choices=[25, 50, 75, 100], default=100,
                        help='Run neural rendering on a picture of this size in percent and carry its '
                             'change back to the full picture')
    parser.add_argument('--neural-passes', type=int, choices=[1, 2, 3], default=1,
                        help='Apply neural rendering this many times, each with its own history')
    parser.add_argument('--frame-generation', type=int, choices=[0, 1, 2, 3], default=0,
                        help='DLSS Frame Generation: this many generated frames (1 to 3) between two real ones '
                             '(experimental; GeForce RTX 40 or later, --temporal dlss; turns Reflex on; '
                             'SDR only). Generated frames are not frame rate')
    parser.add_argument('--fg-provider', choices=FG_PROVIDERS, default=None,
                        help='Who generates the frames: DLSS (default), or AMD FSR 3 Frame Generation '
                             '(experimental, not DLSS; 2x; --temporal dlss or fsr3)')
    parser.add_argument('--fg-hudless', type=int, choices=[0, 1], default=0,
                        help='Give DLSS Frame Generation the picture without the interface too, so the '
                             'HUD does not drag the picture behind it (experimental)')
    parser.add_argument('--frame-warp', type=int, choices=[0, 1], default=0,
                        help='Reflex 2 Frame Warp: turn each frame to the game\'s newer camera right before '
                             'it is shown (experimental; RTX, --temporal dlss and ORDER1886_NR_DIR; not '
                             'with frame generation; turns Reflex on)')
    parser.add_argument('--frame-warp-reach', choices=FRAME_WARP_REACHES, default='1.9',
                        help='Degrees Frame Warp may turn a frame at most')
    parser.add_argument('--reflex', choices=list(live.REFLEX_MODES), default='off',
                        help='NVIDIA Reflex low latency mode (experimental; NVIDIA GPUs); auto is on '
                             'where the driver offers it')
    parser.add_argument('--ambient-occlusion', type=int, choices=[0, 1], default=0,
                        help='Full-resolution screen-space ambient occlusion in the ambient light (experimental)')
    parser.add_argument('--ray-traced-ambient', type=int, choices=[0, 1], default=None,
                        help='Ray-traced ambient occlusion. On by default with '
                             '--ambient-occlusion 1; F8 switches it during play')
    parser.add_argument('--ray-tracing-switch', type=int, choices=[0, 1], default=None,
                        help='F8 switches ray tracing during play (default with '
                             '--ambient-occlusion 1). 0 fixes the setting above for the run')
    parser.add_argument('--reflections', type=int, choices=[0, 1], default=0,
                        help='Screen-space reflections over the reflection probes (experimental)')
    parser.add_argument('--menu-preload', type=int, choices=[0, 1], default=0,
                        help='Preload menu pipelines and prioritise likely Continue work (requires level recipes)')
    parser.add_argument('--menu-read-ahead', type=int, choices=[0, 1], default=0,
                        help='Bound menu recipe read-ahead to 64 pending items')
    parser.add_argument('--successor-drain', type=int, choices=[0, 1], default=0,
                        help='Bound lookahead and avoid duplicate cache copies at measured transitions')
    parser.add_argument('--keep-menu-caches', type=int, choices=[0, 1], default=0,
                        help='Retain menu compiler caches instead of merging them during play')
    parser.add_argument('--device-staging-prewarm', type=int, choices=[0, 1], default=0,
                        help='Reserve staging memory at 1440p and 4K when device budget allows')
    parser.add_argument('--pad-snapshot', type=int, choices=[0, 1], default=0,
                        help='Sample the gamepad on the SDL window thread on Windows')
    parser.add_argument('--shader-dir', default=os.environ.get('ORDER1886_SHADER_DIR', ''),
                        help='Keep the shader caches in this folder instead of the state directory')
    parser.add_argument('--prepare-shaders', choices=['auto', '0', '1'], default='auto',
                        help='Build the shaders of every level before the game starts: auto does it once '
                             'after an install, update or driver change (needs --level-recipes 1)')
    parser.add_argument('--level-recipes', type=int, choices=[0, 1], default=0,
                        help='Record/preload pipelines for an explicitly selected level in the state folder')
    parser.add_argument('--reflection-coverage', type=int, choices=[0, 1], default=0,
                        help='Extend reflection material coverage; requires --reflections 1')
    parser.add_argument('--mailbox-pacing', type=int, choices=[0, 1], default=0,
                        help='Prefer Vulkan Mailbox where supported. New frames may replace queued frames.')
    parser.add_argument('--vsync', type=int, choices=[0, 1], default=1)
    parser.add_argument('--readbacks', choices=['relaxed', 'selective', 'precise'], default='relaxed',
                        help='GPU buffer readback policy; selective/precise are experimental and can add CPU waits')
    parser.add_argument('--performance-capture', type=int, choices=[0, 1], default=0,
                        help='Record frame times and slow-frame diagnostics in session logs')
    parser.add_argument('--show-fps', type=int, choices=[0, 1], default=0)
    parser.add_argument('--output-resolution', choices=OUTPUT_RESOLUTIONS, default='automatic',
                        help='Presented image size before it is fitted to the window; not an internal render size')
    parser.add_argument('--sharpness', type=int, choices=range(0, 101), default=0,
                        help='Sharpening strength in percent; 0 is off')
    parser.add_argument('--sharpener', choices=['rcas', 'nis', 'cas'], default='rcas',
                        help='Sharpening filter: AMD RCAS, NVIDIA Image Scaling NVSharpen, or AMD '
                             'FidelityFX CAS (experimental)')
    parser.add_argument('--anisotropy', type=int, choices=[1, 2, 4, 8, 16], default=1)
    parser.add_argument('--frames-queued', type=int, choices=[0, 1, 2], default=1,
                        help='Frames the GPU command thread may run ahead; 0 is unbounded')
    for name, default in (('overlay-frametime', 1), ('overlay-gpu', 0), ('overlay-cpu', 0),
                          ('overlay-memory', 0), ('async-shaders', 1), ('background-warmup', 0),
                          ('parallel-warmup', 0), ('speculative-readbacks', 0)):
        parser.add_argument('--' + name, type=int, choices=[0, 1], default=default)
    parser.add_argument('--live-controls', type=int, choices=[0, 1], default=0,
                        help='Let the running game re-read live-tuning.txt and live-settings.txt in the state folder')
    parser.add_argument('--mouse-look', type=int, choices=[0, 1], default=1)
    parser.add_argument('--mouse-sensitivity', type=int, default=100,
                        help='Mouse-to-stick sensitivity, 10 to 500 percent (default: 100)')
    parser.add_argument('--mouse-invert-y', type=int, choices=[0, 1], default=0)
    parser.add_argument('--keyboard-bindings', default='{}', help='JSON object mapping PS4 digital buttons to SDL key names')
    parser.add_argument('--controller-bindings', default='{}', help='JSON object mapping PS4 digital buttons to SDL gamepad button names')
    parser.add_argument('--mods-dir', default='', help='Folder containing explicitly selected asset mod folders')
    parser.add_argument('--mods-enabled', type=int, choices=[0, 1], default=0)
    parser.add_argument('--mods-order', default='[]', help='JSON list of enabled mod folder names; later entries win')
    parser.add_argument('--button-prompts', choices=prompts.SETS, default='playstation',
                        help="Button prompt artwork: the game's own, Xbox, or keyboard and mouse "
                             "(built from your game files on first use; keyboard applies its key layout)")
    parser.add_argument('--experimental-sr-dof', action='store_true',
                        help='Test the observed cinematic focus passes with DLSS Super Resolution. '
                             'Unverified. Unknown passes can drop the frame back to render size.')
    parser.add_argument('--motion-blur', dest='motion_blur_mode', choices=MOTION_BLUR_MODES,
                        help='Native post chain only. Off disables blur, high preserves the original. '
                             'Experimental low/medium scale the lens amount to 25/50 percent. '
                             'Auto divides it by the frame generation multiplier (1/2 at 2x, 1/4 at 4x) while '
                             'generated frames are presented.')
    parser.add_argument('--disable-effects', default='',
                        help='Comma-separated post effects to turn off in the prepared image ('
                             + ', '.join(post_effects.EFFECTS) + '); empty keeps them all')
    parser.add_argument('--patches', default='',
                        help='Comma-separated catalogued patch ids applied inside the prepared image; empty applies none')
    # Live switches the runtime honours through its own toggle file; both are experimental.
    parser.add_argument('--synchronous-recording', action='store_true',
                        help='Record Vulkan commands on the submitting thread instead of the '
                             'recording thread (experimental, unqualified)')
    parser.add_argument('--texture-update-locking', action='store_true',
                        help='Take the guest-fault mutex for texture update checks instead of '
                             'the lock-free flag check (experimental, unqualified)')
    # Opt-in runtime switches the launcher owns as settings. Without a flag the backend never
    # sees them and the launcher's toggle is decorative.
    parser.add_argument('--htile', action='store_true',
                        help='Opt in to the unqualified HTILE metadata adaptation')
    parser.add_argument('--in-game-menu', action='store_true',
                        help='Allow the in-game settings menu (unqualified for gameplay)')
    return parser


def seed_shader_pack(user, pack, ask=False):
    """Copy the release's advance-build lists into a state that does not have them yet.

    The launcher's Clean leaves `shaders-wiped`: nothing is copied back until preparation is asked for."""
    wiped = user / 'shaders-wiped'
    if ask:
        wiped.unlink(missing_ok=True)
    if wiped.exists():
        return
    for source in pack.rglob('*') if pack.is_dir() else ():
        destination = user / 'level-recipes' / source.relative_to(pack)
        if source.is_file() and not destination.exists():
            destination.parent.mkdir(parents=True, exist_ok=True)
            partial = destination.with_name(destination.name + '.part')
            shutil.copyfile(source, partial)
            partial.replace(destination)


def display_driver():
    try:
        return subprocess.check_output(['nvidia-smi', '--query-gpu=driver_version', '--format=csv,noheader'],
                                       text=True, timeout=15,
                                       creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0)).strip()
    except (OSError, subprocess.SubprocessError):
        return ''


def registry_gpus():
    """PCI display adapters and their driver versions from the registry, for the cards
    nvidia-smi does not know; '' when none can be read."""
    if os.name != 'nt':
        return ''
    import winreg
    path = r'SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
    found = set()
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path) as adapters:
            for index in range(winreg.QueryInfoKey(adapters)[0]):
                try:
                    with winreg.OpenKey(adapters, winreg.EnumKey(adapters, index)) as adapter:
                        value = lambda name: str(winreg.QueryValueEx(adapter, name)[0])
                        if value('MatchingDeviceId').lower().startswith('pci\\'):
                            found.add(f"{value('DriverDesc')} {value('DriverVersion')}")
                except OSError:
                    continue
    except OSError:
        return ''
    return '; '.join(sorted(found))


def display_gpu(env=None):
    """The graphics card for the preparation stamp and the build identity, with the adapter
    chosen by ORDER1886_GPU_UUID; '' when nothing is known."""
    try:
        names = subprocess.check_output(['nvidia-smi', '--query-gpu=name', '--format=csv,noheader'],
                                        text=True, timeout=15,
                                        creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except (OSError, subprocess.SubprocessError):
        names = ''
    names = '; '.join(names.split('\n')).strip('; ') or registry_gpus()
    return ' '.join(filter(None, (names, (env or {}).get('ORDER1886_GPU_UUID'))))


# Shader building and preparation show their bar in a small window at the corner of the desktop.
# The full-size one opened behind the launcher (Windows gives a launched program no focus), which
# covered the bar in its middle.
SHADER_WINDOW = {'ORDER1886_BACKGROUND_WINDOW': '1'}


# The renderer's verdict on a store that opens but has no lists: another card's or driver's is new.
NO_LEVEL_LISTS = 'Shader preparation: failed, no level list'


def recorded_lists(shaders):
    """True when the store the renderer used last has a level list with an entry. Lists of another
    card's or driver's store beside it do not count: nothing is prepared from them."""
    import order1886_build_shaders as builder

    def has_entry(path):
        with path.open('rb') as f:
            f.readline()  # the header
            return bool(f.readline())

    return any(builder.current_store(shaders, path.parent) and has_entry(path)
               for path in (shaders / 'level-recipes').rglob('*.recipe'))


def prepare_shaders(mode, command, env, log, marker, runtime_sha256, timeout=0, stop_file=None,
                    build=None):
    """Run the runtime's preparation screen if this build, driver and card have not been prepared.

    When preparation was asked for and the renderer finds no lists in its store, `build` (if the
    release can) makes them and preparation runs once more.
    Returns None when the game may start, otherwise the exit code to stop with."""
    key = {'runtime_sha256': runtime_sha256, 'driver': display_driver(), 'gpu': display_gpu(env)}
    try:
        stored = json.loads(marker.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        stored = None
    # A stamp written before the card was part of it is accepted once and completed.
    older = {name: key[name] for name in ('runtime_sha256', 'driver')}
    done = stored in (key, older)
    # Debug mode (configs/debug-mode): keep the shaders an earlier engine build prepared.
    if not done and (ROOT / 'configs' / 'debug-mode').is_file() and isinstance(stored, dict):
        done = all(stored.get(name) in (None, key[name]) for name in ('driver', 'gpu'))
    if mode == '0' or (mode == 'auto' and done):
        if mode == 'auto' and stored != key:
            with contextlib.suppress(OSError):
                marker.write_text(json.dumps(key), encoding='utf-8')
        return None

    def attempt():
        # Said for each run: the launcher shows the step from this line.
        emit_status('Shader preparation: preparing the shaders, see the small window in the corner.')
        result = run_process(command, {**env, **SHADER_WINDOW, 'ORDER1886_PREPARE_SHADERS': '1'}, log,
                             timeout, stop_file)
        return result, Path(log).read_text(encoding='utf-8', errors='replace')

    result, said = attempt()
    if NO_LEVEL_LISTS in said and mode == '1' and build:
        # The first preparation after a driver change: the build's own record still named the old
        # store, until the renderer noted the new one just now.
        emit_status('Shader preparation: the shader store for this graphics card and driver is new; building it.')
        stopped = build()
        if stopped is not None:
            return stopped
        result, said = attempt()
    if 'Shader preparation: failed' in said:
        # Not recorded as prepared. An explicit request reports it; otherwise the game still
        # starts and builds its shaders while it runs.
        if NO_LEVEL_LISTS in said:
            emit_status('Shader preparation failed: the shader store for this graphics card and driver has no '
                        'shader lists. Choose Prepare shaders again; if it fails again, play first so that '
                        f'they are recorded. Log: {log}', error=True)
        else:
            emit_status(f'Shader preparation failed: the shader store could not be used. Log: {log}', error=True)
        return (result['exit_code'] or 1) if mode == '1' else None
    if 'Shader preparation: finished' not in said or result.get('stop_requested'):
        emit_status(f'Shader preparation did not finish, so the game was not started. Log: {log}', error=True)
        if reason := stop_reason(log):
            emit_status(reason, error=True)
        return result['exit_code'] or 1
    refused = re.search(r'Shader preparation: finished, \d+ levels, (\d+) refused', said)
    if refused and int(refused[1]):
        emit_status(f'Shader preparation failed: {refused[1]} levels were refused, so not all shaders were '
                    f'created. Log: {log}', error=True)
        return (result['exit_code'] or 1) if mode == '1' else None
    marker.write_text(json.dumps(key), encoding='utf-8')
    emit_status('Shader preparation: done, starting the game.')
    return None


def build_shaders(args, game, shaders, command, env, log, runtime_sha256):
    """Make the shader store from the game files and the release's table before preparing.

    Returns None when preparation may go on, otherwise the exit code to stop with."""
    table = ROOT / 'bin' / '_internal' / 'shader-table' / 'shaders.table'
    if not table.is_file():
        return None
    if shaders == game or game in shaders.parents:
        raise ValueError('The shader folder must be outside the game folder.')
    library = ROOT / 'bin' / '_internal' / 'pylib'  # the release's copy of the unicorn package
    if library.is_dir():
        sys.path.insert(0, str(library))
        os.environ['PYTHONPATH'] = os.pathsep.join(filter(None, [str(library), os.environ.get('PYTHONPATH')]))
    import order1886_build_shaders as builder

    def run(extra, budget):
        result = run_process(command, {**env, **SHADER_WINDOW, **extra}, log, budget + 60, args.stop_file)
        if result['stop_requested']:
            raise RuntimeError('Cancelled while building shaders.')
        return result['exit_code']

    work = argparse.Namespace(table=table, game_dir=game.resolve(), shader_dir=shaders.resolve(),
                              jobs=int(env.get('ORDER1886_REBUILD_THREADS')
                                       or max(1, min(8, (os.cpu_count() or 2) // 2))),
                              seconds=int(args.timeout))
    identity = {'table': builder.digest(table), 'runtime': runtime_sha256,
                'variant': [str(args.reflections), str(args.reflection_coverage)], 'gpu': display_gpu(env)}
    emit_status(f'Build log: {log}')
    code = builder.build(work, run, identity)
    if code:
        emit_status('Shader building did not finish, so the game was not started.', error=True)
        return code
    return None


def unready_files(root):
    """Program files of the package that are not there yet or cannot be read in full."""
    try:
        listed = json.loads((root / 'package-manifest.json').read_text(encoding='utf-8'))['files']
    except (OSError, ValueError, KeyError):
        return []  # not a package
    waiting = []
    for entry in listed:
        name = entry['path']
        if not name.startswith(('bin/', 'scripts/')):
            continue
        try:
            if name.startswith('scripts/') and name.endswith('.py'):
                if hashlib.sha256((root / name).read_bytes()).hexdigest() != entry['sha256'].lower():
                    waiting.append(name)
            else:
                with (root / name).open('rb'):
                    pass
        except OSError:
            waiting.append(name)
    return waiting


def wait_for_package(root=ROOT, stop_file=None, quiet=60, pause=2):
    """Wait while the package is still being extracted or an antivirus scan holds its files.

    Gives up waiting once nothing has changed for `quiet` seconds, so that a file the player
    removed or replaced does not stop the game. Returns False when the player pressed Stop."""
    waiting, said = unready_files(root), False
    changed = time.monotonic()
    while waiting:
        if stop_file and Path(stop_file).exists():
            return False
        if not said:
            said = True
            emit_status('STOP: Some program files are still being extracted or scanned. '
                        'Please wait; it continues by itself.')
        if time.monotonic() - changed >= quiet:
            emit_status(f'STOP: {len(waiting)} program file(s) are missing or changed, for example '
                        f'{waiting[0]}. If something fails, extract the zip again.')
            break
        time.sleep(pause)
        latest = unready_files(root)
        if latest != waiting:
            waiting, changed = latest, time.monotonic()
    return True


def main(argv=None):
    parser = argument_parser()
    args = parser.parse_args(argv)
    if not wait_for_package(stop_file=args.stop_file):
        emit_status('Cancelled before preparation.')
        return 130
    # The player's folder choices override the launch defaults.
    args.game_dir = Path(os.environ.get('ORDER1886_GAME_DIR') or args.game_dir)
    args.state_dir = Path(os.environ.get('ORDER1886_STATE_DIR') or args.state_dir)
    bindings = os.environ.get('ORDER1886_KEY_BINDINGS_FILE')
    if bindings:
        # {"keyboard": {...}, "controller": {...}}, the same maps as the two options.
        try:
            chosen = json.loads(Path(bindings).read_text(encoding='utf-8'))
            for kind in ('keyboard', 'controller'):
                if kind in chosen:
                    setattr(args, kind + '_bindings', json.dumps(chosen[kind]))
        except (OSError, ValueError, TypeError) as error:
            parser.error(f'key bindings file: {error}')
    try:
        args.temporal = resolve_temporal(args.temporal, args.runtime)
        validate_ray_traced_ambient(vars(args))
        validate_ray_tracing_keys(vars(args))
        validate_player_enhancements(vars(args))
        if args.prepare_shaders == '1' and not args.level_recipes:
            raise ValueError('--prepare-shaders requires --level-recipes 1')
        dlss_output_size(vars(args))
        disabled_effects, added = post_effect_selection(vars(args))
        neural_environment(vars(args), os.environ)
        frame_generation_environment(vars(args))
        frame_warp_environment(vars(args), os.environ)
        int8_environment(vars(args), os.environ)
    except ValueError as error:
        parser.error(str(error))
    if not 10 <= args.mouse_sensitivity <= 500:
        parser.error('--mouse-sensitivity must be from 10 to 500')
    if not math.isfinite(args.timeout) or args.timeout < 0:
        parser.error('--timeout must be a finite nonnegative number')
    try:
        for kind in ('keyboard', 'controller'):
            mapping = json.loads(getattr(args, kind + '_bindings'))
            inputs.validate(mapping, kind)
            setattr(args, kind + '_bindings', mapping)
        if args.button_prompts == 'keyboard':
            # The keyboard prompts draw these keys, so the game must use the same layout.
            args.keyboard_bindings = prompts.keyboard_bindings()
            inputs.validate(args.keyboard_bindings, 'keyboard')
        args.mods_dir = str(mods.resolve_root(args.mods_dir, ROOT))
        game, user = mods.safe_path(args.game_dir), mods.safe_path(args.state_dir)
        mods.safe_path(user / 'session.lock')
        if args.mods_dir:
            mod_root = mods.safe_path(args.mods_dir)
            if user == mod_root or mod_root in user.parents:
                raise ValueError('State directory must be outside the mod source folder.')
    except (OSError, ValueError) as error:
        emit_status(f'The Order: {error}', error=True)
        return 2
    if user == game or game in user.parents:
        emit_status('State directory must be outside the game folder.', error=True)
        return 2
    if args.level_recipes:
        seed_shader_pack(Path(args.shader_dir) if args.shader_dir else user, ROOT / 'shader-pack',
                         args.prepare_shaders == '1')
    diagnostic_log = user / 'logs/backend.log'
    try:
        guest_arguments = scene.arguments(args.level, args.checkpoint, args.frame_rate)
        if args.msaa != resolution.RETAIL_MSAA:
            guest_arguments += ['-msaa', str(args.msaa)]  # the game's own option
        user.mkdir(parents=True, exist_ok=True)
        with session_lock(user):
            mod_order = json.loads(args.mods_order)
            mods.validate_config(args.mods_dir, bool(args.mods_enabled), mod_order)
            metadata = inspect_game(game)
            if args.stop_file and args.stop_file.exists():
                emit_status('Cancelled before preparation.', fallback=diagnostic_log)
                return 130
            emit_status(f'{metadata["TITLE"]} | {metadata["TITLE_ID"]} | APP_VER {metadata.get("APP_VER")} | VERSION {metadata.get("VERSION")}', fallback=diagnostic_log)
            if editions.experimental(metadata['TITLE_ID']):
                emit_status(f'{metadata["TITLE_ID"]} is an experimental edition: only '
                            f'{editions.VERIFIED_TITLE_ID} has been run with a real dump. If it fails, '
                            'report it with logs/last-run.json and the newest log.', fallback=diagnostic_log)
            language = editions.system_language(metadata['TITLE_ID'], args.system_language)
            if language != args.system_language:
                emit_status(f'{metadata["TITLE_ID"]} has no assets for system language {args.system_language}; '
                            f'using {language}.', fallback=diagnostic_log)
                args.system_language = language
            runtime = None if args.prepare_only else find_runtime(args.runtime)
            if not args.prepare_only and runtime is None:
                raise ValueError('Order runtime not found in this installation. Build build.sh or explicitly select a runtime in Settings.')
            if runtime is not None:
                validate_input_settings(runtime, vars(args))
                post_effect_environment(runtime, vars(args))
            if args.frame_rate != 30:
                emit_status(timing.recipe(args.frame_rate)['warning'], fallback=diagnostic_log)
            if args.aspect_ratio == '16:9':
                emit_status(display.WARNING, fallback=diagnostic_log)
            if args.render_width != resolution.NATIVE_WIDTH:
                emit_status(resolution.WARNING, fallback=diagnostic_log)
            if args.shadow_quality != 'original':
                emit_status(shadows.WARNING, fallback=diagnostic_log)
            selected = [name.strip() for name in str(args.patches).split(',') if name.strip()]
            if added:
                emit_status('DLSS Super Resolution turns these post effects off: ' + ', '.join(added),
                            fallback=diagnostic_log)
            if disabled_effects:
                emit_status(post_effects.WARNING, fallback=diagnostic_log)
            prepared = prepare_game(game, GAMEDATA / 'prepared', frame_rate=args.frame_rate,
                                    aspect_ratio=args.aspect_ratio, patches=selected,
                                    disabled_effects=disabled_effects, render_width=args.render_width, scene_access=bool(guest_arguments),
                                    shadow_quality=args.shadow_quality, msaa=args.msaa)
            if args.level:
                scene.verify_identifiers(GAMEDATA / 'prepared/eboot.elf', args.level, args.checkpoint)
            if not resolution.is_original(args.render_width, args.msaa) and not (
                    prepared.get('resolution_profile', {}).get('applied') is True
                    and prepared['resolution_profile'].get('recipe_sha256') == resolution.recipe_sha256(args.render_width, args.aspect_ratio, args.msaa)):
                raise ValueError('A non-original render size requires a verified prepared resolution recipe')
            if args.shadow_quality != 'original' and not (
                    prepared.get('shadow_profile', {}).get('applied') is True
                    and prepared['shadow_profile'].get('recipe_sha256') == shadows.recipe_sha256(
                        args.shadow_quality, args.render_width, args.aspect_ratio, args.msaa)):
                raise ValueError('A non-original shadow quality requires a verified prepared shadow recipe')
            if disabled_effects and not (prepared.get('post_effects_profile', {}).get('applied') is True
                    and prepared['post_effects_profile'].get('recipe_sha256') == post_effects.recipe_sha256(disabled_effects)):
                raise ValueError('Turning post effects off requires a verified prepared post-effect recipe')
            if args.aspect_ratio == '16:9' and not (prepared.get('display_profile', {}).get('applied') is True
                    and prepared['display_profile'].get('source_verified') is True
                    and prepared['display_profile'].get('recipe_sha256') == display.recipe_sha256('16:9')):
                raise ValueError('Full-screen 16:9 requires a verified prepared aspect recipe')
            if args.frame_rate != 30 and not (prepared.get('frame_rate_profile', {}).get('applied') is True
                    and prepared['frame_rate_profile'].get('source_verified') is True
                    and prepared['frame_rate_profile'].get('engine_fps') == args.frame_rate
                    and prepared['frame_rate_profile'].get('host_fps_limit') == args.frame_rate
                    and prepared['frame_rate_profile'].get('recipe_sha256') == timing.recipe_sha256(args.frame_rate)):
                raise ValueError(f'{timing.FEATURES[args.frame_rate]} requires a verified prepared timing recipe')
            if args.prepare_only:
                return 0
            write_runtime_config(user, vars(args))
            # Use the supplied official emblem for the runtime window as well.
            try:
                from PIL import Image
                bundled_icon = Path(getattr(sys, '_MEIPASS', ROOT)) / 'launcher/order1886/app-icon.png'
                with Image.open(bundled_icon if bundled_icon.is_file() else game / 'sce_sys/icon0.png') as icon:
                    icon.convert('RGB').save(user / 'window_icon.bmp')
            except (ImportError, OSError):
                pass
            if not args.check_imports:
                save_backup.backup(save_dir())
            env = runtime_environment(runtime, user, vars(args))
            save_dir().mkdir(parents=True, exist_ok=True)
            env['ORDER1886_SAVE_DIR'] = str(save_dir())
            if args.check_imports:
                env = {name: value for name, value in env.items()
                       if name not in INT8_VARIABLES and name not in MFG_VARIABLES}
            else:
                env = prepare_int8(env, user, functools.partial(emit_status, fallback=diagnostic_log))
                env = prepare_mfg(env, user, functools.partial(emit_status, fallback=diagnostic_log))
                # Warnings only: nothing here stops or changes the run.
                if available_threads() < MIN_THREADS:
                    emit_status(f'Processor: fewer than {MIN_THREADS} hardware threads; the game is expected '
                                'to run far below its frame rate.', fallback=diagnostic_log)
                if warning := guest_memory.memory_warning(env.get('ORDER1886_DMEM_MB'),
                                                          guest_memory.available_commit_mb(),
                                                          env.get('ORDER1886_FLEX_SPAN_MB')):
                    emit_status(warning, fallback=diagnostic_log)
            mode = 'imports' if args.check_imports else 'boot'
            stamp = dt.datetime.now(dt.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
            logs = user / 'logs'
            logs.mkdir(exist_ok=True)
            log = logs / f'{stamp}-{mode}.log'
            if mode == 'boot':
                # The runtime writes each long frame immediately, even on a forced stop.
                env['ORDER1886_STALL_CSV'] = str(logs / f'{stamp}-stalls.csv')
            prompt_files = [] if args.check_imports else prompts.prepare(
                game, user, args.button_prompts, log=lambda line: emit_status(line, fallback=diagnostic_log))
            mounted_game = mods.build_overlay(game, user, args.mods_dir,
                                             bool(args.mods_enabled) and not args.check_imports, mod_order,
                                             extra=prompt_files)
            command = build_command(runtime, GAMEDATA / 'prepared/boot-linked.bin', mounted_game, user, args.check_imports)
            if guest_arguments:
                for argument in guest_arguments:
                    command.extend(["--guest-arg", argument])
            timing_values = timing_profile(vars(args))
            report = {'scene_selection': {'level': args.level, 'checkpoint': args.checkpoint, 'instrumented': bool(args.level)}, 'mode': mode, 'started_utc': stamp, **runtime_identity(runtime),
                      'game': str(game), 'mounted_game': str(mounted_game),
                      'button_prompts': args.button_prompts,
                      'mods': {'enabled': bool(args.mods_enabled) and not args.check_imports,
                               'folder': args.mods_dir, 'order': mod_order},
                      'title_id': metadata['TITLE_ID'], 'image_sha256': prepared['image_sha256'],
                      'game_metadata': {key: metadata.get(key) for key in
                                        ('TITLE', 'TITLE_ID', 'APP_VER', 'VERSION', 'INSTALL_DIR_SAVEDATA', 'SYSTEM_VER')},
                      'shader_cache_abi': SHADER_CACHE_ABI,
                      'log': str(log), 'status': 'running', 'gameplay_verified': False,
                      'command': command, 'config_sha256': sha256(user / 'runtime.ini'),
                      'runtime_environment': {k: v for k, v in env.items() if k.startswith('ORDER1886_')},
                       'frame_rate_profile': prepared.get('frame_rate_profile'),
                       'display_profile': prepared.get('display_profile'),
                       'post_effects_profile': prepared.get('post_effects_profile'),
                       'configuration': {
                           'timing': timing_values,
                           'catalogue_patches': prepared.get('catalogue_patches', []),
                           'switches': {
                               'htile_unqualified': bool(getattr(args, 'htile', False)),
                               'in_game_menu': bool(getattr(args, 'in_game_menu', False)),
                               'readbacks': args.readbacks,
                               'effect_toggles': effect_toggle_mask(runtime, vars(args)),
                           },
                       },
                       'settings': {'display_mode': args.display_mode, 'vsync': args.vsync,
                                    'show_fps': args.show_fps, 'presentation_filter': args.presentation_filter,
                                    'performance_capture': bool(args.performance_capture),
                                    'frame_rate': args.frame_rate,
                                    'fps_limit': timing_values['fps_limit'],
                                    'aspect_ratio': args.aspect_ratio, 'render_width': args.render_width,
                                    'shadow_quality': args.shadow_quality, 'msaa': args.msaa,
                                    'temporal': args.temporal, 'dlss_preset': args.dlss_preset,
                                    'reflex': args.reflex, 'sharpener': args.sharpener,
                                    'frame_generation': args.frame_generation,
                                    **({'fg_provider': args.fg_provider} if args.fg_provider not in (None, 'dlss') else {}),
                                    'motion_blur_mode': args.motion_blur_mode,
                                    'experimental_sr_dof': args.experimental_sr_dof,
                                    'fg_hudless': args.fg_hudless,
                                    'frame_warp': args.frame_warp,
                                    'frame_warp_reach': args.frame_warp_reach,
                                    'sr_mip_bias': args.sr_mip_bias,
                                    'sr_motion_repair': args.sr_motion_repair,
                                    'neural_rendering': args.neural_rendering,
                                    'neural_strength': args.neural_strength,
                                    'neural_style': args.neural_style,
                                    'neural_scale': args.neural_scale,
                                    'neural_passes': args.neural_passes,
                                    'ambient_occlusion': args.ambient_occlusion,
                                    'ray_traced_ambient': args.ray_traced_ambient,
                                    'ray_tracing_switch': args.ray_tracing_switch,
                                    'reflections': args.reflections,
                                    'level_recipes': args.level_recipes,
                                    'menu_preload': args.menu_preload,
                                    'pad_snapshot': args.pad_snapshot,
                                    'menu_read_ahead': args.menu_read_ahead,
                                    'keep_menu_caches': args.keep_menu_caches,
                                    'successor_drain': args.successor_drain,
                                    'device_staging_prewarm': env.get('ORDER1886_DEVICE_STAGING_PREWARM'),
                                    'mailbox_pacing': args.mailbox_pacing,
                                    'reflection_coverage': args.reflection_coverage,
                                    'system_language': args.system_language,
                                    **graphics_settings(vars(args))}}
            write_json(logs / 'last-run.json', report)
            emit_status(f'Log: {log}', fallback=diagnostic_log)
            emit_status(f'Runtime: {report["runtime"]} | SHA256 {report["runtime_sha256"]}', fallback=diagnostic_log)
            emit_status('Experimental compatibility run. Gameplay and performance are not yet verified.', fallback=diagnostic_log)
            try:
                shaders = user
                if args.shader_dir:
                    shaders = Path(args.shader_dir).resolve()
                    (shaders / 'driver').mkdir(parents=True, exist_ok=True)
                    env['ORDER1886_SHADER_DIR'] = str(shaders)
                    env['__GL_SHADER_DISK_CACHE_PATH'] = str(shaders / 'driver')
                build = functools.partial(build_shaders, args, game, shaders, command, env,
                                          log.with_name(log.stem + '-build.log'), report['runtime_sha256'])
                if args.prepare_shaders == '1' and args.level_recipes and not args.check_imports:
                    (shaders / 'shaders-prepared.json').unlink(missing_ok=True)
                    stopped = build()
                    if stopped is not None:
                        return stopped
                # Preparation builds from recorded lists: a release's own pack, built above, or recorded in play.
                recorded = recorded_lists(shaders)
                if args.prepare_shaders == '1' and not recorded:
                    emit_status('Shader preparation failed: there are no shader lists for this graphics card and '
                                'driver, so nothing was prepared and the game was not started.', error=True,
                                fallback=diagnostic_log)
                    return 1
                if args.level_recipes and not args.check_imports and recorded:
                    stopped = prepare_shaders(args.prepare_shaders, command, env,
                                              log.with_name(log.stem + '-shaders.log'),
                                              shaders / 'shaders-prepared.json', report['runtime_sha256'],
                                              args.timeout, args.stop_file,
                                              build if (ROOT / 'bin' / '_internal' / 'shader-table' / 'shaders.table').is_file() else None)
                    if stopped is not None:
                        return stopped
                report.update(run_process(command, env, log, args.timeout or (60 if args.check_imports else 0), args.stop_file))
            except (OSError, KeyboardInterrupt) as error:
                report.update(status='interrupted' if isinstance(error, KeyboardInterrupt) else 'launch_failed',
                              exit_code=130 if isinstance(error, KeyboardInterrupt) else 2,
                              stop_reason=str(error) or 'Interrupted', timed_out=False)
                write_json(log.with_suffix('.json'), report)
                write_json(logs / 'last-run.json', report)
                emit_status(f'Runtime {report["status"]}: {report["stop_reason"]}', error=True, fallback=diagnostic_log)
                return report['exit_code']
            tail = log.read_text(encoding='utf-8', errors='replace')
            missing = re.search(r'Imports: (\d+) missing', tail)
            report['missing_imports'] = int(missing[1]) if missing else None
            stops = [line for line in tail.splitlines() if 'STOP:' in line or 'unresolved' in line.lower()]
            closed = [line for line in tail.splitlines() if line.startswith('Window: closed by user')]
            report['stop_reason'] = stops[-1] if stops else closed[-1] if closed else None
            report['status'] = ('timed_out' if report['timed_out'] else
                                'stopped' if report.get('stop_requested') else
                                'failed' if report['exit_code'] else 'process_exited')
            write_json(log.with_suffix('.json'), report)
            write_json(logs / 'last-run.json', report)
            if missing:
                emit_status(f'Import audit: {report["missing_imports"]} missing.', fallback=diagnostic_log)
            if report['stop_reason']:
                emit_status(report['stop_reason'], fallback=diagnostic_log)
            emit_status(f'Runtime {report["status"]}; exit {report["exit_code"]}. Log: {log}', fallback=diagnostic_log)
            return report['exit_code']
    except (OSError, ValueError, RuntimeError) as error:
        emit_status(f'The Order: {error}', error=True, fallback=diagnostic_log)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
