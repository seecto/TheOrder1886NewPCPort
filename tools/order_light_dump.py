"""Inspect a fenced native lamp snapshot. No game, executable, shader or pickle is run.

Counts are native-shadow-enabled spot candidates for the recorded material's
channel mask. They are an upper bound before range/cone/normal/coverage rejection,
not the number of occluded lights and not an all-material scene measurement.
"""
import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import struct
import zlib


FILES = {'indices.bin', 'lights.bin', 'matrices.bin', 'fs-bound-constants.bin',
         'tile-metadata.bin', 'depth-sample0.f32', 'fs-cpu-constants.bin', 'vs-constants.bin'}


def payloads(folder, manifest):
    records = manifest.get('files', [])
    if len(records) != len(FILES) or {r.get('name') for r in records} != FILES:
        raise ValueError('missing, repeated or unexpected snapshot payload')
    data, checksums, descriptors = {}, {}, {}
    for item in records:
        name = item['name']
        path = folder / name
        if path.is_symlink() or path.stat().st_size != item['bytes']:
            raise ValueError(f'{name}: redirected or incomplete payload')
        crc, sha = 0, hashlib.sha256()
        blocks = []
        with path.open('rb') as stream:
            while block := stream.read(1024 * 1024):
                crc = zlib.crc32(block, crc)
                sha.update(block)
                if name != 'depth-sample0.f32':
                    blocks.append(block)
        if f'{crc:08x}' != item['crc32'].lower():
            raise ValueError(f'{name}: checksum mismatch')
        checksums[name] = sha.hexdigest()
        descriptors[name] = item
        if name != 'depth-sample0.f32':
            adjust = item.get('byte_adjust', 0)
            raw = b''.join(blocks)
            if not isinstance(adjust, int) or adjust < 0 or adjust > len(raw):
                raise ValueError(f'{name}: invalid byte adjustment')
            data[name] = raw[adjust:]
    return data, checksums, descriptors


def dimensions(manifest):
    result = {}
    for key in ('width', 'height', 'tile_width', 'tile_height', 'list_row_pitch',
                'logical_width', 'logical_height'):
        value = manifest.get(key)
        if not isinstance(value, int) or value <= 0:
            raise ValueError(f'invalid {key}')
        result[key] = value
    if result['list_row_pitch'] < result['tile_width']:
        raise ValueError('list pitch is narrower than the tile image')
    if manifest.get('tile_pixel_bytes') not in (4, 16):
        raise ValueError('unrecognized tile format')
    if manifest.get('depth_sample') != 0 or manifest.get('depth_samples', 0) < 1:
        raise ValueError('invalid depth sample description')
    return result


def swizzle(values, selectors):
    if len(selectors) != 4 or any(v not in range(7) for v in selectors):
        raise ValueError('invalid Vulkan component swizzle')
    # Vulkan: Identity0, Zero1, One2, R3, G4, B5, A6.
    return tuple(values[i] if v == 0 else 0 if v == 1 else 1 if v == 2 else values[v-3]
                 for i, v in enumerate(selectors))


def axis_coverage(size, logical, push_size, tile_count):
    if not isinstance(push_size, int) or push_size < 0:
        raise ValueError('invalid push-constant extent')
    denominator = push_size or logical
    # Reproduce the shader's float32 arithmetic at each physical pixel center.
    f32 = lambda x: struct.unpack('<f', struct.pack('<f', x))[0]
    scale = f32(f32(logical) / f32(denominator))
    counts, unknown = Counter(), 0
    for pixel in range(size):
        tile = int(f32(f32(pixel + 0.5) * scale)) >> 4
        if tile >= tile_count:
            unknown += 1
        else:
            counts[tile] += 1
    return counts, unknown


def inspect(folder):
    folder = Path(folder)
    manifest = json.loads((folder / 'manifest.json').read_text(encoding='utf-8'))
    if manifest.get('version') != 1 or manifest.get('complete') is not True:
        raise ValueError('snapshot has no completed supported manifest')
    dims = dimensions(manifest)
    data, hashes, files = payloads(folder, manifest)
    if data['fs-bound-constants.bin'] != data['fs-cpu-constants.bin']:
        raise ValueError('GPU-bound constants disagree with the recorded draw snapshot')
    constants = data['fs-bound-constants.bin']
    for field in ('pitch_word', 'channel_word'):
        word = manifest.get(field)
        if not isinstance(word, int) or word < 0 or (word + 1) * 4 > len(constants):
            raise ValueError('constant index outside the captured binding')
    pitch = struct.unpack_from('<I', constants, manifest['pitch_word'] * 4)[0] & 0xffffff
    mask = struct.unpack_from('<I', constants, manifest['channel_word'] * 4)[0]
    if pitch != dims['list_row_pitch'] or mask != manifest.get('object_channel_mask'):
        raise ValueError('manifest constants do not match their bound GPU payload')
    if files['depth-sample0.f32']['bytes'] != dims['width'] * dims['height'] * 4:
        raise ValueError('depth payload extent mismatch')
    pixel_bytes = manifest['tile_pixel_bytes']
    if len(data['tile-metadata.bin']) != dims['tile_width'] * dims['tile_height'] * pixel_bytes:
        raise ValueError('tile metadata extent mismatch')
    if len(data['indices.bin']) < pitch * dims['tile_height'] * 128:
        raise ValueError('index list does not cover its declared rows')
    if len(data['lights.bin']) < 48 or len(data['lights.bin']) > 256 * 48:
        raise ValueError('light record binding is not a bounded 48-byte array')
    record_count = len(data['lights.bin']) // 48
    matrices = data['matrices.bin']
    x_counts, bad_x = axis_coverage(dims['width'], dims['logical_width'], manifest.get('push_width'), dims['tile_width'])
    y_counts, bad_y = axis_coverage(dims['height'], dims['logical_height'], manifest.get('push_height'), dims['tile_height'])
    tiles, per_pixel, unique_per_pixel = [], Counter(), Counter()
    used_lights, shadow_lights = set(), set()
    duplicate_entries = 0
    for y in range(dims['tile_height']):
        for x in range(dims['tile_width']):
            pixels = x_counts[x] * y_counts[y]
            if not pixels:
                # A large coordinate scale can skip entire tile cells. Their
                # padding need not have been produced for this viewport.
                continue
            at = (y * dims['tile_width'] + x) * pixel_bytes
            rgba = (struct.unpack_from('<4B', data['tile-metadata.bin'], at) if pixel_bytes == 4
                    else struct.unpack_from('<4I', data['tile-metadata.bin'], at))
            point, middle, spot, _ = swizzle(rgba, manifest.get('tile_swizzle', [0, 0, 0, 0]))
            if point + middle + spot > 128:
                raise ValueError(f'tile {x},{y}: list exceeds its 128-byte slot')
            base = (y * pitch + x) * 128
            indices = data['indices.bin'][base:base + 128]
            all_ids = indices[:point + middle + spot]
            if any(i >= record_count for i in all_ids):
                raise ValueError(f'tile {x},{y}: light ID exceeds captured records')
            used_lights.update(all_ids)
            enabled = []
            for light_id in indices[point + middle:point + middle + spot]:
                start = light_id * 48
                flags = struct.unpack_from('<I', data['lights.bin'], start + 12)[0]
                strength = struct.unpack_from('<e', data['lights.bin'], start + 38)[0]
                if not math.isfinite(strength):
                    raise ValueError(f'light {light_id}: nonfinite native shadow strength')
                if strength > 0 and ((flags >> 16) & mask):
                    layer = struct.unpack_from('<H', data['lights.bin'], start + 42)[0]
                    if (16 + layer * 16 + 16) * 4 > len(matrices) or (308 + layer + 1) * 4 > len(matrices):
                        raise ValueError(f'light {light_id}: shadow matrix/near table exceeds binding')
                    enabled.append(light_id)
            unique = set(enabled)
            shadow_lights.update(unique)
            duplicate_entries += len(enabled) - len(unique)
            per_pixel[len(enabled)] += pixels
            unique_per_pixel[len(unique)] += pixels
            tiles.append({'x': x, 'y': y, 'point_entries': point, 'unknown_middle_entries': middle,
                          'spot_entries': spot, 'shadow_enabled_entries': len(enabled),
                          'shadow_enabled_unique_ids': sorted(unique), 'physical_pixels': pixels})
    return {'schema': 'order-light-dump-report-v1', 'source': str(folder), 'ps': manifest.get('ps'),
            'frame': manifest.get('frame'), 'gpu_tick': manifest.get('gpu_tick'),
            'scope': 'Representative material channel mask. Native-shadow-enabled spot candidates '
                     'before distance, cone, normal, BRDF and material coverage rejection; '
                     'not occluded lights or an all-material scene measurement.',
            'dimensions': dims, 'record_count': record_count, 'record_trailing_bytes': len(data['lights.bin']) % 48, 'used_light_ids': sorted(used_lights),
            'native_shadow_enabled_light_ids': sorted(shadow_lights),
            'tile_writer_cs': manifest.get('tile_writer_cs'), 'index_writer_cs': manifest.get('index_writer_cs'),
            'writer_scope': manifest.get('producer_scope'), 'object_channel_mask': mask,
            'candidate_entries_per_pixel': dict(sorted(per_pixel.items())),
            'candidate_unique_lights_per_pixel': dict(sorted(unique_per_pixel.items())),
            'unmapped_pixels': dims['width'] * dims['height'] - sum(per_pixel.values()),
            'unmapped_columns': bad_x, 'unmapped_rows': bad_y,
            'duplicate_enabled_list_entries': duplicate_entries, 'tiles': tiles, 'sha256': hashes}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshot', type=Path)
    parser.add_argument('--report', type=Path, help='Write full JSON including every tile and SHA-256')
    parser.add_argument('--tiles', action='store_true', help='Print each tile in addition to the summaries')
    args = parser.parse_args()
    try:
        report = inspect(args.snapshot)
    except (OSError, ValueError, KeyError, TypeError, struct.error) as error:
        parser.exit(2, f'Refused light snapshot: {error}\n')
    print(f"PS {report['ps']} frame {report['frame']}: {report['record_count']} light records, "
          f"{len(report['used_light_ids'])} listed, {len(report['native_shadow_enabled_light_ids'])} native-shadow-enabled spots")
    print(report['scope'])
    print('Candidate shadow-enabled entries per physical pixel:', report['candidate_entries_per_pixel'])
    print('Candidate unique shadow-enabled lights per physical pixel:', report['candidate_unique_lights_per_pixel'])
    print('Unmapped pixels:', report['unmapped_pixels'])
    if args.tiles:
        for tile in report['tiles']:
            print(f"tile {tile['x']},{tile['y']}: point={tile['point_entries']} middle_unknown={tile['unknown_middle_entries']} "
                  f"spot={tile['spot_entries']} shadow_enabled={tile['shadow_enabled_entries']} "
                  f"pixels={tile['physical_pixels']}")
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
