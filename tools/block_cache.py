"""Offline protocol 774 block model baker. Uses only the visual Assets index.

ABQ1 stores whole model spans, not a flattened mesh per state. The renderer
owns level-dependent water surfaces, including water around submerged models.
The audit contains resource IDs, counters and fixed reason codes only.
"""
from collections import Counter
from dataclasses import dataclass, field
from functools import lru_cache
import json
import math
import os
from pathlib import Path
import re
import struct
from typing import NamedTuple, Optional
import zipfile
import zlib

from tools.item_visuals import frame as read_frame

try:
    from tools import block_special
except ImportError:
    block_special = None
special = getattr(block_special, 'special', None)
supplement = getattr(block_special, 'supplement', None)


HEADER = struct.Struct('<4sHH7I')
SPAN = struct.Struct('<IHH')
VERTICES = struct.Struct('<20h')
MATERIAL = struct.Struct('<HBB')
MAX_BYTES = 32 << 20
MAX_REFS, MAX_QUADS = 64, 2048  # PreviewBlocks per-state limits.
OPAQUE, INVISIBLE = 1, 2
SHADE, CUTOUT, TRANSLUCENT, TWO_SIDED = 1, 2, 4, 8
FLUIDS = {'water', 'lava', 'bubble_column'}
SUBMERGED = {'kelp', 'kelp_plant', 'seagrass', 'tall_seagrass'}
HIDDEN = {'air', 'cave_air', 'void_air', 'structure_void', 'barrier', 'light', 'moving_piston'}
ID = re.compile(r'[a-z0-9_.-]+:[a-z0-9_./-]+')
BAD_ASSET = (ValueError, RecursionError, OSError, EOFError, zipfile.BadZipFile, zlib.error)


class Invalid(ValueError):
    """A fixed, non-asset-derived diagnostic for the private audit."""


def _id(value):
    if not isinstance(value, str) or not value or len(value) > 240:
        raise Invalid('invalid_resource')
    name = value if ':' in value else 'minecraft:' + value
    if not ID.fullmatch(name) or any(p in ('', '.', '..') for p in name.replace(':', '/').split('/')):
        raise Invalid('invalid_resource')
    return name


def _path(folder, name, suffix='.json'):
    ns, path = name.split(':', 1)
    return f'assets/{ns}/{folder}/{path}{suffix}'


def _integer(value, lo, hi):
    return type(value) is int and lo <= value <= hi


def _vector(value, count):
    if (not isinstance(value, (list, tuple)) or len(value) != count or
            not all(type(x) in (int, float) and -4096 <= x <= 4096 for x in value)):
        raise Invalid('invalid_coordinates')
    return value


def _quarter(value):
    if type(value) not in (int, float) or value % 90:
        raise Invalid('invalid_rotation')
    return int(value // 90) % 4


def _condition(expr, depth=0):
    """Compile multipart predicates once. A missing property never matches."""
    if not isinstance(expr, dict) or depth > 16:
        raise Invalid('invalid_condition')
    tests = []
    for key, value in expr.items():
        if key in ('AND', 'OR'):
            if not isinstance(value, list) or not value:
                raise Invalid('invalid_condition')
            children = [_condition(e, depth + 1) for e in value]
            fn = all if key == 'AND' else any
            tests.append(lambda props, fn=fn, children=children: fn(t(props) for t in children))
        else:
            if type(value) is bool:
                value = str(value).lower()
            if not isinstance(value, str) or not value:
                raise Invalid('invalid_condition')
            negate = value.startswith('!')
            options = frozenset(value[int(negate):].split('|'))
            if '' in options:
                raise Invalid('invalid_condition')
            tests.append(lambda p, k=key, v=options, no=negate: k in p and ((p[k] in v) != no))
    return lambda props: all(test(props) for test in tests)


def _choices(value):
    nodes = value if isinstance(value, list) else [value]
    if not nodes or len(nodes) > 1024:
        raise Invalid('invalid_variants')
    choices = []
    for node in nodes:
        if not isinstance(node, dict):
            raise Invalid('invalid_variant')
        weight = node.get('weight', 1)
        lock = node.get('uvlock', False)
        if not _integer(weight, 1, 0x7fffffff) or type(lock) is not bool:
            raise Invalid('invalid_variant')
        choices.append((weight, (_id(node.get('model')), _quarter(node.get('x', 0)),
                                 _quarter(node.get('y', 0)), lock)))
    return choices


def _rules(node):
    if not node:
        raise Invalid('missing_blockstate')
    variants = node.get('variants')
    parts = node.get('multipart')
    if isinstance(variants, dict) and variants and parts is None:
        rules = []
        for predicate, entry in variants.items():
            attrs = {}
            for item in predicate.split(',') if predicate else ():
                key, sep, value = item.partition('=')
                if not sep or not key or key in attrs:
                    raise Invalid('invalid_variant_key')
                attrs[key] = value
            rules.append((len(attrs), _condition(attrs), _choices(entry)))
        rules.sort(key=lambda r: -r[0])
        return [(test, choices) for _, test, choices in rules], False
    if isinstance(parts, list) and parts and variants is None:
        rules = []
        for part in parts:
            if not isinstance(part, dict):
                raise Invalid('invalid_multipart')
            rules.append((_condition(part.get('when', {})), _choices(part.get('apply'))))
        return rules, True
    raise Invalid('invalid_blockstate')


def _pick(choices, state, part):
    if len(choices) == 1:
        return 0
    # There is no world position in ABQ1. Use a stable weighted sample for
    # each (global state, part), independent of Python's randomized hash.
    total = sum(weight for weight, _ in choices)
    sample = zlib.crc32(struct.pack('<II', state, part)) * total >> 32
    for i, (weight, _) in enumerate(choices):
        if sample < weight:
            return i
        sample -= weight
    raise AssertionError('weight sum')


# Each entry is (normal, increasing texture U, increasing texture V).
# Vertices run TL -> BL -> BR -> TR, so V cross U is the outward normal.
# Signed axes use 1=x, 2=y, 3=z. Retain reversed extents for inner faces.
AXES = {
    'west':  (-1,  3, -2),
    'east':  ( 1, -3, -2),
    'down':  (-2,  1, -3),
    'up':    ( 2,  1,  3),
    'north': (-3, -1, -2),
    'south': ( 3,  1, -2),
}
FACES = {normal: (i, u, v) for i, (normal, u, v) in enumerate(AXES.values(), 1)}
CORNERS = ((0, 0), (0, 1), (1, 1), (1, 0))


def _turn(point, rx, ry):
    x, y, z = point
    for _ in range(rx):
        y, z = z, -y
    for _ in range(ry):
        x, z = -z, x
    return x, y, z


@lru_cache(maxsize=96)
def _axis(axis, rx, ry):
    unit = [0, 0, 0]
    unit[abs(axis) - 1] = 1 if axis > 0 else -1
    return next(i * n for i, n in enumerate(_turn(unit, rx, ry), 1) if n)


def _element_rotation(node):
    if node is None:
        return None
    if not isinstance(node, dict) or node.get('axis') not in ('x', 'y', 'z'):
        raise Invalid('invalid_element_rotation')
    angle = node.get('angle')
    rescale = node.get('rescale', False)
    if (type(angle) not in (int, float) or not -360 <= angle <= 360 or
            type(rescale) is not bool):
        raise Invalid('invalid_element_rotation')
    origin = _vector(node.get('origin', (8, 8, 8)), 3)
    i = 'xyz'.index(node['axis'])
    a, b = (i + 1) % 3, (i + 2) % 3
    c, s = math.cos(math.radians(angle)), math.sin(math.radians(angle))
    if rescale:
        if abs(c) < 1e-6:
            raise Invalid('invalid_rescale')
        scale = 1 / abs(c)
        c, s = c * scale, s * scale

    def rotate(p):
        x, y = p[a] - origin[a], p[b] - origin[b]
        p[a], p[b] = origin[a] + c*x - s*y, origin[b] + s*x + c*y

    return rotate


def _geometry(bounds, rotation, direction, face, rx, ry, lock):
    """Return four xyzuv tuples in 1/256-block units and a rotated cull ID."""
    if direction not in AXES or not isinstance(face, dict):
        raise Invalid('invalid_face')
    normal, u_axis, v_axis = AXES[direction]
    cull = face.get('cullface')
    if cull is not None and (not isinstance(cull, str) or cull not in AXES):
        raise Invalid('invalid_cullface')
    cull_id = FACES[_axis(AXES[cull][0], rx, ry)][0] if cull else 0
    turn = _quarter(face.get('rotation', 0))

    def coord(axis, high):
        return bounds[high ^ (axis < 0)][abs(axis) - 1]

    uv = face.get('uv')
    if uv is None:
        uv = [coord(a, i) if a > 0 else 16 - coord(a, i)
              for i in (0, 1) for a in (u_axis, v_axis)]
    else:
        uv = _vector(uv, 4)

    if lock:
        # Rotate the source face's texture tangents into the destination's
        # world-aligned frame. Rotate the actual subrectangle about (8,8).
        _, world_u, world_v = FACES[_axis(normal, rx, ry)]
        moved_u, moved_v = _axis(u_axis, rx, ry), _axis(v_axis, rx, ry)

    data = []
    for i, (right, bottom) in enumerate(CORNERS):
        p = [0, 0, 0]
        p[abs(normal) - 1] = coord(normal, 1)
        p[abs(u_axis) - 1] = coord(u_axis, right)
        p[abs(v_axis) - 1] = coord(v_axis, bottom)
        if rotation:
            rotation(p)
        x, y, z = _turn((p[0] - 8, p[1] - 8, p[2] - 8), rx, ry)
        su, sv = CORNERS[(i + turn) % 4]
        u, v = uv[2 * su], uv[2 * sv + 1]
        if lock:
            tangents = {moved_u: u, -moved_u: 16-u, moved_v: v, -moved_v: 16-v}
            u, v = tangents[world_u], tangents[world_v]
        data.extend(round(n*16) for n in (x + 8, y + 8, z + 8, u, v))
    if min(data) < -32768 or max(data) > 32767:
        raise Invalid('coordinate_overflow')
    return data, cull_id


def _boundary(data):
    """Conservative occluder proof from actual outward, opaque unit faces."""
    if any(n not in (0, 256) for i, n in enumerate(data) if i % 5 < 3):
        return 0
    points = [tuple(data[i:i+3]) for i in range(0, 20, 5)]
    if len(set(points)) != 4:
        return 0
    a, b, _, d = points
    for i in range(3):
        if all(p[i] == a[i] for p in points):
            j, k = (i+1) % 3, (i+2) % 3
            normal = (b[j]-a[j])*(d[k]-a[k]) - (b[k]-a[k])*(d[j]-a[j])
            if normal and (normal > 0) == (a[i] == 256):
                return 1 << (2*i + int(a[i] == 256))
    return 0


# ABQ1 has no runtime biome or tint channel. Sample a temperate grass/leaf
# colour from the active pack; leave pre-coloured materials untouched.
COLORMAPS = {'grass': 0x91bd59, 'foliage': 0x77ab2f, 'dry_foliage': 0xa37546}
FIXED_TINT = {
    'spruce_leaves': 0x619961, 'birch_leaves': 0x80a755, 'mangrove_leaves': 0x92c648,
    'lily_pad': 0x208030, 'water_cauldron': 0x3f76e4,
}
GRASS = {'grass_block', 'short_grass', 'tall_grass', 'sugar_cane', 'bush', 'fern',
         'potted_fern', 'large_fern', 'wildflowers', 'pink_petals'}
FOLIAGE = {'oak_leaves', 'jungle_leaves', 'acacia_leaves', 'dark_oak_leaves', 'vine'}


def _tint(name, props):
    if name == 'redstone_wire':
        f = int(props.get('power', '0')) / 15
        red = int(255 * (0.4 + 0.6*f if f else 0.3))
        return red << 16 | int(255 * max(0.0, f*f*0.7 - 0.5)) << 8
    if name in ('melon_stem', 'pumpkin_stem', 'attached_melon_stem', 'attached_pumpkin_stem'):
        age = int(props.get('age', '7'))
        return (age * 32) << 16 | (255 - age * 8) << 8 | age * 4
    if name in GRASS:
        return 'grass'
    if name in FOLIAGE:
        return 'foliage'
    if name == 'leaf_litter':
        return 'dry_foliage'
    return FIXED_TINT.get(name, 0xffffff)


class Frame(NamedTuple):
    resource: str
    tint: int
    sheet: tuple
    rect: tuple
    frame: int
    frame_count: int
    sequence_length: int
    frametime: int
    duration: int
    interpolate: bool
    inferred: bool
    server_texture: bool
    server_metadata: bool


class Tile(NamedTuple):
    pixels: bytes
    # Two animations may start with identical pixels but have distinct
    # timelines. Do not alias their texture IDs to one another or a static tile.
    frame: Optional[Frame] = None


def _static_frame(resource, sheet, animation, plan, trace):
    """Keep the actual decoder's selection, including invalid-strip recovery."""
    width, height, frame = plan['width'], plan['height'], plan['index']
    cols = sheet[0] // width
    rect = (frame % cols) * width, (frame // cols) * height, width, height
    args = animation if isinstance(animation, dict) else {}
    frames = args.get('frames')
    if not isinstance(frames, list):
        frames = []
    ticks = args.get('frametime', 1)
    if not _integer(ticks, 1, 0x7fffffff):
        ticks = 1
    duration = ticks
    for candidate in frames:
        if type(candidate) is int and candidate == frame:
            break
        if (isinstance(candidate, dict) and type(candidate.get('index')) is int
                and candidate['index'] == frame and _integer(candidate.get('time', ticks), 1, 0x7fffffff)):
            duration = candidate.get('time', ticks)
            break
    inferred = plan['mode'] != 'mcmeta'
    if inferred:
        trace.warnings.add('inferred_frame' if plan['mode'] == 'strip' else 'invalid_animation')
    return Frame(resource, 0xffffff, sheet, rect, frame, plan['count'], len(frames) or plan['count'],
                 ticks, duration, args.get('interpolate') is True, inferred,
                 resource in trace.server_textures, resource in trace.server_metadata)


def _sample(image):
    """Area filter on premultiplied RGB so transparent edges cannot bleed."""
    width, height, pixels = image
    if width == height == 16:
        return bytes(pixels)

    def spans(size):
        slices = []
        for i in range(16):
            first, last = i * size, (i + 1) * size
            slices.append([(p, min(last, 16*p+16) - max(first, 16*p))
                           for p in range(first//16, (last+15)//16)])
        return slices

    cols = spans(width)
    total = width * height
    result = bytearray()
    for rows in spans(height):
        for column in cols:
            r = g = b = alpha = 0
            for y, dy in rows:
                for x, dx in column:
                    i = (y*width+x)*4
                    weight = pixels[i+3]*dx*dy
                    r += pixels[i]*weight
                    g += pixels[i+1]*weight
                    b += pixels[i+2]*weight
                    alpha += weight
            div = alpha or 1
            result.extend(((r+div//2)//div, (g+div//2)//div, (b+div//2)//div,
                           (alpha+total//2)//total))
    return bytes(result)


def _encode(pixels, color, frame=None):
    alpha = pixels[3::4]
    if frame is None and not any(alpha):
        return None, CUTOUT
    flags = CUTOUT if min(alpha) < 255 else 0
    if flags and any(0 < a < 255 for a in alpha):
        flags |= TRANSLUCENT
    cr, cg, cb = color >> 16, (color >> 8) & 255, color & 255
    rgb = struct.pack('<256H', *(
        ((r*cr//255 >> 3) << 11 | (g*cg//255 >> 2) << 5 | (b*cb//255 >> 3)) if a else 0
        for r, g, b, a in struct.iter_unpack('4B', pixels)))
    return Tile(rgb + alpha, frame), flags


@dataclass
class Trace:
    models: set = field(default_factory=set)
    textures: set = field(default_factory=set)
    server_models: set = field(default_factory=set)
    server_textures: set = field(default_factory=set)
    server_metadata: set = field(default_factory=set)
    animated: set = field(default_factory=set)
    errors: set = field(default_factory=set)
    warnings: set = field(default_factory=set)
    server_blockstate: bool = False

    def merge(self, other):
        self.models.update(other.models)
        self.textures.update(other.textures)
        self.server_models.update(other.server_models)
        self.server_textures.update(other.server_textures)
        self.server_metadata.update(other.server_metadata)
        self.animated.update(other.animated)
        self.errors.update(other.errors)
        self.warnings.update(other.warnings)
        self.server_blockstate |= other.server_blockstate

    def custom(self):
        return bool(self.server_blockstate or self.server_models or
                    self.server_textures or self.server_metadata)


class Visuals:
    """Bounded caches local to a single ordered archive stack."""
    def __init__(self, archives, *, compact=False):
        self.archives = archives
        self.compact = compact
        self.document = lru_cache(maxsize=6 if compact else 160)(self._document)
        self.image = lru_cache(maxsize=4 if compact else 24)(self._image)
        self.texture = lru_cache(maxsize=32 if compact else 128)(self._texture)
        self.generated = lru_cache(maxsize=16 if compact else 256)(_encode)

    def close(self):
        self.document.cache_clear()
        self.image.cache_clear()
        self.texture.cache_clear()
        self.generated.cache_clear()
        self.archives = ()

    def _read(self, path, decoder, limit=None):
        skipped = False
        for i, (archive, _) in enumerate(self.archives):
            if limit is not None and i > limit:
                break
            # The overlay compiler pairs a clock only with the PNG that
            # actually decoded, including after a broken higher override.
            if self.compact and limit is not None and i != limit:
                continue
            if path not in archive.members:
                continue
            try:
                return decoder(archive.read(path), i), i, skipped
            except BAD_ASSET:
                skipped = True
        return None, None, skipped

    def _document(self, path, limit=None):
        def decode(data, _):
            obj = json.loads(data)
            if not isinstance(obj, dict):
                raise Invalid('invalid_json_object')
            return obj
        return self._read(path, decode, limit)

    def _image(self, resource, sprite):
        path = _path('textures', resource, '.png')
        trace = Trace()

        def decode(data, index):
            # If a PNG is overridden, never apply the older layer's frame
            # layout to it. Entity UV sheets must reach special() uncropped.
            meta, mi, bad = self.document(path+'.mcmeta', index) if sprite else (None, None, False)
            animation = meta.get('animation') if meta else None
            image, plan = read_frame(data, animation, sprite=sprite, pack=self.archives[index][1])
            return image, plan, struct.unpack_from('>II', data, 16), animation, mi, bad

        result, index, skipped = self._read(path, decode)
        if skipped:
            trace.warnings.add('invalid_png')
        if result is None:
            return None, None, trace
        image, plan, sheet, animation, mi, bad = result
        trace.textures.add(resource)
        if self.archives[index][1]:
            trace.server_textures.add(resource)
        if bad:
            trace.warnings.add('invalid_metadata')
        if plan and plan.get('normalization'):
            trace.warnings.add('normalized_png')
        frame = None
        if plan and plan.get('mode'):
            trace.animated.add(resource)
            if mi is not None and self.archives[mi][1] and isinstance(animation, dict):
                trace.server_metadata.add(resource)
            frame = _static_frame(resource, sheet, animation, plan, trace)
        return image, frame, trace

    def png(self, resource, trace):
        image, _, used = self.image(resource, False)
        trace.merge(used)
        return image

    def _texture(self, resource, tint):
        trace = Trace()
        trace.textures.add(resource)
        image, frame, used = self.image(resource, True)
        trace.merge(used)
        if image is None:
            trace.errors.add('missing_texture')
            return None, 0, trace
        if isinstance(tint, str):
            colormap = self.png('minecraft:colormap/' + tint, trace)
            color = COLORMAPS[tint]
            if colormap:
                cw, ch, pixels = colormap
                offset = (round((ch-1)*0.68)*cw + round((cw-1)*0.2))*4
                color = int.from_bytes(pixels[offset:offset+3], 'big')
        else:
            color = tint
        tile, flags = _encode(_sample(image), color, frame._replace(tint=color) if frame else None)
        return tile, flags, trace

    def model(self, name, trace):
        textures = {}
        elements = None
        visited = set()
        while name and name != 'minecraft:builtin/entity':
            if name in visited or len(visited) >= 32:
                raise Invalid('model_cycle_or_depth')
            visited.add(name)
            trace.models.add(name)
            node, index, skipped = self.document(_path('models', name))
            if skipped:
                trace.warnings.add('invalid_model_json')
            if node is None:
                raise Invalid('missing_model')
            if self.archives[index][1]:
                trace.server_models.add(name)
            own = node.get('textures', {})
            if not isinstance(own, dict):
                raise Invalid('invalid_textures')
            for key, val in own.items():
                textures.setdefault(key, val)
                if self.compact and (len(textures) > 512 or not isinstance(val, str) or
                                     max(len(key), len(val)) > 240):
                    raise Invalid('invalid_textures')
            if elements is None and 'elements' in node:
                elements = node['elements']
            name = _id(node['parent']) if 'parent' in node else None
        return textures, elements if elements is not None else []


def _reference(textures, val):
    # The shipped heavy_core uses "all" rather than "#all" on all six
    # faces. Accept bare keys only when defined in the model's own scope.
    if isinstance(val, str) and val in textures and not val.startswith('#'):
        val = '#' + val
    seen = set()
    while isinstance(val, str) and val.startswith('#'):
        key = val[1:]
        if key in seen or len(seen) >= 32:
            raise Invalid('texture_cycle_or_depth')
        seen.add(key)
        if key not in textures:
            raise Invalid('missing_variable')
        val = textures[key]
    return _id(val)


@dataclass
class Mesh:
    trace: Trace = field(default_factory=Trace)
    quads: list = field(default_factory=list)
    opaque_faces: int = 0
    index: int = None


def _bake(mesh, source, elements, textures, rx, ry, lock, tint, generated=None):
    if not isinstance(elements, list) or len(elements) > 4096 or not isinstance(textures, dict):
        raise Invalid('invalid_model')
    if not elements:
        raise Invalid('empty_model')
    supplied = {}
    blank = False
    for el in elements:
        if not isinstance(el, dict) or not isinstance(el.get('faces'), dict):
            raise Invalid('invalid_element')
        bounds = (_vector(el.get('from'), 3), _vector(el.get('to'), 3))
        rotation = _element_rotation(el.get('rotation'))
        shade = SHADE if el.get('shade', True) else 0
        for direction, face in el['faces'].items():
            try:
                data, cull = _geometry(bounds, rotation, direction, face, rx, ry, lock)
                if len({tuple(data[i:i+3]) for i in range(0, 20, 5)}) < 4:
                    continue
                resource = _reference(textures, face.get('texture'))
                index = face.get('tintindex')
                color = tint if _integer(index, 0, 0x7fffffff) else 0xffffff
                if isinstance(color, tuple):  # Per-face item tint layers.
                    color = color[index] if index < len(color) else 0xffffff
                if generated and resource in generated:
                    mesh.trace.textures.add(resource)
                    key = resource, color
                    if key not in supplied:
                        image = generated[resource]
                        w, h, raw = image
                        if (not _integer(w, 1, 2048) or not _integer(h, 1, 2048)
                                or w*h > 262144 or len(raw) != w*h*4):
                            raise Invalid('invalid_special_texture')
                        supplied[key] = source.generated(_sample(image), COLORMAPS.get(color, color))
                    tile, alpha = supplied[key]
                else:
                    tile, alpha, used = source.texture(resource, color)
                    mesh.trace.merge(used)
                if tile is None:
                    blank |= bool(alpha)
                    continue
                # Vanilla double planes are already two oppositely wound faces.
                # Do not infer double-sidedness from alpha or zero thickness.
                both = TWO_SIDED if face.get('double_sided') is True else 0
                mesh.quads.append((VERTICES.pack(*data), tile, cull, alpha | shade | both))
                if not alpha:
                    mesh.opaque_faces |= _boundary(data)
            except Invalid as exc:
                mesh.trace.errors.add(str(exc))
    if not mesh.quads and not mesh.trace.errors:
        raise Invalid('transparent_model' if blank else 'empty_model')


class Block:
    """Cache only recipes of this block, independent of irrelevant properties."""
    def __init__(self, source, full_name, materials=None):
        self.source = source
        self.materials = materials or source
        self.trace = Trace()
        self.meshes = {}
        self.rules = []
        self.multipart = False
        node, index, skipped = source.document(_path('blockstates', full_name))
        if skipped:
            self.trace.warnings.add('invalid_blockstate_json')
        if index is not None:
            self.trace.server_blockstate = source.archives[index][1]
        try:
            self.rules, self.multipart = _rules(node)
        except Invalid as exc:
            self.trace.errors.add(str(exc))

    def mesh(self, recipe, tint):
        key = recipe, tint
        if key not in self.meshes:
            mesh = Mesh()
            model, rx, ry, lock = recipe
            try:
                textures, elements = self.source.model(model, mesh.trace)
                _bake(mesh, self.materials, elements, textures, rx, ry, lock, tint)
            except Invalid as exc:
                mesh.trace.errors.add(str(exc))
            if self.source.compact and (len(self.meshes) >= 16 or
                    sum(len(m.quads) for m in self.meshes.values()) >= 2*MAX_QUADS):
                self.meshes.clear()
            self.meshes[key] = mesh
        return self.meshes[key]

    def evaluate(self, state, props, tint):
        trace = Trace()
        trace.merge(self.trace)
        meshes = []
        matched = False
        for i, (condition, choices) in enumerate(self.rules):
            if not condition(props):
                continue
            matched = True
            first = _pick(choices, state, i)
            mesh = self.mesh(choices[first][1], tint)
            if mesh.trace.errors and len(choices) > 1:
                for offset in range(1, len(choices)):
                    alternate = self.mesh(choices[(first+offset) % len(choices)][1], tint)
                    if not alternate.trace.errors:
                        mesh = alternate
                        trace.warnings.add('alternate_variant')
                        break
            trace.merge(mesh.trace)
            if mesh.quads:
                meshes.append(mesh)
                if self.source.compact and (len(meshes) > MAX_REFS or
                        sum(len(m.quads) for m in meshes) > 2*MAX_QUADS):
                    trace.errors.add('state_geometry_limit')
                    return [], trace
            if not self.multipart:
                break
        if not matched and not trace.errors:
            trace.errors.add('unmatched_condition')
        if len(meshes) > MAX_REFS or sum(len(m.quads) for m in meshes) > MAX_QUADS:
            # A single over-complex override must not invalidate the complete
            # preview. Check deduplicated spans before trying the jar fallback.
            distinct = dict.fromkeys(tuple(dict.fromkeys(m.quads)) for m in meshes)
            if len(distinct) > MAX_REFS or sum(map(len, distinct)) > MAX_QUADS:
                trace.errors.add('state_geometry_limit')
                meshes = []
        return meshes, trace


def _extension(adapter, kind, source, name, props, tint):
    if adapter is None:
        return None
    mesh = Mesh()

    def load_png(resource):
        try:
            image = source.png(_id(resource), mesh.trace)
        except Invalid:
            image = None
        if image is None:
            mesh.trace.warnings.add(kind + '_missing_png')
        return image

    try:
        result = adapter(name, dict(props), load_png)
        if result is None:
            return None
        model, generated = result
        mesh.trace.models.add('astra:' + kind + '/' + name)
        # The adapter already placed its geometry in block coordinates.
        _bake(mesh, source, model['elements'], model['textures'], 0, 0, False, tint, generated)
    except Invalid as exc:
        mesh.trace.errors.add(str(exc))
    except Exception:
        # The optional adapter may not support an asset revision. Do not write
        # exception text or expose a partially constructed synthetic model.
        mesh.trace.errors.add(kind + '_error')
    if len(mesh.quads) > MAX_QUADS:
        mesh.trace.errors.add('state_geometry_limit')
    if mesh.trace.errors:
        mesh.quads.clear()
    return mesh


class Tables:
    """Index byte-identical spans. Assign IDs only after fallback selection."""
    def __init__(self):
        self.states = bytearray()
        self.seen = bytearray(65535)
        self.refs = {}
        self.models = {}
        self.model_spans = bytearray()
        self.tiles = {}
        self.nrefs = self.nquads = 0

    def payload_size(self):
        return (len(self.states) + self.nrefs*2 + len(self.model_spans)
                + self.nquads*44 + len(self.tiles)*768)

    def _check_size(self):
        if HEADER.size + self.payload_size() >= MAX_BYTES:
            raise ValueError('ABQ1 exceeds the 32 MiB limit')

    def _model(self, mesh):
        if mesh.index is not None:
            return mesh.index
        packed = {}
        for vertices, tile, cull, flags in mesh.quads:
            tid = self.tiles.setdefault(tile, len(self.tiles))
            if tid >= 65534:
                raise ValueError('too many ABQ1 textures')
            packed[vertices + MATERIAL.pack(tid, cull, flags)] = None
        data = b''.join(packed)
        if data not in self.models:
            if len(self.models) >= 65534 or not 0 < len(packed) <= MAX_QUADS:
                raise ValueError('ABQ1 model table limit')
            self.models[data] = len(self.models)
            self.model_spans.extend(SPAN.pack(self.nquads, len(packed), 0))
            self.nquads += len(packed)
            self._check_size()
        mesh.index = self.models[data]
        return mesh.index

    def put(self, state, meshes, flags):
        if self.seen[state]:
            raise ValueError('duplicate global state ID')
        self.seen[state] = 1
        end = SPAN.size * (state+1)
        if end > len(self.states):
            self.states.extend(bytes(end - len(self.states)))
        indices = dict.fromkeys(self._model(mesh) for mesh in meshes)
        if len(indices) > MAX_REFS or sum(SPAN.unpack_from(self.model_spans, i*SPAN.size)[1]
                                         for i in indices) > MAX_QUADS:
            raise ValueError('ABQ1 state reference limit')
        first = 0
        if indices:
            data = struct.pack(f'<{len(indices)}H', *indices)
            if data not in self.refs:
                self.refs[data] = self.nrefs
                self.nrefs += len(indices)
            first = self.refs[data]
        SPAN.pack_into(self.states, end - SPAN.size, first, len(indices), flags)
        self._check_size()

    def write(self, output):
        # Stream directly to the caller's private staging directory. Never
        # retain another full copy of a potentially large atlas in memory.
        start = output.tell()  # also supports an ABQ1 nested inside an AOB1
        output.write(bytes(HEADER.size))
        crc = 0
        for group in ((self.states,), self.refs, (self.model_spans,), self.models,
                      (tile.pixels for tile in self.tiles)):
            for chunk in group:
                output.write(chunk)
                crc = zlib.crc32(chunk, crc)
        size = output.tell() - start
        if size != HEADER.size + self.payload_size():
            raise AssertionError('ABQ1 section length mismatch')
        nstates = len(self.states) // SPAN.size
        output.seek(start)
        output.write(HEADER.pack(b'ABQ1', 774, 16, nstates, self.nrefs, len(self.models),
                                 self.nquads, len(self.tiles), self.payload_size(), crc))
        return dict(nstates=nstates, nrefs=self.nrefs, nmodels=len(self.models),
                    nquads=self.nquads, ntextures=len(self.tiles), bytes=size,
                    payload_bytes=self.payload_size(), crc32=crc)


def _entries(stream):
    """Stream the report's outer object. Decode each value with json itself."""
    text, pos = '', 0
    decoder = json.JSONDecoder()
    skip = re.compile(r'\s*')

    def peek():
        nonlocal text, pos
        while True:
            pos = skip.match(text, pos).end()
            if pos < len(text):
                return text[pos]
            text, pos = stream.read(65536), 0
            if not text:
                return ''

    def expect(char):
        nonlocal pos
        if peek() != char:
            raise ValueError('expected a blocks.json report object')
        pos += 1

    def value():
        nonlocal text, pos
        peek()
        while True:
            try:
                obj, pos = decoder.raw_decode(text, pos)
                return obj
            except json.JSONDecodeError:
                extra = stream.read(max(65536, len(text)-pos))
                if not extra:
                    raise ValueError('invalid block report') from None
                text, pos = text[pos:] + extra, 0

    expect('{')
    while True:
        key = value()
        expect(':')
        yield key, value()
        if peek() == '}':
            expect('}')
            if peek():
                raise ValueError('unexpected block report data')
            return
        expect(',')


def _registry(stream):
    """Use the explicit per-state properties and IDs, never mixed-radix inference."""
    for key, entry in _entries(stream):
        if not isinstance(key, str) or not key.startswith('minecraft:') or _id(key) != key:
            raise ValueError('invalid block identifier')
        if (not isinstance(entry, dict) or not isinstance(entry.get('states'), list)
                or not entry['states']):
            raise ValueError('missing official block states')
        schema = entry.get('properties')
        if schema is not None and not isinstance(schema, dict):
            raise ValueError('bad block property schema')
        for item in entry['states']:
            if not isinstance(item, dict) or not _integer(item.get('id'), 0, 65534):
                raise ValueError('expected a global state ID below 65535')
            props = item.get('properties', {})
            if not isinstance(props, dict) or any(not isinstance(v, str) for v in props.values()):
                raise ValueError('expected explicit string state properties')
            if schema is not None and (props.keys() != schema.keys() or
                    any(not isinstance(schema[k], list) or v not in schema[k] for k, v in props.items())):
                raise ValueError('inconsistent official state properties')
        yield key, entry['states']


COUNTS = ('states', 'covered', 'missing', 'partial', 'rendered', 'opaque', 'invisible',
          'native_fluid', 'fallback', 'special', 'supplement', 'waterlogged', 'submerged', 'server_states')


def _compile_block(name, states, source, vanilla, tables):
    block = Block(source, 'minecraft:' + name)
    base = None
    total = Counter({key: 0 for key in COUNTS})
    used = Trace()
    reasons, warnings = Counter(), Counter()
    missing_ids, fallback_ids = [], []
    for state in states:
        number = state['id']
        props = state.get('properties', {})
        tint = _tint(name, props)
        meshes, trace = block.evaluate(number, props, tint)
        total['states'] += 1
        if props.get('waterlogged') == 'true':
            total['waterlogged'] += 1
        if name in SUBMERGED:
            total['submerged'] += 1
        # Walls whose post and all four arms are explicitly absent have no
        # matching apply clause. Do not invent a post for those empty states.
        empty_wall = (name.endswith('_wall') and block.multipart and
                      trace.errors == {'unmatched_condition'} and props.get('up') == 'false'
                      and all(props.get(d) == 'none' for d in ('west', 'east', 'north', 'south')))
        hidden = (name in HIDDEN or empty_wall or
                  (name == 'pitcher_crop' and props.get('half') == 'upper'
                   and props.get('age') in ('0', '1', '2') and not meshes))
        flags = 0
        if hidden or name in FLUIDS:
            meshes = []
            trace.errors.clear()
            if hidden:
                flags = INVISIBLE
                reasons['empty_wall' if empty_wall else 'intentional_invisible'] += 1
            else:
                total['native_fluid'] += 1
                reasons['native_fluid'] += 1
        else:
            # A syntactically valid pack override can still have a broken
            # dependency graph. Prefer a complete jar model over missing faces.
            if (trace.errors and trace.errors != {'transparent_model'}
                    and vanilla and trace.custom()):
                if base is None:
                    # Only the broken definition/model graph is replaced.
                    # Independent pack textures can still skin the jar geometry.
                    base = Block(vanilla, 'minecraft:' + name, materials=source)
                ordinary, other = base.evaluate(number, props, tint)
                if ordinary and (not other.errors or not meshes):
                    other.warnings.add('server_fallback')
                    other.warnings.update(trace.errors)
                    meshes, trace = ordinary, other
            if 'transparent_model' in trace.errors:
                trace.errors.remove('transparent_model')
                if not meshes and not trace.errors:
                    flags = INVISIBLE
                    reasons['transparent_model'] += 1
            needs_supplement = (name in ('enchanting_table', 'bell') or
                                (name == 'lectern' and props.get('has_book') == 'true'))
            if needs_supplement and meshes and not trace.errors and not trace.custom():
                # Vanilla provides the stand alone. A pack may already supply
                # the book or bell body. Always keep the complete base mesh.
                extra = _extension(supplement, 'supplement', source, name, props, tint)
                if (extra and extra.quads and not extra.trace.errors and len(meshes) < MAX_REFS
                        and sum(len(m.quads) for m in meshes) + len(extra.quads) <= MAX_QUADS):
                    meshes.append(extra)
                    trace.merge(extra.trace)
                    total['supplement'] += 1
                else:
                    trace.warnings.add('supplement_error' if extra else 'supplement_unavailable')
            elif not meshes and not flags:
                replacement = _extension(special, 'special', source, name, props, tint)
                if replacement:
                    if replacement.quads:
                        trace.warnings.update(trace.errors - {'empty_model'})
                        trace.errors.clear()
                        meshes = [replacement]
                        total['special'] += 1
                    trace.merge(replacement.trace)
        if meshes:
            total['rendered'] += 1
            faces = 0
            for mesh in meshes:
                faces |= mesh.opaque_faces
            if faces == 63 and not trace.errors:
                flags = OPAQUE
                total['opaque'] += 1
            if not trace.errors:
                total['covered'] += 1
            else:
                total['partial'] += 1
        elif flags == INVISIBLE:
            total['invisible'] += 1
        else:
            total['fallback'] += 1
            fallback_ids.append(number)
            if name not in FLUIDS and not trace.errors:
                trace.errors.add('no_geometry')
        if trace.errors:
            total['missing'] += 1
            missing_ids.append(number)
            reasons.update(trace.errors)
        if trace.custom():
            total['server_states'] += 1
        warnings.update(trace.warnings)
        used.merge(trace)
        tables.put(number, meshes, flags)

    if total['states'] != sum(total[k] for k in ('covered', 'missing', 'invisible', 'native_fluid')):
        raise AssertionError('invalid state coverage partition')
    result = dict(total, models=sorted(used.models), textures=sorted(used.textures),
                  server_override=used.custom(),
                  server_visual=bool(used.server_models or used.server_textures or used.server_metadata),
                  server_blockstate=used.server_blockstate, server_models=sorted(used.server_models),
                  server_textures=sorted(used.server_textures), server_metadata=sorted(used.server_metadata),
                  animated=sorted(used.animated), missing_ids=missing_ids, fallback_ids=fallback_ids,
                  reasons=dict(reasons), warnings=dict(warnings))
    return result, total, used


def _private(path, text=False):
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    return os.fdopen(fd, 'w', encoding='ascii') if text else os.fdopen(fd, 'wb')


def _inventory(archives):
    """Differentiate pack files that merely exist from assets used by states."""
    counts = Counter(blockstates=0, models=0, textures=0, metadata=0)
    for archive, custom in archives:
        if not custom:
            continue
        for path in archive.members:
            parts = path.split('/', 2)
            if len(parts) != 3:
                continue
            rel = parts[2]
            if rel.startswith('blockstates/') and rel.endswith('.json'):
                counts['blockstates'] += 1
            elif rel.startswith('models/block/') and rel.endswith('.json'):
                counts['models'] += 1
            elif rel.startswith('textures/block/'):
                if rel.endswith('.png'):
                    counts['textures'] += 1
                elif rel.endswith('.png.mcmeta'):
                    counts['metadata'] += 1
    return dict(counts)


def build(archives, registry, out, *, motion_entries=None):
    """Bake reports/blocks.json to a new private ABQ1 and per-block audit.

    archives uses asset_cache.Sources.archives: (Assets, is_server_pack) pairs.
    covered + missing + native_fluid + invisible = states; partial is a subset
    of missing. fallback counts all unbound non-invisible states, fluids included.
    special and supplement count states, never extra blocks or extra coverage.
    Passing an empty motion_entries list selects the low-memory compiler.
    Only the animation recipes are retained instead of a JSON audit.
    """
    path = Path(registry)
    if path.is_dir():
        path /= 'blocks.json'
    if path.stat().st_size > 32 << 20:
        raise ValueError('oversized block report')
    archives = sorted(archives, key=lambda pair: not pair[1])
    compact = motion_entries is not None
    source = Visuals(archives, compact=compact)
    jars = [pair for pair in archives if not pair[1]]
    vanilla = Visuals(jars, compact=compact) if jars and len(jars) != len(archives) else None
    tables = Tables()
    blocks, counts, all_used = {}, Counter(), Trace()
    try:
        with path.open(encoding='utf-8') as stream:
            for full_name, states in _registry(stream):
                name = full_name.split(':', 1)[1]
                if name in blocks:
                    raise ValueError('duplicate registry block')
                info, totals, used = _compile_block(name, states, source, vanilla, tables)
                if compact:
                    info = {k: info[k] for k in ('server_states', 'server_blockstate', 'missing')}
                blocks[name] = info
                counts.update(totals)
                all_used.merge(used)
    finally:
        source.close()
        if vanilla:
            vanilla.close()
    summary = dict(counts, blocks=len(blocks),
                   server_blocks=sum(bool(info['server_states']) for info in blocks.values()),
                   server_blockstates=sum(info['server_blockstate'] for info in blocks.values()),
                   server_models=len(all_used.server_models), server_textures=len(all_used.server_textures),
                   animated_textures=len(all_used.animated),
                   missing_blocks=sum(bool(info['missing']) for info in blocks.values()))
    out = Path(out)
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    binary = out / 'blocks.abq'
    audit = out / 'blocks.audit.json'
    created = []
    try:
        with _private(binary) as output:
            created.append(binary)
            summary.update(tables.write(output))
        frames = [dict(tile.frame._asdict(), texture_id=idx)
                  for tile, idx in tables.tiles.items() if tile.frame]
        summary['static_frames'] = len(frames)
        if compact:
            motion_entries.extend(frames)
            return summary
        with _private(audit, text=True) as output:
            created.append(audit)
            record = dict(format='ABQ1', protocol=774, summary=summary, static_frames=frames,
                          server_inventory=_inventory(archives), blocks=blocks)
            json.dump(record, output, sort_keys=True, separators=(',', ':'), allow_nan=False)
            output.write('\n')
    except BaseException:
        for path in created:
            path.unlink(missing_ok=True)
        raise
    return summary
