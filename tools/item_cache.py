"""Compile private item sprites from local visual archives, with no client runtime."""
from bisect import bisect_right
from collections import Counter, defaultdict
from functools import lru_cache
import json
import math
import os
from pathlib import Path
import re
import struct
import zlib
import zipfile

from tools import item_visuals as visual

CRAFTING=('crafting_table_top','crafting_table_front','crafting_table_side','oak_planks')
ENTRY=struct.Struct('<QQfI128s')
# Multiple resource layers contribute independent keys to one bank. The
# bound for a single untrusted definition stays smaller than the bank.
LIMIT=16384
SELECTOR_LIMIT=8192


class IconLimit(ValueError):
    """The selector table cannot be represented by the native reader."""


class SelectorLimit(IconLimit):
    """One visual definition has too many selectors."""


# The alpha-weighted sampler and inventory silhouettes below are the user's
# native-client/tools/item_tiles.py algorithms (2ec89dc).

def silhouette(tile, name):
    """Fit a small construction piece to the icon grid without losing its material."""
    colors = struct.unpack('<64H', tile)
    if 0 in colors:
        return tile  # supplied shape, already has transparency
    if name.endswith('_button'):
        rows = (0, 0, 0x3c, 0x7e, 0x7e, 0x3c, 0, 0)
    elif name.endswith('_slab'):
        rows = (0, 0, 255, 255, 255, 255, 0, 0)
    elif name.endswith('_stairs'):
        rows = (0x0f,)*4 + (255,)*4
    else:
        rows = (0, 0, 0, 0x7e, 255, 0, 0, 0)
    result = []
    for i, color in enumerate(colors):
        row, x = divmod(i, 8)
        if not rows[row] & (1 << x):
            color = 0
        elif row < 7 and not rows[row + 1] & (1 << x):
            color = max(1, (color & 0xf7de) >> 1)
        result.append(color)
    return struct.pack('<64H', *result)


def downsample(rgba):
    # RGB in a transparent texel is undefined. An ordinary area resize darkens
    # torches and thin tools. Weight color by coverage before quantizing to 565.
    result = []
    for y in range(0, 16, 2):
        for x in range(0, 16, 2):
            p = (y * 16 + x) * 4
            group = (p, p+4, p+64, p+68)
            alpha = sum(rgba[i+3] for i in group)
            if alpha < 88 * 4:
                result.append(0)
                continue
            r, g, b = ((sum(rgba[i+c] * rgba[i+3] for i in group) + alpha // 2) // alpha
                       for c in range(3))
            result.append(max(1, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3))
    return struct.pack('<64H', *result)


def hash_key(name):
    # Non-security, in-memory tag only. No strings are stored in the client.
    h=0xcbf29ce484222325
    for v in name.encode('utf8'):
        h=((h^v)*0x100000001b3)&0xffffffffffffffff
    return h | (1<<63)


def resource(value):
    if not isinstance(value,str) or not value or len(value)>240:
        return None
    full=value if ':' in value else 'minecraft:'+value
    if (not re.fullmatch(r'[a-z0-9_.-]+:[a-z0-9_./-]+',full) or
            any(p in ('','.','..') for p in full.replace(':','/').split('/'))):
        return None
    return full


def asset(kind,identifier,suffix='.json'):
    namespace,name=identifier.split(':',1)
    return f'assets/{namespace}/{kind}/{name}{suffix}'


def tiles(rgba):
    """Keep transparent RGB565 zero distinct from opaque black (one)."""
    if not rgba:
        return None
    peak = max(rgba[3::4])
    if not peak:
        # A selected, explicitly transparent texture must win the lookup.
        # Both native samplers skip zero texels; a missing record falls back.
        return bytes(128), bytes(512)
    if peak < 88:
        # A faint but visible model (e.g. a translucent material) must survive
        # the binary alpha cutoff in both atlases.
        rgba = bytearray(rgba)
        rgba[3::4] = bytes(a*255//peak for a in rgba[3::4])
    values = [max(1, (r>>3)<<11 | (g>>2)<<5 | b>>3) if a >= 88 else 0
              for r, g, b, a in struct.iter_unpack('4B', rgba)]
    small = downsample(rgba)
    if not any(small):
        # A one-pixel-wide diagonal can disappear entirely at 8x8.
        small = struct.pack('<64H', *(next((values[p+q] for q in (0, 1, 16, 17)
                                              if values[p+q]), 0)
                                       for y in range(0, 16, 2) for p in range(y*16, y*16+16, 2)))
    return small, struct.pack('<256H', *values)


def icon(png):
    bitmap, _ = visual.frame(png)
    w, h, raw = bitmap
    if w != h:
        size = min(w, h)
        bitmap = (size, size, b''.join(raw[y*w*4:(y*w+size)*4] for y in range(size)))
    return tiles(visual.flat(bitmap))


def _kind(value):
    return value.split(':')[-1] if isinstance(value, str) else ''


def _list(value):
    return value if isinstance(value, list) else []


_MAX_FLOAT = float.fromhex('0x1.fffffep+127')


def _float(value):
    if type(value) not in (int, float) or not -_MAX_FLOAT <= value <= _MAX_FLOAT:
        return None
    return struct.unpack('<f', struct.pack('<f', value))[0]


def _float_at(rank):
    # Signed magnitude orders all finite float32 values, with one zero.
    x = struct.unpack('<f', struct.pack('<I', abs(rank)))[0]
    return -x if rank < 0 else x


def _threshold(value, scale):
    """Lowest representable float32 matching the scaled Java predicate."""
    value, scale = _float(value), _float(scale)
    if value is None or not scale or scale < 0:
        return None
    if scale == 1:
        return value
    # Rounding threshold/scale to float32 can skip the first matching
    # input. Search the actual rounded product predicate (at most 32 steps).
    lo, hi = -0x7f7fffff, 0x7f800000
    while lo < hi:
        mid = (lo+hi)//2
        product = _float_at(mid)*scale
        if -_MAX_FLOAT <= product <= _MAX_FLOAT:
            product = _float(product)
        if product >= value:
            hi = mid
        else:
            lo = mid+1
    return _float_at(lo) if lo < 0x7f800000 else None


_ERRORS = (ValueError, KeyError, OSError, RecursionError, zipfile.BadZipFile,
           zlib.error, struct.error, OverflowError, NotImplementedError)


def _read(archive, path):
    # The normal caller already uses asset_cache.Assets. Also support a
    # standalone ZipFile or an indexed archive implementing members/read.
    if hasattr(archive, 'getinfo') and archive.getinfo(path).file_size > 1 << 20:
        raise ValueError('large visual')
    data = archive.read(path)
    if len(data) > 1 << 20:
        raise ValueError('large visual')
    return data


def _json(archive, path):
    data = json.loads(_read(archive, path))
    if not isinstance(data, dict):
        raise ValueError('expected visual object')
    return data


class Picture:
    def __init__(self):
        self.rgba = None
        self.method = 'missing'
        self.models = {}
        self.textures = {}
        self.reasons = set()
        self.dynamic = set()
        self.adjustments = set()
        self.missing = set()
        self.tints = []

    def merge(self, other):
        self.models.update(other.models)
        self.textures.update(other.textures)
        self.reasons.update(other.reasons)
        self.dynamic.update(other.dynamic)
        self.adjustments.update(other.adjustments)
        self.missing.update(other.missing)
        self.tints.extend(other.tints)

    def valid(self):
        return self.rgba is not None

    @property
    def transparent(self):
        return self.valid() and not any(self.rgba[3::4])

    def accept(self, method, pixels, inputs):
        # An empty projection or a failed layer is not an authored blank.
        # Check source alpha only on the exceptional zero-coverage path.
        if pixels is None:
            return False
        if not any(pixels[3::4]) and (not inputs or any(
                image is None or any(image[2][3::4]) for image in inputs)):
            return False
        self.method, self.rgba = method, pixels
        return True

    def metadata(self):
        return dict(method=self.method, transparent=self.transparent, model=next(iter(self.models), None),
                    models=self.models, textures=self.textures, adjustments=sorted(self.adjustments),
                    missing_textures=sorted(self.missing), tints=self.tints,
                    fallback=bool(self.reasons), reasons=sorted(self.reasons),
                    dynamic=sorted(self.dynamic),
                    server_visual='server' in self.models.values() or 'server' in self.textures.values())


class Materials:
    """Per-draw image lookup shared by static and animated icons.

    A recursive closure would keep its decoded sheets alive until the next
    cyclic collection. This short-lived object releases them after each draw.
    """
    def __init__(self, source, textures, vanilla, *, picture=None, selected=None):
        self.source = source
        self.textures = textures
        self.vanilla = vanilla
        self.picture = picture
        self.local = dict(selected or ())
        self.retained = 0

    def __call__(self, value):
        key = self.source._resolve(self.textures, value)
        if not key:
            return None
        if key not in self.local:
            pixels, origin = self.source.image(key, self.vanilla)
            if pixels:
                if self.picture:
                    self.picture.textures[key] = origin
            else:
                trim = re.fullmatch(r'minecraft:trims/items/([a-z]+_trim)_([a-z0-9_]+)', key)
                if trim:
                    prefix = 'minecraft:trims/color_palettes/'
                    pixels = visual.palette(self('minecraft:trims/items/'+trim[1]),
                                            self(prefix+'trim_palette'), self(prefix+trim[2]))
                    if pixels and self.picture:
                        self.picture.adjustments.add('palette')
                if not pixels and self.picture:
                    self.picture.missing.add(key)
            if self.source.compact and pixels:
                self.retained += len(pixels[2])
                if self.retained > 4 << 20:
                    raise ValueError('item material budget')
            self.local[key] = pixels
        return self.local[key]


class Sources:
    """Keep the visual archive owning a texture paired with its own mcmeta."""
    def __init__(self, archives, *, compact=False):
        self.compact = compact
        self.archives = []
        for archive, custom in archives:
            members = archive.members if hasattr(archive, 'members') else set(archive.namelist())
            self.archives.append((archive, members, 'server' if custom else 'vanilla'))
        self.archives.sort(key=lambda entry: entry[2] != 'server')
        self.frames = {}
        self.normalized = {}
        self.decoded = set()
        self.bad = set()
        # Instance-local caches. Never let one pack leak into the next build.
        self.document = lru_cache(6 if compact else 128)(self._document)
        self.model = lru_cache(4 if compact else 128)(self._model)
        self.image = lru_cache(6 if compact else 64)(self._image)
        self.draw = lru_cache(24 if compact else 1024)(self._draw)

    def close(self):
        for cache in (self.document, self.model, self.image, self.draw):
            cache.cache_clear()
        self.archives.clear()

    def _document(self, kind, ref, vanilla=False):
        path = asset(kind, ref)
        for archive, members, origin in self.archives:
            if path not in members or vanilla and origin == 'server':
                continue
            try:
                node = _json(archive, path)
                if kind == 'items' and not isinstance(node.get('model'), dict):
                    raise ValueError('missing item model')
                return node, origin
            except _ERRORS:
                self.bad.add((origin, path))
        return {}, None

    def _image(self, ref, vanilla=False):
        path = asset('textures', ref, '.png')
        for archive, members, origin in self.archives:
            if path not in members or vanilla and origin == 'server':
                continue
            metadata = path+'.mcmeta'
            animation = None
            if metadata in members:
                try:
                    animation = _json(archive, metadata).get('animation')
                except _ERRORS:
                    self.bad.add((origin, metadata))
            try:
                sprite = not ref.split(':', 1)[1].startswith(('entity/', 'colormap/'))
                image, plan = visual.frame(_read(archive, path), animation, sprite, origin == 'server')
                if plan and not self.compact:
                    if plan.get('normalization'):
                        self.normalized[ref] = plan['normalization']
                    if plan['mode'] and (origin == 'server' or ref not in self.frames):
                        self.frames[ref] = dict(plan, source=origin)
                if not self.compact:
                    self.decoded.add((origin, ref))
                return image, origin
            except _ERRORS:
                self.bad.add((origin, path))
        return None, None

    def audit_images(self):
        """Include standalone item PNGs even if not reachable from a default."""
        totals = {}
        for _, members, origin in self.archives:
            stats = totals.setdefault(origin, dict(total=0, referenced=0, decoded=0))
            for path in members:
                match = re.fullmatch(r'assets/([^/]+)/textures/(item/.+)\.png', path)
                if not match:
                    continue
                ref = resource(':'.join(match.groups()))
                if not ref:
                    continue
                stats['total'] += 1
                if (origin, ref) in self.decoded:
                    stats['referenced'] += 1
                else:
                    self.image(ref, origin == 'vanilla')
                stats['decoded'] += (origin, ref) in self.decoded
        return totals

    def _model(self, ref, vanilla=False):
        merged = dict(textures={}, models={}, warnings=set())
        for _ in range(24):
            if not ref or ref in ('minecraft:builtin/generated', 'minecraft:builtin/entity'):
                break
            if ref in merged['models']:
                merged['warnings'].add('parent_cycle')
                break
            node, origin = self.document('models', ref, vanilla)
            if not origin:
                if merged['models'] and ref not in ('minecraft:item/generated', 'minecraft:item/handheld'):
                    merged['warnings'].add('missing_parent')
                break
            merged['models'][ref] = origin
            if isinstance(node.get('textures'), dict):
                for key, value in node['textures'].items():
                    if isinstance(value, str):
                        merged['textures'].setdefault(key, value)
                        if self.compact and (len(merged['textures']) > 512 or
                                             max(len(key), len(value)) > 240):
                            raise ValueError('model texture budget')
            for field in ('elements', 'gui_light', 'overrides'):
                if field in node:
                    merged.setdefault(field, node[field])
            display = node.get('display')
            if isinstance(display, dict) and isinstance(display.get('gui'), dict):
                merged.setdefault('gui', display['gui'])
            ref = resource(node.get('parent'))
        else:
            merged['warnings'].add('parent_depth')
        return merged

    @staticmethod
    def _resolve(textures, value):
        for _ in range(24):
            if not isinstance(value, str) or not value.startswith('#'):
                return resource(value)
            value = textures.get(value[1:])
        return None

    def _draw(self, ref, tints, vanilla, special):
        picture = Picture()
        model = self.model(ref, vanilla) if ref else dict(textures={}, models={}, warnings=set())
        picture.models.update(model['models'])
        picture.reasons.update(model['warnings'])
        textures = model['textures']
        image = Materials(self, textures, vanilla, picture=picture)

        if special:
            spec = dict(special)
            pixels = visual.special(spec, image)
            if picture.accept('special', pixels, image.local.values()):
                if _kind(spec['type']) == 'player_head':
                    picture.dynamic.add('player_skin')
                return picture
            picture.reasons.add('special_unavailable')

        colors = []
        for encoded in tints:
            spec = dict(encoded)
            colors.append(visual.tint(spec, image))
            kind = _kind(spec.get('type'))
            if kind in ('custom_model_data', 'dye', 'potion', 'map_color', 'firework'):
                picture.dynamic.add(kind+'_color')
        picture.tints = colors

        materials = {}

        def material(face):
            # Vanilla heavy_core uses the bare local texture key "all".
            key = face['texture']
            pixels = image('#'+key if key in textures else key)
            materials[key] = pixels
            if not pixels:
                picture.reasons.add('missing_face_texture')
                return None
            index = face.get('tintindex')
            color = colors[index] if type(index) is int and 0 <= index < len(colors) else visual.WHITE
            return pixels, color

        if model.get('elements'):
            adjustments = picture.adjustments if 'server' in picture.models.values() else None
            pixels = visual.geometry(model['elements'], model.get('gui'), model.get('gui_light'),
                                     material, adjustments)
            if picture.accept('elements', pixels, materials.values()):
                return picture
            picture.reasons.add('empty_geometry')

        layers = []
        inputs = []
        for index in range(16):
            key = 'layer'+str(index)
            if key not in textures:
                continue
            pixels = image('#'+key)
            inputs.append(pixels)
            if not pixels:
                picture.reasons.add('missing_layer')
                continue
            color = colors[index] if index < len(colors) else visual.WHITE
            layers.append(visual.flat(pixels, color))
        if layers:
            if picture.accept('layers', visual.composite(layers), inputs):
                if not picture.transparent:
                    picture.rgba = visual.transform_layer(picture.rgba, model.get('gui'))
                return picture
            picture.reasons.add('empty_projection')

        # Only use a material preview when the actual GUI model could not be
        # rendered. A particle texture is never preferred over a visible face.
        for key in ('all', 'front', 'side', 'top', 'texture', '0', 'particle'):
            if key not in textures:
                continue
            pixels = image('#'+key)
            if pixels:
                rgba = visual.flat(pixels, colors[0] if colors else visual.WHITE)
                if picture.accept('material', rgba, [pixels]):
                    picture.reasons.add('particle_only' if key == 'particle' else 'flat_material')
                    return picture
        return picture

    def render(self, node, vanilla=False):
        special = _kind(node.get('type')) == 'special'
        ref = resource(node.get('base' if special else 'model'))
        spec = node.get('model') if special else None
        tints = _list(node.get('tints'))[:16]
        picture = self.draw(ref, tuple(_spec(t) for t in tints), vanilla, _spec(spec))
        if not vanilla and not picture.valid() and ref:
            original = self.draw(ref, tuple(_spec(t) for t in tints), True, _spec(spec))
            if original.valid():
                result = Picture()
                result.merge(original)
                result.rgba, result.method = original.rgba, original.method
                result.reasons.add('vanilla_model')
                return result
        return picture

    def direct(self, ref):
        picture = Picture()
        pixels, source = self.image(ref)
        if pixels:
            picture.textures[ref] = source
            picture.accept('direct', visual.flat(pixels), [pixels])
            picture.reasons.add('direct_texture')
        return picture


def _spec(data):
    """Hashable, visual-only subset for the renderer cache."""
    if not isinstance(data, dict):
        return ()
    fields = []
    for key in ('type', 'kind', 'color', 'texture', 'default', 'value', 'temperature', 'downfall'):
        value = data.get(key)
        if type(value) in (float, int) or isinstance(value, str) and len(value) <= 240:
            fields.append((key, value))
        elif isinstance(value, list) and len(value) == 3 and all(map(visual.number, value)):
            fields.append((key, tuple(value)))
    return tuple(fields)


_EMPTY = ('empty',)
_DYNAMIC = {'block_state', 'trim_material', 'local_time', 'broken', 'using_item', 'has_component',
            'charge_type', 'fishing_rod/cast', 'time', 'compass', 'bundle/has_selected_item',
            'use_cycle', 'use_duration', 'crossbow/pull', 'context_dimension', 'damage', 'count'}


class Selector:
    """Reduce item definitions to the native float/string lookup, without
    taking a random case as the default. The GUI and the inactive state are
    the fixed context of the inventory atlas.
    """
    def __init__(self, sources, node, vanilla=False):
        self.sources = sources
        self.vanilla = vanilla
        self.dynamic = set()
        self.reasons = set()
        self.rendered = set()
        self.budget = 16384
        self.root = self._compile(node, 0, True)
        self.numbers, self.tags = set(), set()
        self._bounds(self.root, -math.inf, math.inf)
        self._options(self.root)

    def _compile(self, node, depth, legacy):
        if not isinstance(node, dict):
            return _EMPTY
        if depth >= 24 or self.budget <= 0:
            self.reasons.add('selector_limit')
            return _EMPTY
        self.budget -= 1
        kind = _kind(node.get('type'))
        prop = _kind(node.get('property'))
        if not kind:
            kind = ('range_dispatch' if 'entries' in node else 'select' if 'cases' in node else
                    'condition' if 'on_false' in node else 'composite' if 'models' in node else 'model')
        if kind == 'composite':
            children = _list(node.get('models'))
            if len(children) > 32:
                self.reasons.add('composite_limit')
            return ('composite', [self._compile(n, depth+1, legacy) for n in children[:32]])
        if kind == 'special':
            return 'leaf', node
        if kind == 'model' and resource(node.get('model')):
            leaf = ('leaf', node)
            if legacy:
                model = self.sources.model(resource(node['model']), self.vanilla)
                # Older overrides with a single numeric predicate. Do not
                # supersede the modern item definition or flatten cast/charge.
                ranges = {}
                for override in _list(model.get('overrides')):
                    if not isinstance(override, dict):
                        continue
                    predicates = override.get('predicate')
                    if not isinstance(predicates, dict) or set(predicates) != {'custom_model_data'}:
                        continue
                    cut = _threshold(predicates['custom_model_data'], 1)
                    ref = resource(override.get('model'))
                    if cut is not None and ref:
                        if self.sources.compact:
                            self.budget -= 1
                            if self.budget < 0 or (len(ranges) >= SELECTOR_LIMIT and cut not in ranges):
                                raise SelectorLimit('too many legacy icon selectors')
                            ranges[cut] = ('leaf', dict(model=ref, tints=node.get('tints')))
                        else:
                            ranges[cut] = ('leaf', dict(node, model=ref))
                if ranges:
                    return 'range', sorted(ranges), ranges, leaf
            return leaf
        if kind in ('empty', 'bundle/selected_item'):
            return _EMPTY

        fallback = node.get('fallback', node.get('base'))
        if isinstance(fallback, str):
            fallback = {'model': fallback}
        if prop in _DYNAMIC:
            self.dynamic.add(prop)
        if kind == 'condition':
            if prop == 'custom_model_data':
                self.dynamic.add('custom_model_data_flag')
            if prop == 'has_component' and _kind(node.get('component')) == 'dyed_color':
                self.dynamic.add('dyed_color')
            return self._compile(node.get('on_false', fallback), depth+1, legacy)
        if prop == 'custom_model_data':
            base = self._compile(fallback, depth+1, False)
            if type(node.get('index', 0)) is not int or node.get('index', 0) != 0:
                self.dynamic.add('custom_model_data_index')
                return base
            if kind == 'range_dispatch':
                ranges = {}
                scale = node.get('scale', 1)
                for entry in _list(node.get('entries')):
                    if not isinstance(entry, dict):
                        continue
                    cut = _threshold(entry.get('threshold'), scale)
                    if cut is None:
                        self.reasons.add('invalid_numeric_selector')
                        continue
                    ranges[cut] = self._compile(entry.get('model'), depth+1, False)
                    if len(ranges) > SELECTOR_LIMIT:
                        raise SelectorLimit('too many numeric icon selectors')
                if ranges:
                    return 'range', sorted(ranges), ranges, base
            if kind == 'select':
                cases = {}
                for entry in _list(node.get('cases')):
                    if not isinstance(entry, dict):
                        continue
                    plan = self._compile(entry.get('model'), depth+1, False)
                    labels = entry.get('when')
                    for label in (labels if isinstance(labels, list) else [labels]):
                        try:
                            if not isinstance(label, str) or not 0 < len(label.encode('utf8')) <= 240:
                                self.reasons.add('invalid_option')
                                continue
                            cases.setdefault(hash_key(label), plan)
                        except UnicodeError:
                            self.reasons.add('invalid_option')
                        if len(cases) > SELECTOR_LIMIT:
                            raise SelectorLimit('too many string icon selectors')
                if cases:
                    return 'select', cases, base
            return base
        if kind == 'select' and prop == 'display_context':
            for entry in _list(node.get('cases')):
                if isinstance(entry, dict):
                    labels = entry.get('when')
                    labels = labels if isinstance(labels, list) else [labels]
                    if any(name in ('gui', 'minecraft:gui') for name in labels):
                        return self._compile(entry.get('model'), depth+1, legacy)
        if kind == 'range_dispatch' and prop in ('time', 'compass', 'damage', 'count'):
            # Without live state, sample the definition at zero (one for
            # count). Unlike CMD, these are ordinary animated item models.
            at = 1 if prop == 'count' else 0
            selected = -math.inf
            for entry in _list(node.get('entries')):
                if not isinstance(entry, dict):
                    continue
                cut = _threshold(entry.get('threshold'), node.get('scale', 1))
                if cut is not None and selected <= cut <= at:
                    selected, fallback = cut, entry.get('model')
        return self._compile(fallback, depth+1, legacy)

    def _bounds(self, plan, low, high):
        """A nested fallback is reachable only below its parent's first cut."""
        if plan[0] == 'range':
            _, cuts, table, fallback = plan
            if low < cuts[0]:
                self._bounds(fallback, low, min(high, cuts[0]))
            for n, cut in enumerate(cuts):
                end = min(high, cuts[n+1]) if n+1 < len(cuts) else high
                if cut < high and end > low:
                    if cut >= low:
                        self.numbers.add(cut)
                    self._bounds(table[cut], max(cut, low), end)
        elif plan[0] == 'select':
            self._bounds(plan[-1], low, high)
        elif plan[0] == 'composite':
            for layer in plan[1]:
                self._bounds(layer, low, high)

    def _options(self, plan):
        if plan[0] == 'select':
            self.tags.update(plan[1])
            self._options(plan[-1])
        elif plan[0] == 'range':
            self._options(plan[-1])
        elif plan[0] == 'composite':
            for layer in plan[1]:
                self._options(layer)

    def draw(self, value=None, tag=0, plan=None):
        if plan is None:
            plan = self.root
        while True:
            kind = plan[0]
            if kind == 'leaf':
                self.rendered.add(id(plan[1]))
                return self.sources.render(plan[1], self.vanilla)
            if kind == 'select':
                plan = plan[1].get(tag, plan[-1])
            elif kind == 'range':
                _, cuts, choices, fallback = plan
                n = bisect_right(cuts, value) if value is not None else 0
                plan = choices[cuts[n-1]] if n else fallback
            elif kind == 'composite':
                result = Picture()
                layers = []
                for child in plan[1]:
                    part = self.draw(value, tag, child)
                    result.merge(part)
                    if part.valid():
                        layers.append(part.rgba)
                    elif child != _EMPTY:
                        result.reasons.add('missing_composite_layer')
                result.method = 'composite'
                result.rgba = visual.composite(layers)
                return result
            else:
                return Picture()

    def alternatives(self, node):
        """Inspect inactive component/animation branches without emitting
        invented native keys or confusing them with selectable CMD entries.
        No predicates, option strings, or other descriptive data are copied.
        """
        stack = [(node, 0)]
        alternate = []
        count = 0
        while stack:
            current, depth = stack.pop()
            if not isinstance(current, dict) or depth >= 24:
                continue
            kind = _kind(current.get('type'))
            if kind in ('model', 'special') or not kind and isinstance(current.get('model'), str):
                count += 1
                if id(current) not in self.rendered:
                    picture = self.sources.render(current, self.vanilla)
                    alternate.append(dict(picture.metadata(), present=picture.valid()))
                continue
            for name in ('on_true', 'on_false', 'fallback'):
                if isinstance(current.get(name), dict):
                    stack.append((current[name], depth+1))
            for name in ('entries', 'cases', 'models'):
                for child in _list(current.get(name)):
                    if isinstance(child, dict):
                        stack.append((child if name == 'models' else child.get('model'), depth+1))
                    if len(stack)+count > 16384:
                        raise ValueError('too many visual branches')
        return count, alternate



def _registry(registry):
    rows = json.loads(Path(registry).read_bytes())
    if isinstance(rows, dict):  # official registries.json or minecraft-data/items.json
        entries = rows['minecraft:item']['entries']
        rows = [{'name': k.split(':', 1)[-1], 'id': v['protocol_id']} for k, v in entries.items()]
    by_name = {entry['name']: entry['id'] for entry in rows}
    if (len(rows) != 1505 or set(by_name.values()) != set(range(1505)) or
            by_name.get('compass') != 1034 or by_name.get('slime_ball') != 1030 or
            any(type(idx) is not int or resource(name) != 'minecraft:'+name
                for name, idx in by_name.items())):
        raise ValueError('expected the P4 protocol 774 item registry')
    return by_name


def _base(sources, full, selector, origin):
    """Prefer a declared GUI fallback, then the canonical model for this
    item. Neither a missing base nor an invalid branch may pick a CMD case.
    """
    result = selector.draw()
    if result.valid():
        return result, set() if origin else {'named_model'}
    reasons = set(result.reasons)
    if origin == 'server':
        original, _ = sources.document('items', full, True)
        if original:
            stock = Selector(sources, original['model'])
            candidate = stock.draw()
            if candidate.valid():
                return candidate, reasons | {'vanilla_definition'}
    namespace, name = full.split(':')
    for prefix in ('item/', 'block/'):
        ref = namespace+':'+prefix+name
        candidate = sources.render({'model': ref})
        if candidate.valid():
            return candidate, reasons | {'named_model'}
        candidate = sources.direct(ref)
        if candidate.valid():
            return candidate, reasons
    return result, reasons | {'no_visible_default'}


def _write(records, out, meshes=None, *, compact=False):
    if not records:
        return
    order = sorted(records)
    # Stream both payloads in the same order. Keep only the deduplicated HD
    # tiles and their uint16 indices while calculating the two checksums.
    unique, indices, base_crc = {}, bytearray(), 0
    with (out/'icons.ai1').open('wb') as stream:
        stream.write(bytes(12))
        for row in order:
            key, kind, tag, value = row
            small, hd = records[row]
            data = ENTRY.pack(key, tag, value, kind, small)
            stream.write(data)
            base_crc = zlib.crc32(data, base_crc)
            indices.extend(struct.pack('<H', unique.setdefault(hd, len(unique))))
        stream.seek(0)
        stream.write(struct.pack('<4sHHI', b'AIC1', 774, len(order), base_crc))
    with (out/'icons.hd1').open('wb') as stream:
        stream.write(bytes(16))
        stream.write(indices)
        crc = zlib.crc32(indices)
        for hd in unique:
            stream.write(hd)
            crc = zlib.crc32(hd, crc)
        stream.seek(0)
        stream.write(struct.pack('<4sHHII', b'AHD1', 774, len(order), base_crc, crc))
    if compact:
        records.clear()
    del unique
    if meshes is not None:
        meshes.write(order, base_crc, out)


def _groups(groups):
    return sorted(sorted(names) for names in groups.values() if len(names) > 1)


def _private_references(audit, sources, by_name):
    """Keep public registry/vanilla names, never export private resource keys.

    Local item-model references use the same opaque tag as the native table.
    Only visit visual metadata, never the original item/model JSON objects.
    """
    public = {'minecraft:'+name for name in by_name}
    for _, members, origin in sources.archives:
        if origin == 'vanilla':
            for path in members:
                match = re.fullmatch(r'assets/minecraft/(?:models/(.+)\.json|textures/(.+)\.png)', path)
                if match:
                    public.add('minecraft:'+(match[1] or match[2]))

    @lru_cache(maxsize=16384)
    def label(value):
        if (':' in value and value not in public) or value.startswith('assets/'):
            return '@%016x' % hash_key(value)
        return value

    def replace(value):
        if isinstance(value, dict):
            for key in list(value):
                ref = label(key)
                child = replace(value[key])
                if ref != key:
                    del value[key]
                value[ref] = child
        elif isinstance(value, (tuple, list)):
            return [replace(item) for item in value]
        elif isinstance(value, str):
            return label(value)
        return value
    replace(audit)


def _build(sources, by_name, out, meshes=None):
    defs = {'minecraft:'+name: idx for name, idx in by_name.items() if idx}
    for _, members, origin in sources.archives:
        if origin != 'server':
            continue
        for path in members:
            match = re.fullmatch(r'assets/([^/]+)/items/(.+)\.json', path)
            if match:
                full = resource(':'.join(match.groups()))
                if full and full != 'minecraft:air':
                    defs.setdefault(full, 0)

    records = {}
    audit = {'protocol': 774, 'version': 1, 'items': {}, 'item_models': {}}
    low_groups, hd_groups, model_groups, shared = (defaultdict(list) for _ in range(4))
    variant_groups, variant_textures = defaultdict(list), defaultdict(list)
    used = set()
    stats = Counter()

    def account(picture):
        used.update(name for name, origin in picture.textures.items() if origin == 'server')

    empty = next(name for name, idx in by_name.items() if idx == 0)
    audit['items'][empty] = dict(id=0, definition=None, method='empty', present=False,
                                transparent=False, transparent_variant_count=0,
                                models={}, model=None, textures={}, server_override=False, server_visual=False,
                                adjustments=[], missing_textures=[], resolved_variant_count=0,
                                model_leaves=0, alternatives=[], tints=[],
                                variant_count=0, selector_count=0, fallback=False, reasons=['air'],
                                dynamic=[], variants=[])

    def put(keys, tile, kind=0, tag=0, value=0.0, picture=None):
        if not tile:
            return
        for key in keys:
            if len(records) >= LIMIT and (key, kind, tag, value) not in records:
                raise IconLimit('too many icon entries')
            records[key, kind, tag, value] = tile
            if picture and meshes is not None:
                meshes.select((key, kind, tag, value), picture)

    for full, idx in sorted(defs.items()):
        namespace, name = full.split(':')
        definition, origin = sources.document('items', full)
        node = definition.get('model', {'model': namespace+':item/'+name})
        selector = Selector(sources, node)
        picture, reasons = _base(sources, full, selector, origin)
        reasons.update(selector.reasons)
        if ('server', asset('items', full)) in sources.bad:
            reasons.add('invalid_server_definition')
        base = tiles(picture.rgba)
        if base and picture.method in ('material', 'direct') and name.endswith(
                ('_button', '_slab', '_stairs', '_pressure_plate')):
            small = silhouette(base[0], name)
            if small != base[0]:
                texels = struct.unpack('<64H', small)
                base = small, struct.pack('<256H', *(texels[(y//2)*8+x//2]
                                                      for y in range(16) for x in range(16)))
        keys = [hash_key(full)] + ([idx] if idx else [])
        put(keys, base, picture=picture)
        if base:
            account(picture)

        if sources.compact:
            if idx:
                stats['transparent_icons'] += picture.transparent
            else:
                stats['missing_models' if not base else
                      'transparent_models' if picture.transparent else 'visible_models'] += 1
            stats['server_definitions'] += origin == 'server'
        else:
            row = picture.metadata()
            row.update(definition=origin, present=bool(base), variants=[],
                       server_override=origin == 'server' or row['server_visual'],
                       dynamic=sorted(selector.dynamic | picture.dynamic),
                       selector_count=len(selector.numbers)+len(selector.tags))
            row['reasons'] = sorted(set(row['reasons']) | reasons)
            row['fallback'] = bool(row['reasons'])
            if idx:
                row['id'] = idx
                audit['items'][name] = row
                if base:
                    low_groups[base[0]].append(name)
                    hd_groups[base[1]].append(name)
                    for ref in picture.textures:
                        shared[ref].append(name)
            else:
                audit['item_models'][full] = row
                if base:
                    model_groups[base[1]].append(full)
        for kind, options in ((1, selector.numbers), (2, selector.tags)):
            for option in sorted(options):
                value, tag = (option, 0) if kind == 1 else (0., option)
                part = selector.draw(value if kind == 1 else None, tag)
                tile = tiles(part.rgba)
                resolved = bool(tile)
                if not tile:
                    stats['missing_variants'] += 1
                    # Reset a broken interval to the proper base instead of
                    # letting the previous unrelated threshold bleed into it.
                    tile = base
                else:
                    stats['transparent_variants'] += int(part.transparent)
                    stats['visible_variants'] += not part.transparent
                    account(part)
                if not sources.compact:
                    info = part.metadata()
                    info.update(resolved=resolved, present=bool(tile),
                                kind='number' if kind == 1 else 'string')
                    if kind == 1:
                        info['threshold'] = value
                    if resolved:
                        index = (full, len(row['variants']))
                        variant_groups[tile[1]].append(index)
                        for ref in part.textures:
                            variant_textures[ref].append(index)
                    else:
                        info['fallback'] = True
                        info['reasons'] = sorted(part.reasons | {'missing_variant'})
                        info['fallback_to'] = 'base' if base else 'unavailable'
                    row['variants'].append(info)
                    stats['variant_fallbacks'] += info['fallback']
                if tile:
                    put(keys, tile, kind, tag, value, part if resolved else picture)
                    stats['variants'] += 1
                    stats['numeric' if kind == 1 else 'string'] += 1
        if sources.compact:
            continue
        row['variant_count'] = sum(v['present'] for v in row['variants'])
        row['resolved_variant_count'] = sum(v['resolved'] for v in row['variants'])
        row['transparent_variant_count'] = sum(v['transparent'] for v in row['variants'])
        row['model_leaves'], row['alternatives'] = selector.alternatives(node) if origin else (0, [])
        if origin == 'server':
            stats['server_leaves'] += row['model_leaves']
            stats['server_alternatives'] += len(row['alternatives'])
        stats['missing_alternatives'] += sum(not p['present'] for p in row['alternatives'])
    for index, ref in enumerate(CRAFTING):
        face = sources.direct('minecraft:block/'+ref)
        account(face)
        put([1505+index], tiles(face.rgba))

    if not sources.compact:
        audit['item_images'] = sources.audit_images()
    if meshes is not None:
        meshes.add_aliases(sources, records, put, LIMIT)
    icons = sum(key < 1505 and kind == 0 for key, kind, _, _ in records)
    if sources.compact:
        summary = {k: stats[k] for k in ('variants', 'transparent_icons', 'visible_models',
                   'missing_models', 'transparent_models', 'visible_variants', 'transparent_variants',
                   'missing_variants', 'server_definitions', 'numeric', 'string')}
        summary.update(icons=icons, missing_icons=len(by_name)-1-icons, server_sprites=len(used),
                       records=len(records), invalid_visuals=len(sources.bad))
        sources.close()
        defs.clear()
        used.clear()
        _write(records, out, meshes, compact=True)
        return summary
    _write(records, out, meshes)
    rows = audit['item_models'].values()
    summary = dict(icons=icons, variants=stats['variants'], server_sprites=len(used), records=len(records),
                   transparent_icons=sum(v['transparent'] for v in audit['items'].values()),
                   missing_icons=len(by_name)-1-icons,
                   visible_models=sum(v['present'] and not v['transparent'] for v in rows),
                   transparent_models=sum(v['transparent'] for v in rows),
                   missing_models=sum(not v['present'] for v in rows),
                   visible_variants=sum(v['resolved_variant_count']-v['transparent_variant_count']
                                        for group in (audit['items'], audit['item_models']) for v in group.values()),
                   transparent_variants=stats['transparent_variants'], missing_variants=stats['missing_variants'])
    audit.update(
        summary=dict(summary, registry_size=len(by_name), unique_16=len(hd_groups), unique_8=len(low_groups),
                     model_count=len(audit['item_models']),
                     model_icons=sum(len(names) for names in model_groups.values()),
                     numeric_variants=stats['numeric'], string_variants=stats['string'],
                     variant_fallbacks=stats['variant_fallbacks'],
                     server_leaves=stats['server_leaves'], server_alternatives=stats['server_alternatives'],
                     missing_alternatives=stats['missing_alternatives'],
                     server_overrides=sum(v['server_override'] for v in audit['items'].values())),
        shared_textures={ref: sorted(names) for ref, names in shared.items() if len(names) > 1},
        shared_icons_16=_groups(hd_groups), shared_icons_8=_groups(low_groups),
        shared_variant_icons=_groups(variant_groups),
        shared_variant_textures={k: v for k, v in variant_textures.items() if len(v) > 1},
        shared_item_models=_groups(model_groups), static_frames=sources.frames,
        normalized_png=sources.normalized, invalid_visuals=sorted(sources.bad))
    # Never include pack text, raw selector options, NBT or local paths.
    _private_references(audit, sources, by_name)
    with open(out/'items.audit.json', 'w', encoding='utf8',
              opener=lambda path, flags: os.open(path, flags, 0o600)) as stream:
        os.fchmod(stream.fileno(), 0o600)
        json.dump(audit, stream, sort_keys=True, separators=(',', ':'), allow_nan=False)
        stream.write('\n')
    return summary


def build(archives, registry, out, meshes=None, *, compact=False):
    by_name = _registry(registry)
    sources = Sources(archives, compact=compact)
    try:
        return _build(sources, by_name, Path(out), meshes)
    finally:
        sources.close()
