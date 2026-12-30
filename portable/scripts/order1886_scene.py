# SPDX-License-Identifier: GPL-2.0-or-later
"""Opt-in development scene entry. No original executable or save is modified.

Instruction recipes and engine interface recovered by saxons-kicks/theorder1886-port,
GPL-2.0, commit 4270135b99a32788b2fa4429fe85b76f38e2d5c9:
docs/ENGINE_RE.md and patches/TheOrder1886-Orbis.xml (Command Line - Game Arguments).
This adaptation intentionally includes no renderer or gameplay changes.
"""
import hashlib
from pathlib import Path
import re
import struct

SOURCE_SHA256 = 'a8ce5fe151573dca0b3951e1edfd608b3e027b53cc30761f7805e44c9d9ddec0'
EDITS = (
    (0x1fd12e, bytes.fromhex('48 8d 35 f1 55 28 01'), bytes.fromhex('48 8b 35 cb dc 45 01')),
    (0x298203, bytes.fromhex('85 db 0f 8e 27 01 00 00 45 31 ff 66 90'),
     bytes.fromhex('83 fb 01 0f 8e 26 01 00 00 6a 01 41 5f')),
)


# Typed symbol inventory from the pinned ENGINE_RE table plus verified frontend.
LEVEL_CHECKPOINTS = {
    'pro_020_westminster': ('pro_020_checkpoint_005', 'pro_020_checkpoint_010', 'pro_020_checkpoint_030'),
    'may_010_intro': ('may_010_checkpoint_010', 'may_010_checkpoint_020'),
    'may_020_plaza': ('may_020_checkpoint_010', 'may_020_checkpoint_020', 'may_020_checkpoint_030', 'may_020_checkpoint_040'),
    'may_035_street_end': ('may_035_checkpoint_010', 'may_035_checkpoint_020'),
    'may_040_atrium': ('may_040_checkpoint_010', 'may_040_checkpoint_030', 'may_040_checkpoint_060'),
    'may_050_courtyard': ('may_050_checkpoint_010',),
    'may_060_underground': ('may_060_checkpoint_010', 'may_060_checkpoint_020', 'may_060_checkpoint_040'),
    'may_070_chase': ('may_070_checkpoint_010',),
    'may_100_mopup': ('may_100_checkpoint_010',),
    'wmp_010_roundtable': ('wmp_010_checkpoint_010', 'wmp_010_checkpoint_015'),
    'wmp_020_lobby': ('wmp_020_checkpoint_010',),
    'tsl_020_teslaslab': ('tsl_020_checkpoint_010', 'tsl_020_checkpoint_020', 'tsl_020_checkpoint_030', 'tsl_020_checkpoint_035'),
    'wch_010_arrival': ('wch_010_checkpoint_005', 'wch_010_checkpoint_010'),
    'wch_020_slums': ('wch_020_checkpoint_005', 'wch_020_checkpoint_015', 'wch_020_checkpoint_025'),
    'wch_030_brothel': ('wch_030_checkpoint_010', 'wch_030_checkpoint_015'),
    'wch_070_rooftops': ('wch_070_checkpoint_010', 'wch_070_checkpoint_015'),
    'wch_080_ambush': ('wch_080_checkpoint_005', 'wch_080_checkpoint_010', 'wch_080_checkpoint_013'),
    'wch_090_escape': ('wch_090_checkpoint_005',),
    'wch_100_clotheslines': ('wch_100_checkpoint_010', 'wch_100_checkpoint_015', 'wch_100_checkpoint_017'),
    'wch_105_cellar': ('wch_105_checkpoint_005',),
    'wch_110_square': ('wch_110_checkpoint_010', 'wch_110_checkpoint_030', 'wch_110_checkpoint_040'),
    'wch_115_tracks': ('wch_115_checkpoint_020', 'wch_115_checkpoint_030', 'wch_115_checkpoint_040'),
    'wch_120_mainstreet': ('wch_120_checkpoint_005', 'wch_120_checkpoint_010', 'wch_120_checkpoint_020'),
    'wch_125_shortcut': ('wch_125_checkpoint_020', 'wch_125_checkpoint_040'),
    'wch_130_hospitalupper': ('wch_130_checkpoint_010', 'wch_130_checkpoint_020'),
    'wch_140_hospitallower': ('wch_140_checkpoint_010',),
    'wch_150_bossfight': ('wch_150_checkpoint_005', 'wch_150_checkpoint_010', 'wch_150_checkpoint_070'),
    'wch_160_psycward': ('wch_160_checkpoint_010', 'wch_160_checkpoint_020'),
    'wch_170_exit': (),
    'air_010_rappel': ('air_010_checkpoint_005', 'air_010_checkpoint_010'),
    'air_020_engineering': ('air_020_checkpoint_005', 'air_020_checkpoint_007', 'air_020_checkpoint_010'),
    'air_030_cockpit': ('air_030_checkpoint_005', 'air_030_checkpoint_015'),
    'air_040_crew': ('air_040_checkpoint_010',),
    'air_045_catwalks': (),
    'air_050_ballroom': (),
    'air_055_foyer': ('air_055_checkpoint_001', 'air_055_checkpoint_007', 'air_055_checkpoint_010'),
    'air_060_propeller': (),
    'air_065_exterior': (),
    'air_070_lifeboats': ('air_070_checkpoint_010', 'air_070_checkpoint_017'),
    'air_075_kitchen': ('air_075_checkpoint_010', 'air_075_checkpoint_017'),
    'air_080_lounge': ('air_080_checkpoint_010',),
    'air_090_bar': ('air_090_checkpoint_025',),
    'air_110_death': ('air_110_checkpoint_010', 'air_110_checkpoint_015'),
    'tsl_220_teslaslab': ('tsl_220_checkpoint_010',),
    'wmp_210_roundtable': ('wmp_210_checkpoint_010', 'wmp_210_checkpoint_015'),
    'frl_010_bridgewest': ('frl_010_checkpoint_010', 'frl_010_checkpoint_020', 'frl_010_checkpoint_030', 'frl_010_checkpoint_033'),
    'frl_020_bridgeeast': ('frl_020_checkpoint_005', 'frl_020_checkpoint_013'),
    'wch_210_brothelreturn': ('wch_210_checkpoint_010', 'wch_210_checkpoint_015'),
    'wch_220_brothelexit': ('wch_220_checkpoint_010',),
    'bwy_010_tunnel': ('bwy_010_checkpoint_010', 'bwy_010_checkpoint_020', 'bwy_010_checkpoint_030', 'bwy_010_checkpoint_040', 'bwy_010_checkpoint_050', 'bwy_010_checkpoint_060', 'bwy_010_checkpoint_070'),
    'bwy_020_escort': ('bwy_020_checkpoint_010', 'bwy_020_checkpoint_020', 'bwy_020_checkpoint_040', 'bwy_020_checkpoint_050'),
    'bwy_025_foundry': ('bwy_025_checkpoint_010', 'bwy_025_checkpoint_020'),
    'bwy_030_follow': ('bwy_030_checkpoint_010', 'bwy_030_checkpoint_020'),
    'bwy_040_drydock': ('bwy_040_checkpoint_010', 'bwy_040_checkpoint_030', 'bwy_040_checkpoint_040', 'bwy_040_checkpoint_070'),
    'bwy_045_lowerdecks': ('bwy_045_checkpoint_010',),
    'bwy_050_warehouse': ('bwy_050_checkpoint_010', 'bwy_050_checkpoint_020', 'bwy_050_checkpoint_030', 'bwy_050_checkpoint_040'),
    'bwy_055_annex': ('bwy_055_checkpoint_005', 'bwy_055_checkpoint_010'),
    'bwy_060_escape': ('bwy_060_checkpoint_010',),
    'wmp_320_lobby': ('wmp_320_checkpoint_010',),
    'wmp_310_roundtable': ('wmp_310_checkpoint_010',),
    'eih_010_streets': ('eih_010_checkpoint_010', 'eih_010_checkpoint_013'),
    'eih_020_rooftops': ('eih_020_checkpoint_005', 'eih_020_checkpoint_010'),
    'eih_030_back': ('eih_030_checkpoint_010',),
    'eih_035_house': ('eih_035_checkpoint_010',),
    'eih_040_side': ('eih_040_checkpoint_005', 'eih_040_checkpoint_010'),
    'eih_050_front': ('eih_050_checkpoint_003', 'eih_050_checkpoint_010'),
    'eih_060_entrance': ('eih_060_checkpoint_003', 'eih_060_checkpoint_010', 'eih_060_checkpoint_015'),
    'eih_070_terrace': ('eih_070_checkpoint_007',),
    'eih_080_archives': ('eih_080_checkpoint_001', 'eih_080_checkpoint_005'),
    'eih_090_cellar': ('eih_090_checkpoint_010',),
    'eih_100_lobby': ('eih_100_checkpoint_015',),
    'wmp_410_roundtable': ('wmp_410_checkpoint_010',),
    'pro_010_catacombs': ('pro_010_checkpoint_005', 'pro_010_checkpoint_010', 'pro_010_checkpoint_030', 'pro_010_checkpoint_040'),
    'pro_210_flashbacks': ('pro_210_checkpoint_010', 'pro_210_checkpoint_020'),
    'emb_020_tunnels': ('emb_020_checkpoint_005', 'emb_020_checkpoint_010'),
    'wch_300_brothelagain': ('wch_300_checkpoint_010',),
    'cat_010_streets': ('cat_010_checkpoint_010',),
    'cat_020_underground': ('cat_020_checkpoint_010',),
    'cat_030_crypts': ('cat_030_checkpoint_010',),
    'cat_040_armory': ('cat_040_checkpoint_010', 'cat_040_checkpoint_030', 'cat_040_checkpoint_040'),
    'tsl_520_teslaslab': ('tsl_520_checkpoint_010', 'tsl_520_checkpoint_050'),
    'wmp_530_fin': ('wmp_530_checkpoint_010',),
    'mnu_010_begin': ('mnu_010_checkpoint_begin',),
}


def arguments(level, checkpoint, frame_rate=30):
    if checkpoint and not level:
        raise ValueError('--checkpoint requires --level')
    if not level:
        return []
    if not re.fullmatch(r'[a-z]{3}_\d{3}_[a-z0-9_]+', level):
        raise ValueError('Invalid full level identifier')
    if level not in LEVEL_CHECKPOINTS:
        raise ValueError('Unsupported level identifier')
    if checkpoint and checkpoint not in LEVEL_CHECKPOINTS[level]:
        raise ValueError('Checkpoint must belong to the selected level prefix')
    interval={30:2,60:1,90:1,0:0}.get(frame_rate)
    if interval is None: raise ValueError('Unsupported scene timing')
    return ['-startlevel', level, *(['-startcheckpoint', checkpoint] if checkpoint else []), '-syncinterval', str(interval)]


def recipe_environment(level, checkpoint=None, frame_rate=30):
    if not level:
        return {}
    arguments(level, checkpoint, frame_rate)
    return {'ORDER1886_LEVEL_RECIPE_LEVEL': level}


def verify_source(eboot, metadata):
    if metadata.get('TITLE_ID') != 'CUSA00076' or metadata.get('APP_VER') != '01.02':
        raise ValueError('Scene entry supports only the locally verified CUSA00076 01.02 revision')
    digest = hashlib.sha256(Path(eboot).read_bytes()).hexdigest()
    if digest != SOURCE_SHA256:
        raise ValueError('Scene entry executable SHA-256 mismatch')
    return digest


def verify_identifiers(elf, level, checkpoint):
    """Reject unrecognised engine hashes: require real symbol names in this image."""
    data = Path(elf).read_bytes()
    for name in (level, checkpoint):
        if name and name.encode('ascii') + b'\0' not in data:
            raise ValueError(f'Scene identifier absent from verified title: {name}')


def apply_prepared(path, source_hash):
    path = Path(path)
    if path.name != 'boot.bin' or source_hash != SOURCE_SHA256:
        raise ValueError('Scene patch requires a verified derived boot.bin')
    data = bytearray(path.read_bytes())
    if len(data) < 56:
        raise ValueError('Truncated prepared image')
    magic, size, entry, ns, nr, ni, flags = struct.unpack_from('<8s6Q', data)
    start = 56 + ns * 24 + ni * 128 + nr * 32
    if magic != b'PS4BOOT2' or start + size != len(data):
        raise ValueError('Prepared image bounds/format mismatch')
    # Validate all sites before any write.
    for rva, expected, replacement in EDITS:
        if rva + len(expected) > size or data[start+rva:start+rva+len(expected)] != expected:
            raise ValueError(f'Scene entry instruction mismatch at RVA {rva:#x}')
    for rva, expected, replacement in EDITS:
        data[start+rva:start+rva+len(expected)] = replacement
    temporary = path.with_suffix('.scene.tmp')
    temporary.write_bytes(data)
    temporary.replace(path)
    return {'enabled': True, 'source_sha256': source_hash,
            'sites': [hex(rva) for rva, _, _ in EDITS], 'gameplay_verified': False,
            'community_revision': '4270135b99a32788b2fa4429fe85b76f38e2d5c9'}
