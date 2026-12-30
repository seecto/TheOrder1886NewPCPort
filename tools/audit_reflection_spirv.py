"""Read-only structural audit of already validated reflection metadata/SPIR-V.

Input is the private inspector/decompiler manifest. GLSL is never evaluated or
executed. This projects early guards, not a native-IR admission or pixel result.
"""
import argparse
import ast
import hashlib
import json
from pathlib import Path
import re


def definitions(source):
    found = {}
    for m in re.finditer(r'(?:precise\s+)?(?:float|vec4)\s+(_\d+)\s*=\s*([^;]+);', source):
        if m[1] in found:
            found[m[1]] = None
        else:
            found[m[1]] = m[2]
    return found


def expression(text, values, depth=8):
    try:
        node = ast.parse(text, mode='eval').body
    except (SyntaxError, ValueError, RecursionError):
        return ('opaque', text)

    def convert(n, remaining):
        if isinstance(n, ast.Constant) and isinstance(n.value, (int, float)):
            return n.value
        if isinstance(n, ast.Name):
            if remaining and values.get(n.id):
                return expression(values[n.id], values, remaining - 1)
            return ('leaf', n.id)
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, ast.USub):
            item = convert(n.operand, remaining)
            return -item if isinstance(item, (float, int)) else ('neg', item)
        if isinstance(n, ast.BinOp):
            op = {ast.Add: 'add', ast.Sub: 'sub', ast.Mult: 'mul'}.get(type(n.op))
            if op:
                return (op, convert(n.left, remaining), convert(n.right, remaining))
        if isinstance(n, ast.Call) and isinstance(n.func, ast.Name):
            return (n.func.id, *(convert(a, remaining) for a in n.args))
        return ('opaque', ast.dump(n))
    return convert(node, depth)


def material_lod(tree):
    if not isinstance(tree, tuple) or tree[0] not in ('max', 'spvNMax') or len(tree) != 3:
        return False
    a, b = tree[1:]
    inner = b if a == 0 else a if b == 0 else None
    def mul10(v):
        return (v[2] if v[1] == 10 else v[1] if v[2] == 10 else None) if (
            isinstance(v, tuple) and len(v) == 3 and v[0] == 'mul') else None
    if not isinstance(inner, tuple):
        return False
    if inner[0] == 'fma' and len(inner) == 4:
        return (inner[1] == 10 or inner[2] == 10) and inner[3] == -1
    if inner[0] == 'add' and len(inner) == 3:
        return mul10(inner[2] if inner[1] == -1 else inner[1] if inner[2] == -1 else None) is not None
    if inner[0] != 'sub' or len(inner) != 3 or inner[1] != 9:
        return False
    complement = inner[2]
    if not isinstance(complement, tuple):
        return False
    negative = None
    if complement[0] == 'fma' and len(complement) == 4 and complement[3] == 10:
        negative = complement[2] if complement[1] == 10 else complement[1] if complement[2] == 10 else None
    elif complement[0] == 'add' and len(complement) == 3:
        negative = mul10(complement[2] if complement[1] == 10 else complement[1] if complement[2] == 10 else None)
    return isinstance(negative, tuple) and negative[0] == 'neg'


def arguments(text):
    level = start = 0
    result = []
    for i, ch in enumerate(text):
        level += ch == '('
        level -= ch == ')'
        if ch == ',' and level == 0:
            result.append(text[start:i].strip())
            start = i + 1
    return result + [text[start:].strip()]


def audit(row, original_reason=None):
    if row.get('inspect_exit') != 0:
        raise ValueError('Metadata/version/checksum/variant identity must pass first')
    source = Path(row['glsl']).read_text(encoding='utf-8')
    guards = re.search(r'metadata-guards: dual=(\d+) cubes=([\d,]*)', row['inspect_stdout'])
    if not guards:
        raise ValueError('Use the updated inspector; derived store flags are not persisted')
    cubes = [int(s) for s in guards[2].split(',') if s]
    result = {**row, 'classification': None, 'native_ir_admission_proven': False,
              'pixels_proven': False, 'inputs': {}}
    for label, path in [('meta', row['meta']), ('spv', str(Path(row['meta']).with_suffix('.spv'))), ('glsl', row['glsl'])]:
        result['inputs'][label] = {'path': path, 'sha256': hashlib.sha256(Path(path).read_bytes()).hexdigest()}
    samples = []
    for match in re.finditer(r'vec4\s+(_\d+)\s*=\s*textureLod\(([^;]+)\);', source):
        args = arguments(match[2])
        if len(args) == 3 and any(re.search(r'\bfs_img'+str(i)+r'\b', args[0]) for i in cubes):
            samples.append((match[1], args[2]))
    if original_reason == 'product not recognised':
        result['classification'] = 'recorded-native-product-refusal; extra-path-not-established'
    elif not samples:
        result['classification'] = 'no-live-cube-specialization'
    elif int(guards[1]):
        result['classification'] = 'coverage:dual-source-blending'
    elif re.search(r'\bdiscard\s*;', source):
        result['classification'] = 'coverage:discard'
    elif re.search(r'\bgl_FragDepth\s*=', source):
        result['classification'] = 'coverage:depth-export'
    else:
        masks = {}
        for match in re.finditer(r'layout\(location\s*=\s*(\d+)[^)]*\)\s+out\s+\w+\s+(\w+)\s*;', source):
            mask = 0
            for channel in re.findall(r'\b'+re.escape(match[2])+r'\.([xyzw])\s*=', source):
                mask |= 1 << 'xyzw'.index(channel)
            masks[int(match[1])] = mask
        if any(k > 1 for k in masks):
            result['classification'] = 'coverage:additional-mrt'
        elif masks.get(0, 0) & 7 != 7:
            result['classification'] = 'coverage:mrt0-rgb-missing'
        elif masks.get(1, 0) & 7 != 7:
            result['classification'] = 'coverage:mrt1-rgb-missing'
        else:
            result['lod'] = samples[0][1]
            result['lod_tree'] = expression(samples[0][1], definitions(source))
            result['classification'] = ('recorded-opaque-lod-candidate; product-not-replayed'
                if material_lod(result['lod_tree']) else 'coverage:lod-material-curve-missing')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--index', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--refusals', type=Path, required=True)
    args = parser.parse_args()
    reasons = dict(re.findall(r'Reflections: ([0-9a-f]{16}) keeps its probes \(([^)]+)\)',
                              args.refusals.read_text(encoding='utf-8')))
    rows = [audit(r, reasons.get(r['hash'])) for r in json.loads(args.index.read_text(encoding='utf-8'))]
    args.output.write_text(json.dumps({'schema': 'order-reflection-recorded-guards-v1',
                                      'variants': rows}, indent=2) + '\n', encoding='utf-8')
    for r in rows:
        print(r['hash'][-8:], r['classification'])
    print('Candidate hashes:', len({r['hash'] for r in rows if r['classification'].startswith('recorded-opaque')}))


if __name__ == '__main__':
    main()
