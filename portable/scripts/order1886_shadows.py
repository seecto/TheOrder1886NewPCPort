"""Byte-checked shadow-map size patch, confined to derived preparation output.

Every shadow map is created once, by the renderer's shadow manager (0x867080): a 1024x1024 depth
pair, a four-slice filtered array and a blur temporary for the sun cascades, and a 512x512 depth
pair, a 16-slice filtered array and a blur temporary for local lights. The sizes are immediates at
the creation calls. Rendering, conversion and blur take theirs from the texture itself, so only
those immediates change. The extra memory comes out of the GPU heap, which grows to match.

The original filter keeps its width in texels, so larger maps also give tighter penumbrae.
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import struct

import order1886_frame_rate as timing
import order1886_resolution as resolution

# quality: (sun cascade size, local light size). 3072 and 4096 were tried on 2026-12-12 and removed: 3072
# re-uploaded the array every frame, and both filled the host's 16 GB of VRAM for no visible gain.
QUALITIES = {'original': (1024, 512), 'high': (2048, 1024)}
# mov edx, size; mov ecx, size before each creation call.
SUN_RVAS = (0x867306, 0x86737c, 0x867403, 0x86748a)
LOCAL_RVAS = (0x8670ff, 0x867181, 0x867208, 0x86728f)
EDX, ECX = 0xba, 0xb9
# Bytes per texel of one map size: two D32 depth targets, the RGBA16F slices and the temporary.
SUN_TEXEL = 2 * 4 + 4 * 8 + 8
LOCAL_TEXEL = 2 * 4 + 16 * 8 + 8
SLACK = 16 << 20  # depth metadata and tile alignment
WARNING = ('Larger shadow maps are experimental: image quality, memory use and gameplay require '
           'verification. Select Original to recover.')


def validate_quality(quality):
    if quality not in QUALITIES:
        raise ValueError('Shadow quality must be one of: ' + ', '.join(QUALITIES))
    return quality


def growth(quality):
    """Bytes the GPU heap, and so guest direct memory, grows by: whole 2 MiB pages."""
    if validate_quality(quality) == 'original':
        return 0
    (sun, local), (old_sun, old_local) = QUALITIES[quality], QUALITIES['original']
    extra = SUN_TEXEL * (sun ** 2 - old_sun ** 2) + LOCAL_TEXEL * (local ** 2 - old_local ** 2) + SLACK
    return -(-extra // 0x200000) * 0x200000


def stack_reserve(quality, render_width, aspect, msaa):
    """Give the filtered sun array's existing heap allowance to its own stack.

    The high-quality four-layer RGBA16F array is 128 MiB. At 1440p, its
    partition C gets 130 MiB for the array and every preceding allocation.
    The shadow manager requests stack 2 for this array. All users of the
    shared C range must see the new limit, with A and B left in place.
    """
    width = resolution.validate_width(render_width)
    samples = resolution.validate_msaa(msaa)
    if (quality, width, aspect, samples) != ('high', 2560, 'original', 2):
        return 0
    sun, _ = QUALITIES[quality]
    original, _ = QUALITIES['original']
    return 4 * 8 * (sun ** 2 - original ** 2)


def heap_before(render_width, aspect, msaa):
    return resolution.HEAP_SIZE + resolution.growth(render_width, aspect, msaa)


def dmem_mb(quality, render_width=resolution.NATIVE_WIDTH, aspect='original', msaa=resolution.RETAIL_MSAA):
    """Guest direct memory for this shadow quality on top of the render size's own growth."""
    return resolution.dmem_mb(render_width, aspect, msaa) + (growth(quality) >> 20)


def recipe(quality, render_width=resolution.NATIVE_WIDTH, aspect='original', msaa=resolution.RETAIL_MSAA):
    if validate_quality(quality) == 'original':
        return dict(id='order1886-original-shadows-v1', quality=quality, experimental=False)
    reserve = stack_reserve(quality, render_width, aspect, msaa)
    heap = heap_before(render_width, aspect, msaa) + growth(quality)
    if reserve > growth(quality):
        raise ValueError('Shadow stack reserve exceeds the GPU heap allowance')
    if heap >= 1 << 31:  # signed 32-bit immediates
        raise ValueError(f'{quality.title()} shadows do not fit the GPU heap at render width {render_width}')
    sun, local = QUALITIES[quality]
    allocation = {'extra_stack_c': reserve} if reserve else {}
    return dict(id='order1886-shadows-v1', quality=quality, sun_size=sun, local_size=local, **allocation,
                heap_size=hex(heap), dmem_mb=dmem_mb(quality, render_width, aspect, msaa), experimental=True,
                title_ids=list(timing.editions.TITLE_IDS), size_rvas=[hex(rva) for rva in SUN_RVAS + LOCAL_RVAS],
                warning=WARNING)


def recipe_sha256(quality, render_width=resolution.NATIVE_WIDTH, aspect='original', msaa=resolution.RETAIL_MSAA):
    return hashlib.sha256(json.dumps(recipe(quality, render_width, aspect, msaa), sort_keys=True,
                                     separators=(',', ':')).encode()).hexdigest()


def pair(size):
    return struct.pack('<BIBI', EDX, size, ECX, size)


def size_sites():
    sun, local = QUALITIES['original']
    return [*((rva, pair(sun)) for rva in SUN_RVAS), *((rva, pair(local)) for rva in LOCAL_RVAS)]


def sites():
    """The untouched executable's bytes at every place this recipe edits."""
    return [*size_sites(), *((rva, expected) for rva, expected, _ in resolution.HEAP_SITES)]


def validate_source(eboot, quality, metadata, render_width=resolution.NATIVE_WIDTH, aspect='original',
                    msaa=resolution.RETAIL_MSAA):
    profile = {**recipe(quality, render_width, aspect, msaa), 'render_width': render_width, 'aspect_ratio': aspect,
               'msaa': msaa, 'recipe_sha256': recipe_sha256(quality, render_width, aspect, msaa), 'applied': False,
               'source_verified': False, 'gameplay_verified': False}
    if quality == 'original':
        return profile
    profile.update(timing.verify_source_identity(eboot, metadata, sites(), feature='Shadow quality',
                                                recovery='Select the original shadow quality to recover.'))
    return profile


def apply_prepared(boot, profile):
    """Apply after the render-size recipe, whose GPU heap this one extends."""
    quality = validate_quality(profile['quality'])
    if quality == 'original':
        return dict(profile)
    path = Path(boot).resolve()
    if profile.get('source_eboot') and path == Path(profile['source_eboot']).resolve():
        raise ValueError('Shadow patches may only modify a derived prepared image')
    width, aspect, msaa = profile['render_width'], profile['aspect_ratio'], profile['msaa']
    if not profile.get('source_verified') or profile.get('recipe_sha256') != recipe_sha256(quality, width, aspect, msaa):
        raise ValueError('Shadow source/recipe verification is missing or stale')
    data, start, image_size = timing.prepared_image(path)
    heap = heap_before(width, aspect, msaa)
    reserve = stack_reserve(quality, width, aspect, msaa)
    expected = size_sites()
    if reserve:
        sizes = resolution.stack(width, aspect, msaa)
        for rva, original, at, key in resolution.STACK_SITES:
            expected.append((rva, original[:at] + struct.pack('<I', sizes[key]) + original[at + 4:]))
    for rva, original, at in resolution.HEAP_SITES:
        expected.append((rva, original[:at] + struct.pack('<I', heap) + original[at + 4:]))
    for rva, value in expected:
        if rva + len(value) > image_size:
            raise ValueError('PS4BOOT2 image bounds mismatch')
        if bytes(data[start + rva:start + rva + len(value)]) != value:
            raise ValueError(f'Shadow size instruction signature mismatch at RVA {rva:#x}')
    before = hashlib.sha256(data).hexdigest()
    sun, local = QUALITIES[quality]
    for rvas, size in ((SUN_RVAS, sun), (LOCAL_RVAS, local)):
        for rva in rvas:
            data[start + rva:start + rva + 10] = pair(size)
    if reserve:
        for rva, _, at, key in resolution.STACK_SITES:
            if key in ('c', 'total'):
                struct.pack_into('<I', data, start + rva + at, sizes[key] + reserve)
    for rva, _, at in resolution.HEAP_SITES:
        data[start + rva + at:start + rva + at + 4] = struct.pack('<I', heap + growth(quality))
    path.write_bytes(data)
    return {**profile, 'applied': True, 'boot_sha256_before': before,
            'boot_sha256_after': hashlib.sha256(data).hexdigest()}
