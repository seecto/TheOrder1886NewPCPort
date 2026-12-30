# SPDX-License-Identifier: GPL-2.0-or-later
"""The two files a running game re-reads, and which player settings reach it through them.

The runtime takes ORDER1886_RT_TUNING (ambient occlusion, gpu/.../vk_order_ao.cpp) and
ORDER1886_LIVE_SETTINGS (gpu/shim/ps4_settings.cpp, PollLive) as "name value" lines. A setting
belongs here only when the runtime reads it again while the game runs.
"""
import os
from pathlib import Path
import time

TUNING_FILE = 'live-tuning.txt'
SETTINGS_FILE = 'live-settings.txt'
# NVIDIA Reflex choice to the runtime's number. "auto" is on where the driver offers Reflex; the
# runtime ignores the mode where it does not.
REFLEX_MODES = {'off': 0, 'on': 1, 'boost': 2, 'auto': 1}

# name, label, what it does, low, high, step, default
AO_SETTINGS = [
    ('power', 'Strength', 'How dark covered places get.', 0.1, 6.0, 0.1, 1.2),
    ('length', 'Ray length (m)', 'How far a surface looks for things covering it.', 0.05, 5.0, 0.05, 0.6),
    ('rays', 'Rays per pixel', 'More is smoother and costs frame rate.', 1, 16, 1, 2),
    ('specular', 'Effect on reflections', 'How much shine is dimmed in covered places.', 0.0, 1.0, 0.05, 0.8),
    ('march', 'Fine detail (m)', 'Contact detail taken from the picture itself.', 0.0, 0.5, 0.01, 0.08),
    ('normals', 'Edge sharpness', 'How strictly smoothing keeps to one surface.', 1, 128, 1, 32),
    ('passes', 'Smoothing passes', 'Two is smoother, one is sharper.', 1, 2, 1, 2),
    ('radius', 'Fallback radius (m)', 'Used only where the rays have no scene.', 0.05, 5.0, 0.05, 0.7),
]
AO_PRESETS = {
    'Default': {},
    'Deeper': {'power': 2.2, 'length': 1.2, 'rays': 4},
    'Dramatic': {'power': 4.0, 'length': 3.0, 'rays': 4},
}

# Launcher keys whose change a supporting runtime shows without a restart.
LIVE_KEYS = frozenset(('display_mode', 'vsync', 'sharpness', 'frames_queued', 'show_fps', 'overlay_frametime',
                       'overlay_gpu', 'overlay_cpu', 'overlay_memory', 'fps_cap', 'mouse_look',
                       'mouse_sensitivity', 'mouse_invert_y', 'ray_traced_ambient', 'reflection_strength',
                       'reflex', 'sharpener', 'frame_generation', 'fg_hudless', 'frame_warp',
                       'frame_warp_reach', 'neural_rendering',
                       'neural_strength', 'neural_style',
                       'neural_detail', 'neural_local_tone', 'neural_skin', 'neural_auto_mask', 'neural_preset',
                       'neural_scale', 'neural_passes',
                       *('ao_' + item[0] for item in AO_SETTINGS)))


def preset_values(name):
    """A preset as launcher settings: every ambient occlusion number, defaults included."""
    chosen = AO_PRESETS[name]
    return {'ao_' + item[0]: chosen.get(item[0], item[6]) for item in AO_SETTINGS}


def replace_file(path, text):
    """Whole file at once: the game never sees half of it."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    part = path.with_name(path.name + '.part')
    part.write_text(text, encoding='ascii')
    for attempt in range(20):
        try:
            os.replace(part, path)
            return
        except PermissionError:  # Windows: the game has it open for this instant
            if attempt == 19:
                raise
            time.sleep(0.02)


def tuning_text(values, ambient=True):
    """Without ambient the runtime keeps the occlusion state its own launch gave it."""
    lines = [f'ambient {int(bool(values.get("ray_traced_ambient", True)))}\n'] if ambient else []
    lines += [f'{item[0]} {float(values.get("ao_" + item[0], item[6])):g}\n' for item in AO_SETTINGS]
    lines.append(f'reflections {float(values.get("reflection_strength", 1.0)):g}\n')
    return ''.join(lines)


def neural_lines(values):
    """Neural rendering's lines, for the settings the caller has."""
    names = {'neural_rendering': 'nr', 'neural_strength': 'nr_strength', 'neural_detail': 'nr_detail',
             'neural_local_tone': 'nr_local_tone', 'neural_auto_mask': 'nr_auto_mask',
             'neural_scale': 'nr_scale', 'neural_passes': 'nr_passes'}
    lines = {name: int(values[key]) for key, name in names.items() if key in values}
    if 'neural_style' in values:
        lines['nr_style'] = ('standard', 'natural', 'cinematic').index(values['neural_style'])
    if 'neural_preset' in values:
        lines['nr_preset'] = ('auto', 'A', 'B').index(values['neural_preset'])
    if 'neural_skin' in values:
        lines['nr_skin'] = -1 if values['neural_skin'] == 'auto' else int(values['neural_skin'])
    return lines


def settings_text(values, engine_fps):
    """The runtime.ini spellings. engine_fps is the running game's rate: the cap only throttles it."""
    cap = int(values.get('fps_cap', 120))
    memory = int(bool(values.get('overlay_memory', False)))
    sharpness = int(values.get('sharpness', 0))
    lines = {'display_mode': values.get('display_mode', 'borderless'),
             'vsync': int(bool(values.get('vsync', True))),
             'fps_limit': cap if engine_fps == 0 else min(engine_fps, cap),
             'frames_queued': int(values.get('frames_queued', 1)),
             'rcas': int(sharpness > 0), 'rcas_strength': sharpness,
             'show_fps': int(bool(values.get('show_fps', False))), 'overlay_fps': 1,
             'overlay_frametime': int(bool(values.get('overlay_frametime', True))),
             'overlay_gpu': int(bool(values.get('overlay_gpu', False))),
             'overlay_cpu': int(bool(values.get('overlay_cpu', False))),
             'overlay_ram': memory, 'overlay_vram': memory,
             'mouse_look': int(bool(values.get('mouse_look', True))),
             'mouse_sensitivity': int(values.get('mouse_sensitivity', 100)),
             'mouse_invert_y': int(bool(values.get('mouse_invert_y', False)))}
    # Only when the caller has the setting: otherwise the launch's own --reflex choice stands.
    if 'reflex' in values:
        lines['reflex'] = REFLEX_MODES[values['reflex']]
    if 'frame_generation' in values:
        lines['fg'] = int(values['frame_generation'])
    if 'fg_hudless' in values:
        lines['fg_hudless'] = int(values['fg_hudless'])
    if 'frame_warp' in values:
        lines['fw'] = int(values['frame_warp'])
    if 'frame_warp_reach' in values:
        lines['fw_reach'] = values['frame_warp_reach']
    if 'sharpener' in values:
        lines['sharpener'] = values['sharpener']
    lines.update(neural_lines(values))
    return ''.join(f'{name} {value}\n' for name, value in lines.items())


def write_files(state, values, engine_fps, ambient=True):
    replace_file(Path(state) / TUNING_FILE, tuning_text(values, ambient))
    replace_file(Path(state) / SETTINGS_FILE, settings_text(values, engine_fps))
