"""Button prompts as a launcher option: build the selected set from the player's own dump.

The game's controller glyphs are SWF bitmaps (docs/order1886-ui-assets.md). No game pixel is
shipped: button_prompts/ holds only our own art (letter marks, keycap and mouse drawings) and a
reviewed plan (which bitmap shows which button, and its role per set). At preparation the
selected set is composed from the player's own bitmaps:

- Xbox: the original texture is kept; only the PlayStation marking inside an explicit edit
  region is replaced by the matching letter mark, in the source's own ink, softness and alpha.
  Every pixel outside that region is the source pixel.
- Keyboard and mouse: keycap, mouse and WASD drawings at the original bitmap size and position,
  matching the keyboard-bindings.json layout, which the backend applies with this set.

The result is cached under the state folder per executable, set and art version, and mounted
through the managed overlay after any enabled mods, so the selected prompts win.
"""
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import shutil
from statistics import median

ASSETS = Path(__file__).resolve().parent / 'button_prompts'
SETS = ('playstation', 'xbox', 'keyboard')
VERSION = 2  # bump when the composition below changes

XBOX = dict(cross='A', circle='B', square='X', triangle='Y', l1='LB', r1='RB', l2='LT',
            r2='RT', l3='LS', r3='RS', options='MENU', touchpad='VIEW')
# Keycap labels for keyboard-bindings.json. Letters on blank keycaps come from marks/;
# keys with their own drawing (number keys, R, X, Y, ESC) use keyboard/.
KEYS = dict(cross='SPACE', circle='C', square='R', triangle='E', l1='Q', r1='Y', l3='SHIFT',
            r3='X', options='ESC', touchpad='TAB', dpad_up='6', dpad_down='5', dpad_left='2',
            dpad_right='1')
DRAWN_KEYS = {'2': 'number-2', '5': 'number-5', '6': 'number-6', 'R': 'key-R', 'X': 'key-X',
              'Y': 'key-Y', 'ESC': 'key-ESC'}
# Menu discs drawn behind the controller icons: a keycap needs no disc behind it.
MENU_BACKINGS = {114, 276, 277, 285, 288}


def plan(prompt_set):
    """{key: entry} with the reviewed glyph and this set's role. <set>_glyph overrides the
    glyph for one set: a stick printed "L3" is LS on Xbox but still WASD on the keyboard."""
    entries = json.loads((ASSETS / 'plan.json').read_text(encoding='utf-8'))['bitmaps']
    return {e['key']: dict(e, role=e[prompt_set], glyph=e.get(prompt_set + '_glyph', e['glyph']))
            for e in entries}


def keyboard_bindings():
    return json.loads((ASSETS / 'keyboard-bindings.json').read_text(encoding='utf-8'))


# --- shared --------------------------------------------------------------------------------
# Pixels are worked on as bytes in plain Python: the edit regions are a few dozen pixels across.

def luminance(r, g, b):
    """ITU-R 601 luma, as Pillow's L mode."""
    return r * .299 + g * .587 + b * .114


def byte(value):
    """Clip to 0..255 and drop the fraction."""
    return 255 if value >= 255 else int(value) if value > 0 else 0


def dilate(mask, size):
    """3x3 dilation of an 8-bit mask."""
    from PIL import Image, ImageFilter
    return Image.frombytes('L', size, bytes(mask)).filter(ImageFilter.MaxFilter(3)).tobytes()


def inpaint(values, mask, width, height):
    """Fill the masked pixels of one channel from their surroundings, ring by ring, then
    smooth the fill. A small diffusion fill stands in for OpenCV's inpainting."""
    values = list(values)
    edit = [i for i, m in enumerate(mask) if m]
    if not edit:
        return values
    around = {}
    for i in edit:
        y, x = divmod(i, width)
        rows = (max(y - 1, 0), y, min(y + 1, height - 1))
        columns = (max(x - 1, 0), x, min(x + 1, width - 1))
        around[i] = [rows[dy] * width + columns[dx]
                     for dy in range(3) for dx in range(3) if (dy, dx) != (1, 1)]
    known = [not m for m in mask]
    todo = edit
    while todo:
        filled, left = [], []
        for i in todo:
            near = [values[n] for n in around[i] if known[n]]
            if near:
                filled.append((i, sum(near) / len(near)))
            else:
                left.append(i)
        if not filled:
            break
        for i, value in filled:
            values[i], known[i] = value, True
        todo = left
    for _ in range(4):
        average = [sum([values[n] for n in around[i]]) / 8 for i in edit]
        for i, value in zip(edit, average):
            values[i] = value
    return [byte(v + .5) for v in values]


@lru_cache(maxsize=None)
def _mark_image(token):
    from PIL import Image
    path = ASSETS / 'marks' / (token + '.png')
    if not path.is_file():
        raise FileNotFoundError(f'Button prompt art is missing: {path}')
    return Image.open(path).convert('RGBA')


@lru_cache(maxsize=None)
def _silhouette(token):
    """The mark's light parts, cropped to the letter."""
    from PIL import Image
    mark = _mark_image(token)
    raw = mark.tobytes()
    mask = bytes(int(min(max((luminance(raw[i], raw[i + 1], raw[i + 2]) / 255 - .22) / .58, 0), 1)
                     * (raw[i + 3] / 255) * 255) for i in range(0, len(raw), 4))
    glyph = Image.frombytes('L', mark.size, mask)
    bounds = glyph.point(lambda p: 255 if p > 20 else 0).getbbox()
    if not bounds:
        raise ValueError('Button prompt mark has no visible letter: ' + token)
    return glyph.crop(bounds)


def marking(token, size):
    """The letter silhouette of a mark scaled into size, as an L image. The source decides
    colour, softness and shadow, so the mark's own shading is discarded."""
    from PIL import Image
    glyph = _silhouette(token)
    scale = min(size[0] / glyph.width, size[1] / glyph.height)
    glyph = glyph.resize((max(1, round(glyph.width * scale)), max(1, round(glyph.height * scale))),
                         Image.Resampling.LANCZOS)
    canvas = Image.new('L', size)
    canvas.paste(glyph, ((size[0] - glyph.width) // 2, (size[1] - glyph.height) // 2))
    return canvas


# --- Xbox: replace only the marking ----------------------------------------------------------

def edit_rectangle(e):
    x0, y0, x1, y1 = e['box']
    w, h = x1 - x0, y1 - y0
    if e['glyph'] == 'options':
        return (x0, 7, x1, 22)  # the OPTIONS word; the icon behind it stays
    if e['glyph'] in ('left_stick', 'right_stick') and e['role'] == 'face':
        cy = y0 + h * .32
        return (int(x0 + w * .20), int(cy - h * .19), int(x1 - w * .20), int(cy + h * .19))
    if e['role'] == 'label':
        return (x0, y0, x1, y1)
    if e['static'] and e['glyph'] in ('cross', 'circle', 'square', 'triangle'):
        mx = my = .10
    elif e['glyph'] in ('l1', 'r1', 'l2', 'r2', 'options', 'touchpad'):
        mx, my = .18, .16
    else:
        mx = my = .18
    return (int(x0 + w * mx), int(y0 + h * my), int(x1 - w * mx), int(y1 - h * my))


def composite(e, source, token):
    """The source with its marking replaced by token inside the edit region only."""
    from PIL import Image, ImageFilter
    source_rgba = source.convert('RGBA')
    width, height = source_rgba.size
    original = source_rgba.tobytes()
    out = bytearray(original)
    x0, y0, x1, y1 = edit_rectangle(e)
    columns = range(*slice(x0, x1).indices(width))
    rows = range(*slice(y0, y1).indices(height))
    size = (len(columns), len(rows))
    region = [y * width + x for y in rows for x in columns]  # pixel numbers in the source
    native = [original[4 * i:4 * i + 4] for i in region]
    allowed = bytearray(width * height)
    for i in region:
        allowed[i] = 255
    gx0, gy0, gx1, gy1 = x0, y0, x1, y1
    round_face = e['role'] == 'face' and e['glyph'] not in (
        'l1', 'r1', 'l2', 'r2', 'options', 'touchpad', 'left_stick', 'right_stick')
    if round_face:
        # A rectangle would cut into the ring: edit a concentric disc instead.
        bx0, by0, bx1, by1 = e['box']
        cx, cy = (bx0 + bx1 - 1) / 2, (by0 + by1 - 1) / 2
        r = min(bx1 - bx0, by1 - by0) * .41
        allowed = bytearray(255 if (x - cx) ** 2 + (y - cy) ** 2 <= r * r else 0
                            for y in range(height) for x in range(width))
        side = int(r * 1.48)
        gx0, gy0 = int(round(cx - side / 2)), int(round(cy - side / 2))
        gx1, gy1 = gx0 + side, gy0 + side
    lum = [luminance(p[0], p[1], p[2]) for p in native]
    visible = [value for value, p in zip(lum, native) if p[3] > 96]
    bright = sum(value > 150 for value in visible) / len(visible) if visible else 0
    if e['role'] == 'face' and e['glyph'] in ('l1', 'r1', 'l2', 'r2', 'l3', 'r3'):
        bx0, by0, bx1, by1 = e['box']
        bw, bh = bx1 - bx0, by1 - by0
        stick = e['glyph'] in ('l3', 'r3')
        tw, th = int(bw * (.42 if stick else .50)), max(3, int(bh * (.24 if stick else .42)))
        cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
        gx0, gy0 = int(round(cx - tw / 2)), int(round(cy - th / 2))
        gx1, gy1 = gx0 + tw, gy0 + th
    full = Image.new('L', (width, height))
    gx0, gy0 = max(gx0, 0), max(gy0, 0)
    gx1, gy1 = min(gx1, width), min(gy1, height)
    full.paste(marking(token, (gx1 - gx0, gy1 - gy0)), (gx0, gy0))
    letter = full.crop((columns.start, rows.start, columns.start + size[0], rows.start + size[1]))
    if e['soft']:
        letter = letter.filter(ImageFilter.GaussianBlur(max(.35, source.width / 128)))
    letter = letter.tobytes()
    glyph = [v / 255 for v in letter]
    count = max(1, len(native))
    opaque_fraction = sum(p[3] > 160 for p in native) / count
    ink = 'dark' if opaque_fraction > .72 and bright > .58 else 'light'
    white_body = e['role'] == 'face' and e['fill'] > .55 and bright > .67
    if white_body:
        ink = 'dark'
    if e['role'] == 'label':
        ink = 'dark' if visible and median(visible) < 80 else 'light'
        color = 10 if ink == 'dark' else 245
        peak = max(1, max(p[3] for p in native))
        if ink == 'dark' and bright > .08:
            edge = dilate(letter, size)
            for n, i in enumerate(region):
                grey = byte(245 * (1 - glyph[n]) + color * glyph[n])
                out[4 * i:4 * i + 4] = bytes((grey, grey, grey, byte(edge[n] / 255 * peak)))
        else:
            for n, i in enumerate(region):
                row, column = divmod(n, size[0])
                shifted = glyph[n - size[0] - 1] if row and column else 0
                shadow = glyph[n] * .3 + shifted * .7
                alpha = glyph[n] + shadow * (1 - glyph[n])
                grey = byte((color * glyph[n]) / max(alpha, 1e-6))
                out[4 * i:4 * i + 4] = bytes((grey, grey, grey, byte(alpha * peak)))
    else:
        # On a light body the old symbol's grey anti-aliased edges count as ink too, or a
        # ghost triangle or square corners stay around the new letter.
        mask = bytearray(width * height)
        for n, i in enumerate(region):
            old = (lum[n] < (200 if white_body else 120)) if ink == 'dark' else (lum[n] > 145)
            if e['glyph'] == 'options':
                old = True
            alpha = native[n][3]
            if (old and alpha > 25) or (white_body and alpha < 120):
                mask[i] = 255
        mask = bytes(a & b for a, b in zip(dilate(mask, (width, height)), allowed))
        edit = [i for i, m in enumerate(mask) if m]
        for channel in range(3):
            clean = inpaint(original[channel::4], mask, width, height)
            for i in edit:
                out[4 * i + channel] = clean[i]
        opaque = sum(p[3] > 240 for p in native) / count > .985
        color = 12 if ink == 'dark' else 244
        if opaque or white_body:
            for n, i in enumerate(region):
                for channel in range(3):
                    out[4 * i + channel] = byte(out[4 * i + channel] * (1 - glyph[n]) + color * glyph[n])
            if white_body and not opaque:
                # A light button that cuts its letter out of the alpha: repair the old cut-out,
                # then cut the new letter.
                clean_alpha = inpaint(original[3::4], mask, width, height)
                for n, i in enumerate(region):
                    out[4 * i + 3] = byte(clean_alpha[i] * (1 - glyph[n]))
        else:
            # A mark on a transparent interior: clear the old symbol's opacity in the region.
            for n, i in enumerate(region):
                alpha = 0 if allowed[i] else out[4 * i + 3] / 255
                new_a = glyph[n] + alpha * (1 - glyph[n])
                for channel in range(3):
                    out[4 * i + channel] = byte((color * glyph[n] + out[4 * i + channel] * alpha * (1 - glyph[n]))
                                                / max(new_a, 1e-6))
                out[4 * i + 3] = byte(new_a * 255)
    for i, inside in enumerate(allowed):
        if not inside:  # nothing outside the edit region changes
            out[4 * i:4 * i + 4] = original[4 * i:4 * i + 4]
    return Image.frombytes('RGBA', (width, height), bytes(out))


def xbox(entry, image):
    token = XBOX.get(entry['glyph'])
    return composite(entry, image, token) if token else None


# --- keyboard and mouse: drawn keys ----------------------------------------------------------

@lru_cache(maxsize=None)
def master(name):
    from PIL import Image
    image = Image.open(ASSETS / 'keyboard' / (name + '.png')).convert('RGBA')
    grey = image.convert('L')
    image = Image.merge('RGBA', (grey, grey, grey, image.getchannel('A')))
    box = image.getchannel('A').point(lambda v: 255 if v > 20 else 0).getbbox()
    if not box:
        raise ValueError('Empty button prompt drawing: ' + name)
    return image.crop(box)


def keycap(label, size=384):
    from PIL import Image
    if label in DRAWN_KEYS:
        image = master(DRAWN_KEYS[label]).copy()
        image.thumbnail((size, size), Image.Resampling.LANCZOS)
        return image
    wide = len(label) > 1
    cap = master('key-wide' if wide else 'key-square').copy()
    if wide:  # a compact 2:1 keycap keeps the lettering readable at 32 px
        cap = cap.resize((round(cap.height * 2.1), cap.height), Image.Resampling.LANCZOS)
    cap.thumbnail((size, size), Image.Resampling.LANCZOS)
    tw, th = int(cap.width * (.71 if wide else .54)), int(cap.height * .47)
    letters = marking(label, (tw, th)).tobytes()
    pixels = bytearray(cap.tobytes())
    x = (cap.width - tw) // 2
    y = max(0, min(int(cap.height * .43) - th // 2, cap.height - th))
    for n, value in enumerate(letters):
        row, column = divmod(n, tw)
        at = 4 * ((y + row) * cap.width + x + column)
        letter = value / 255
        for channel in range(3):
            pixels[at + channel] = byte(pixels[at + channel] * (1 - letter) + 14 * letter)
    return Image.frombytes('RGBA', cap.size, bytes(pixels))


@lru_cache(maxsize=None)
def drawing(glyph):
    """(image, kind) for a button in the keyboard set."""
    from PIL import Image
    if glyph in ('dpad_up_down', 'dpad_left_right'):
        caps = [keycap(n, 256) for n in (('6', '5') if glyph == 'dpad_up_down' else ('2', '1'))]
        gap = 14
        group = Image.new('RGBA', (sum(c.width for c in caps) + gap, max(c.height for c in caps)))
        x = 0
        for cap in caps:
            group.alpha_composite(cap, (x, (group.height - cap.height) // 2))
            x += cap.width + gap
        return group, 'key-pair'
    if glyph in KEYS:
        return keycap(KEYS[glyph]), 'keycap'
    named = dict(r2='mouse-left', l2='mouse-right', right_stick='mouse-move', left_stick='wasd')
    if glyph in named:
        return master(named[glyph]).copy(), named[glyph]
    raise ValueError('No keyboard or mouse drawing for ' + glyph)


def placed(e, icon, kind):
    """icon at the bitmap's original size, centred where the original drew its button."""
    from PIL import Image, ImageFilter
    width, height = e['width'], e['height']
    bx0, by0, bx1, by1 = e['box']
    bw, bh = bx1 - bx0, by1 - by0
    cx, cy = (bx0 + bx1) / 2, (by0 + by1) / 2
    if e['role'] == 'label' and max(width, height) < 40:  # the weapon HUD's R1/R2: use it all
        cx, cy, maxw, maxh = width / 2, height / 2, width, height
    elif e['role'] == 'label':
        maxw, maxh = min(width * .72, max(bw * 1.45, 28)), min(height * .64, max(bh * 1.7, 23))
    else:
        maxw, maxh = min(width * .92, bw), min(height * .92, bh)
    if kind == 'keycap' and len(KEYS.get(e['glyph'], '')) > 1:
        maxw = min(width * .90, max(maxw, width * .64))
    if kind.startswith('mouse'):  # a mouse must stay tall, not flatten into a trigger
        maxh = min(height * .86, max(maxh, height * .65))
        maxw = min(width * .82, max(maxw, width * .52))
    if kind == 'wasd':
        maxw = min(width * .92, max(maxw, width * .74))
        maxh = min(height * .84, max(maxh, height * .58))
    if e['glyph'] == 'options':
        cx, cy, maxw, maxh = width / 2, height / 2, width * .80, height * .90
    factor = min(maxw / icon.width, maxh / icon.height)
    icon = icon.resize((max(1, round(icon.width * factor)), max(1, round(icon.height * factor))),
                       Image.Resampling.LANCZOS)
    canvas = Image.new('RGBA', (width, height))
    canvas.alpha_composite(icon, (max(0, min(width - icon.width, round(cx - icon.width / 2))),
                                  max(0, min(height - icon.height, round(cy - icon.height / 2)))))
    if e['soft']:
        canvas = canvas.filter(ImageFilter.GaussianBlur(max(.35, width / 100)))
    return canvas


def keyboard(entry, image):
    # Menus show the keys that act there (Space selects, C goes back): the runtime has no
    # menu-aware mouse routing, so a left-click or Esc prompt would not be true.
    from PIL import Image
    if entry['key'].startswith('MenuApp-') and entry['id'] in MENU_BACKINGS:
        return Image.new('RGBA', image.size)
    icon, kind = drawing(entry['glyph'])
    return placed(entry, icon, kind)


PAINTERS = dict(xbox=xbox, keyboard=keyboard)


# --- cached preparation ----------------------------------------------------------------------

def _fingerprint(game, prompt_set):
    digest = hashlib.sha256(f'{VERSION}:{prompt_set}:'.encode())
    for path in [Path(game) / 'eboot.bin', Path(__file__)] + sorted(p for p in ASSETS.rglob('*') if p.is_file()):
        digest.update(path.name.encode())
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def prepare(game, state, prompt_set, log=print):
    """[(path relative to the game folder, generated file)] for the selected set; empty for the
    game's own PlayStation prompts. Built once per executable, set and art version."""
    if prompt_set not in SETS:
        raise ValueError(f'Button prompts must be one of {", ".join(SETS)}')
    root = Path(state) / 'button-prompts'
    if prompt_set == 'playstation':
        return []
    try:
        import PIL  # noqa: F401
        import unicorn  # noqa: F401
    except ImportError as error:
        if error.name == 'PIL':
            log('Portable edition: optional prompt artwork is unavailable. Keeping PlayStation icons.')
            return []
        raise ValueError(f'{prompt_set.capitalize()} button prompts need {error.name}; this '
                         'installation was built without it.') from error
    import order1886_glyph_mod as glyphs
    folder = root / prompt_set
    stamp = folder / 'stamp.json'
    fingerprint = _fingerprint(game, prompt_set)
    try:
        recorded = json.loads(stamp.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        recorded = {}
    built = folder / glyphs.SETS[prompt_set]
    if recorded.get('fingerprint') != fingerprint or not all((built / f).is_file() for f in recorded.get('files', [])):
        log(f'Building {prompt_set} button prompts from your game files (first use only)...')
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir(parents=True)
        reviewed = plan(prompt_set)
        resources = sorted({e['resource'] for e in reviewed.values() if e['role'] != 'keep'})
        missing = [r for r in resources if not (Path(game) / glyphs.ui.NAMESPACE / r).is_file()]
        if missing:
            raise ValueError('Button prompts are verified with CUSA00076 1.02; this game has no '
                             f'{missing[0]}. Choose PlayStation prompts.')
        previous, glyphs.RESOURCES = glyphs.RESOURCES, resources
        try:
            _, total = glyphs.build(str(game), prompt_set, str(folder), plan=reviewed,
                                    log=lambda line: None, painter=PAINTERS[prompt_set])
        except SystemExit as error:  # the decoder refuses an unverified executable
            raise ValueError(f'{error} Choose PlayStation prompts.') from None
        finally:
            glyphs.RESOURCES = previous
        files = sorted(p.relative_to(built).as_posix() for p in built.rglob('*') if p.is_file())
        temporary = stamp.with_suffix('.tmp')
        temporary.write_text(json.dumps(dict(fingerprint=fingerprint, files=files, bitmaps=total)),
                             encoding='utf-8')
        os.replace(temporary, stamp)
        log(f'{prompt_set.capitalize()} button prompts ready: {total} bitmaps.')
        recorded = dict(files=files)
    return [(Path(f), built / f) for f in recorded['files']]
