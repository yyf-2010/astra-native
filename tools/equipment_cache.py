"""Bake the local 774 equipment layers for preview actors.

AGE1 contains sorted item/asset lookups, part metadata, native LayerParts and
sparse per-texel dye coefficients. The registry digest binds the 30 default
equipment mappings. A CRC covers that header and all four payload sections.
No identifier strings, user profiles or pack text are copied to either file.
"""

from collections import Counter, defaultdict
from functools import lru_cache
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import zipfile
import zlib

from tools.item_cache import _registry, asset, hash_key, resource
from tools.item_visuals import composite, frame


HEADER = struct.Struct('<4sHH5I32sI')
ENTRY = struct.Struct('<QIHBBff')
META = struct.Struct('<IHBB')
PART = struct.Struct('<18fI384H')
DYE = struct.Struct('<H6B')
MAX_BYTES = 16 << 20
MAX_ENTRIES, MAX_PARTS = 4096, 8192
# SHA-256 over the sorted <item ID, slot, icon_tag(asset,true)> tuples below,
# independently checked against reports/items.json's equippable components.
REGISTRY_SHA = bytes.fromhex('23cb306385f4163f038a14ef678f354474a684345201f86a1514ed2a698eeec0')
BAD_ASSET = (ValueError, RecursionError, EOFError, OSError, zipfile.BadZipFile, zlib.error)
KINDS = ('humanoid', 'humanoid_leggings', 'wings')
DEFINITION = re.compile(r'assets/([a-z0-9_.-]+)/equipment/([a-z0-9_./-]+)\.json')
TEXTURE = re.compile(r'assets/[a-z0-9_.-]+/textures/entity/equipment/[a-z0-9_./-]+\.png')


def _defaults(registry):
    ids = _registry(registry)
    rows = []
    for mat in ('leather', 'copper', 'chainmail', 'iron', 'diamond', 'golden', 'netherite'):
        for slot, part in enumerate(('boots', 'leggings', 'chestplate', 'helmet'), 2):
            rows.append((mat+'_'+part, slot, 'gold' if mat == 'golden' else mat))
    rows.extend((('elytra', 4, 'elytra'), ('turtle_helmet', 5, 'turtle_scute')))
    result = sorted((ids.get(name, 0), slot, hash_key('minecraft:'+key)) for name, slot, key in rows)
    binding = b''.join(struct.pack('<HBQ', *row) for row in result)
    if hashlib.sha256(binding).digest() != REGISTRY_SHA:
        raise ValueError('unexpected 774 equipment item registry')
    return result


def _layer(node, kind):
    if not isinstance(node, dict):
        raise ValueError('equipment layer')
    ref = resource(node.get('texture'))
    player = node.get('use_player_texture', False)
    if not ref or type(player) is not bool:
        raise ValueError('equipment texture')
    dyeable = 'dyeable' in node
    color = 0xffffff
    if dyeable:
        spec = node['dyeable']
        if not isinstance(spec, dict):
            raise ValueError('equipment dye')
        # A dyeable layer without an undyed color is visible only when dyed.
        color = spec.get('color_when_undyed')
        if color is not None:
            if type(color) is not int or not -(1 << 31) <= color < 1 << 32:
                raise ValueError('equipment color')
            color &= 0xffffff
    return asset('textures/entity/equipment/'+kind, ref, '.png'), dyeable, color, player


class Sources:
    """Retain resource identifiers only during this offline build."""
    def __init__(self, archives, *, compact=False):
        self.compact = compact
        self.archives = sorted(archives, key=lambda row: not row[1])
        self.definitions = defaultdict(list)
        self.server_png = set()
        self.used = set()
        self.referenced = set()
        self.warnings = Counter()
        self.stats = Counter()
        self.image = lru_cache(maxsize=2 if compact else 12)(self._image)
        for archive, custom in self.archives:
            for path in sorted(archive.members):
                match = DEFINITION.fullmatch(path)
                if match:
                    key = resource(match[1]+':'+match[2])
                    if key:
                        self.definitions[key].append((archive, custom, path))
                        self.stats['server_definitions' if custom else 'vanilla_definitions'] += 1
                elif custom and TEXTURE.fullmatch(path):
                    self.server_png.add(path)

    def _image(self, path, humanoid):
        for archive, custom in self.archives:
            if path not in archive.members:
                continue
            try:
                # Whole UV sheets, including elytra. Never interpret as strips.
                image, plan = frame(archive.read(path), sprite=False, pack=custom)
                w, h, _ = image
                if humanoid and (w != 2*h or w % 64 or w > 512):
                    raise ValueError('equipment sheet layout')
                if plan and plan.get('normalization'):
                    self.warnings['normalized_png'] += 1
                return image, custom
            except BAD_ASSET:
                self.warnings['invalid_png'] += 1
        return None, False

    def _recipe(self, kind, seq):
        if not isinstance(seq, list) or not 0 < len(seq) <= 16:
            return [], 1
        result = []
        missing = 0
        for node in seq:
            try:
                path, dyeable, color, player = _layer(node, kind)
                self.referenced.add(path)
                image, custom = self.image(path, kind in KINDS)
                if image is None:
                    raise ValueError('equipment sheet missing')
            except BAD_ASSET:
                missing += 1
                continue
            if self.compact:
                if kind not in KINDS:
                    image = None  # counted only, never sampled by AGE1
                elif image[0]*image[0]*2*len(seq) > 4 << 20:
                    # _sheets expands every layer to the largest resolution,
                    # including the two endpoint planes for dyeable layers.
                    raise ValueError('equipment layer budget')
            result.append((image, dyeable, color, player, path, custom))
        return result, missing

    def layers(self, key):
        resolved = {}
        failed = {}
        retry = False
        for archive, custom, path in self.definitions[key]:
            try:
                root = json.loads(archive.read(path))
                node = root.get('layers') if isinstance(root, dict) else None
                if not isinstance(node, dict) or not 0 < len(node) <= 32:
                    raise ValueError('equipment definition')
            except BAD_ASSET:
                self.warnings['invalid_definition'] += 1
                continue
            for name, seq in node.items():
                kind = name.removeprefix('minecraft:')
                if not re.fullmatch('[a-z0-9_-]+', kind):
                    self.warnings['invalid_kind'] += 1
                    continue
                # A pack replaces a definition. Only retry explicitly broken
                # recipes, never reintroduce absent layers from a lower pack.
                if (retry or kind in resolved) and kind not in failed:
                    continue
                recipe, missing = self._recipe(kind, seq)
                if missing:
                    # Keep the usable parts of a custom stack when there is
                    # no complete lower-priority replacement for this kind.
                    self.warnings['unresolved_layer'] += missing
                    failed.setdefault(kind, missing)
                    if recipe and kind not in resolved:
                        resolved[kind] = recipe, custom
                        failed[kind] = missing
                    continue
                if kind in failed:
                    self.warnings['layer_fallback'] += 1
                    del failed[kind]
                resolved[kind] = recipe, custom
            if not failed:
                break
            retry = True
        return resolved, failed


# GearPart order in preview_gear.hpp. The native draw_layer frame is in units
# of actor height, with +X toward the actor's left and +Z toward the face.
HEAD, BODY, LEFT_ARM, RIGHT_ARM, LEFT_LEG, RIGHT_LEG, LEFT_WING, RIGHT_WING = range(8)
UNIT = ((1., 0., 0.), (0., 1., 0.), (0., 0., 1.))
ARM = (40, 16, 4, 12, 4)
LEG = (0, 16, 4, 12, 4)
TORSO = (16, 16, 8, 12, 4)


def _shapes(kind):
    """slot, bone, UV net, center, half extents, pivot, axes, mirrored X."""
    if kind == 'wings':
        pitch = math.radians(15)
        c, s = math.cos(pitch), math.sin(pitch)
        for sign, role in ((1, LEFT_WING), (-1, RIGHT_WING)):
            # Tilt the tips away from the back and splay the two blades.
            axes = ((c, sign*s, 0.), (-sign*s*c, c*c, s), (sign*s*s, -c*s, c))
            pivot = (sign*.17, .735, -.161)
            center = tuple(x-.32*d for x, d in zip(pivot, axes[1]))
            yield (4, role, (22, 0, 10, 20, 2), center, (.162, .328, .044),
                   pivot, axes, sign < 0)
        return

    outer = kind == 'humanoid'
    if outer:
        for u, radius in ((0, .157), (32, .168)):
            head = (0., .87, 0.)
            yield (5, HEAD, (u, 0, 8, 8, 8), head, (radius,)*3, (0., .75, 0.), UNIT, False)
    # The inner layer's belt shares the torso UV net. Boots use the outer
    # leg net. The sheets themselves determine the actual visible lengths.
    extent = (.159, .210, .139) if outer else (.147, .200, .129)
    yield (4 if outer else 3, BODY, TORSO, (0., .545, 0.), extent, (0., .735, 0.), UNIT, False)
    for side, arm, leg in ((1, LEFT_ARM, LEFT_LEG), (-1, RIGHT_ARM, RIGHT_LEG)):
        if outer:
            yield (4, arm, ARM, (side*.187, .545, 0.), (.071, .206, .112),
                   (side*.17, .69, 0.), UNIT, side > 0)
        extent = (.094, .185, .119) if outer else (.082, .18, .109)
        yield (2 if outer else 3, leg, LEG, (side*.063, .181, 0.), extent,
               (side*.063, .36, 0.), UNIT, side > 0)


@lru_cache(maxsize=32)
def _faces(net, mirror):
    """P4 face order and U handedness, as in skin_assets.tiles()."""
    x, y, w, h, d = net
    faces = ((0, d, d, h), (w+d, d, d, h), (w+d, 0, w, d), (d, 0, w, d),
             (w+2*d, d, w, h), (d, d, w, h))
    out = []
    for side in range(6):
        src = side ^ int(mirror and side < 2)
        u, v, width, height = faces[src]
        flip = (src in (1, 4)) != (mirror and side >= 2)
        out.append((x+u, y+v, width, height, flip))
    return out


def _sheets(recipe):
    # Alpha composition is affine in the dye RGB. Composite before shrinking
    # UV patches, so thin fixed-color borders cover the dyed base precisely.
    width = max(image[0] for image, *_ in recipe)
    normal, black, white = [], [], []
    for (w, _, rgba), dyeable, color, *_ in recipe:
        if w != width:
            data = bytearray(width*width*2)
            for y in range(width//2):
                for x in range(width):
                    j = 4*((y*w//width)*w+x*w//width)
                    i = 4*(y*width+x)
                    data[i:i+4] = rgba[j:j+4]
            rgba = bytes(data)
        white.append(rgba)
        if not dyeable:
            normal.append(rgba)
            black.append(rgba)
            continue
        mask = bytearray(len(rgba))
        mask[3::4] = rgba[3::4]
        black.append(bytes(mask))
        if color is not None:
            tinted = bytearray(rgba)
            for ch, mul in enumerate(color.to_bytes(3, 'big')):
                tinted[ch::4] = bytes((n*mul+127)//255 for n in rgba[ch::4])
            normal.append(bytes(tinted))
    base = composite(normal) if normal else bytes(width*width*2)
    endpoints = (composite(black), composite(white)) if any(row[1] for row in recipe) else ()
    return width, (base, *endpoints)


@lru_cache(maxsize=48)
def _spans(length):
    # Integer overlap lengths in units of 1/8 source texel.
    ranges = []
    for i in range(8):
        a, b = length*i, length*(i+1)
        ranges.append(tuple((p, min(b, 8*p+8)-max(a, 8*p)) for p in range(a//8, (b+7)//8)))
    return ranges


def _sample(sheet, width, origin, cols, rows, area):
    r = g = b = alpha = 0
    for y, dy in rows:
        line = origin+width*y
        for x, dx in cols:
            pos = 4*(line+x)
            a = sheet[pos+3]*dx*dy
            alpha += a
            r += sheet[pos]*a
            g += sheet[pos+1]*a
            b += sheet[pos+2]*a
    if alpha < 64*area:
        return None
    return ((r+alpha//2)//alpha, (g+alpha//2)//alpha, (b+alpha//2)//alpha)


def _pixels(width, sheets, net, mirror):
    scale = width//64
    pixels = []
    patches = bytearray()
    for x, y, w, h, flip in _faces(net, mirror):
        origin = (width*y+x)*scale
        area = w*h*scale*scale
        columns = _spans(w*scale)
        if flip:
            columns = columns[::-1]
        for rows in _spans(h*scale):
            for cols in columns:
                value, *dyn = (_sample(sheet, width, origin, cols, rows, area) for sheet in sheets)
                color = 0
                if value:
                    r, g, b = value
                    color = max(1, ((r>>3)<<11) | ((g>>2)<<5) | (b>>3))
                if dyn and dyn[0] and (dyn[0] != dyn[1] or dyn[0] != value):
                    fixed, full = dyn
                    gain = tuple(b-a for a, b in zip(fixed, full))
                    patches.extend(DYE.pack(len(pixels), *fixed, *gain))
                pixels.append(color)
    return pixels, bytes(patches)


def _parts(kind, recipe):
    width, sheets = _sheets(recipe)
    for slot, role, net, center, extent, pivot, axes, mirror in _shapes(kind):
        pixels, dyes = _pixels(width, sheets, net, mirror)
        if not (any(pixels) or dyes):
            continue
        raw = PART.pack(*center, *extent, *axes[0], *axes[1], *axes[2], *pivot, role == HEAD, *pixels)
        # Bound rotations around each limb's own pivot, including stand poses.
        r = math.dist(center, pivot) + math.hypot(*extent)
        bounds = math.hypot(pivot[0], pivot[2])+r, abs(pivot[1]-.5)+r
        yield slot, (role, raw, dyes, bounds)


class Table:
    """Intern whole contiguous layers. Default item entries alias asset parts."""
    def __init__(self):
        self.layers = {}
        self.spans = {}
        self.parts = bytearray()
        self.meta = bytearray()
        self.patches = bytearray()

    def add(self, key, slot, pieces):
        if len(self.layers) >= MAX_ENTRIES or (key, slot) in self.layers:
            raise ValueError('equipment lookup count or key collision')
        if not 1 <= len(pieces) <= 8:
            raise ValueError('equipment part count')
        pieces = tuple(pieces)
        if pieces not in self.spans:
            first = len(self.meta)//META.size
            if first+len(pieces) > MAX_PARTS:
                raise ValueError('equipment part limit')
            radius = vertical = 0.
            for role, raw, dyes, bounds in pieces:
                self.meta.extend(META.pack(len(self.patches)//DYE.size, len(dyes)//DYE.size, role, 0))
                self.patches.extend(dyes)
                self.parts.extend(raw)
                radius, vertical = max(radius, bounds[0]), max(vertical, bounds[1])
            self.spans[pieces] = first, len(pieces), radius, vertical
        self.layers[key, slot] = self.spans[pieces]
        self.check_size()

    def check_size(self):
        size = (HEADER.size + ENTRY.size*len(self.layers) + len(self.meta) +
                len(self.parts) + len(self.patches))
        if size > MAX_BYTES:
            raise ValueError('equipment cache size limit')
        return size

    def write(self, stream, summary):
        size = self.check_size()
        index = bytearray()
        for (key, slot), (first, count, radius, vertical) in sorted(self.layers.items()):
            index.extend(ENTRY.pack(key, first, count, slot, 0, radius, vertical))
        nparts, ndyes = len(self.meta)//META.size, len(self.patches)//DYE.size
        header = HEADER.pack(b'AGE1', 774, ENTRY.size, len(self.layers), nparts, ndyes,
                             PART.size, size-HEADER.size, REGISTRY_SHA, 0)
        sections = index, self.meta, self.parts, self.patches
        crc = zlib.crc32(header[:-4])
        for section in sections:
            crc = zlib.crc32(section, crc)
        header = header[:-4] + struct.pack('<I', crc)
        digest = hashlib.sha256()
        for section in (header, *sections):
            stream.write(section)
            digest.update(section)
        summary.update(parts=nparts, records=len(self.layers), unique_layers=len(self.spans),
                       dye_texels=ndyes, bytes=size, crc32=crc, sha256=digest.hexdigest())


def _compile(source, defaults, table):
    stats = source.stats
    assets = {}
    kinds, slots = Counter(), Counter()
    tags = set()
    for name in sorted(source.definitions):
        tag = hash_key(name)
        if tag in tags:
            raise ValueError('equipment tag collision')
        tags.add(tag)
        layers, failed = source.layers(name)
        pieces = defaultdict(list)
        custom = False
        info = Counter()
        for kind, (recipe, defined_in_pack) in layers.items():
            active = kind in KINDS
            kinds[kind if active else 'other'] += 1
            custom |= defined_in_pack
            if active and defined_in_pack:
                stats['server_'+kind] += 1
            for _, dyed, when_undyed, player, path, from_pack in recipe:
                custom |= from_pack
                if from_pack:
                    source.used.add(path)
                info['layers'] += 1
                info['dyeable'] += dyed
                info['dye_only'] += dyed and when_undyed is None
                info['player_texture_fallback'] += player
                info['server_textures'] += from_pack
                stats['server_dyeable'] += bool(dyed and (from_pack or defined_in_pack))
                stats['wearable_dyeable'] += bool(dyed and active)
                if not active:
                    info['non_humanoid_layers'] += 1
            if active:
                for slot, part in _parts(kind, recipe):
                    pieces[slot].append(part)
        for slot, group in pieces.items():
            table.add(tag, slot, group)
            slots[slot] += 1
        info['missing_layers'] = sum(failed.values())
        stats.update(info)
        stats['missing_assets'] += bool(failed or not layers)
        stats['compiled_assets'] += bool(pieces)
        stats['server_assets'] += bool(pieces and custom)
        stats['server_slots'] += len(pieces) if custom else 0
        stats['other_assets'] += bool(layers and not any(k in KINDS for k in layers))
        stats['empty_assets'] += bool(not pieces and any(k in KINDS for k in layers))
        if source.compact:
            continue
        assets[f'{tag:016x}'] = dict(info, server=custom, kinds=sorted(k for k in layers if k in KINDS),
                                    parts={str(s): len(group) for s, group in pieces.items()})
    aliases = {}
    for item, slot, tag in defaults:
        layer = table.layers.get((tag, slot))
        if layer:
            table.layers[item, slot] = layer
            aliases[str(item)] = [slot, f'{tag:016x}']
    if len(table.layers) > MAX_ENTRIES:
        raise ValueError('equipment lookup limit')
    orphans = Counter()
    for path in source.server_png-source.referenced:
        kind = path.split('/')[5]
        orphans[kind if kind in KINDS else 'other'] += 1
    stats.update({'definitions': len(source.definitions), 'default_items': len(aliases),
                  'missing_defaults': len(defaults)-len(aliases),
                  'server_png': len(source.server_png), 'server_png_used': len(source.used),
                  'server_png_unreferenced': sum(orphans.values()),
                  'textures_referenced': len(source.referenced), 'asset_slots': sum(slots.values())})
    summary = {key: stats[key] for key in (
        'definitions', 'server_definitions', 'vanilla_definitions', 'compiled_assets', 'server_assets',
        'other_assets', 'empty_assets', 'missing_assets', 'layers', 'non_humanoid_layers',
        'server_humanoid', 'server_humanoid_leggings', 'server_wings', 'server_slots',
        'dyeable', 'server_dyeable', 'wearable_dyeable', 'dye_only', 'missing_layers',
        'player_texture_fallback', 'server_png',
        'server_png_used', 'server_png_unreferenced', 'textures_referenced',
        'asset_slots', 'default_items', 'missing_defaults')}
    return dict(format='AGE1', protocol=774, registry_sha256=REGISTRY_SHA.hex(),
                summary=summary, assets=assets, defaults=aliases, kinds=dict(kinds),
                unreferenced_server_textures=dict(orphans),
                slots={str(k): v for k, v in slots.items()}, warnings=dict(source.warnings))


def _private(path):
    return os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'wb')


def build(archives, registry, out, *, compact=False):
    """Build a private, optional component from asset_cache.Sources.archives."""
    defaults = _defaults(registry)
    source = Sources(archives, compact=compact)
    table = Table()
    try:
        audit = _compile(source, defaults, table)
    finally:
        source.image.cache_clear()
        source.archives = ()
        source.definitions.clear()
    out = Path(out)
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    created = []
    summary = audit['summary']
    try:
        if table.layers:
            target = out/'equipment.age1'
            with _private(target) as stream:
                created.append(target)
                table.write(stream, summary)
        else:
            summary.update(parts=0, records=0, unique_layers=0, dye_texels=0, bytes=0, crc32=0)
        if compact:
            return summary
        target = out/'equipment.audit.json'
        with _private(target) as stream:
            created.append(target)
            stream.write(json.dumps(audit, sort_keys=True, separators=(',', ':')).encode('ascii')+b'\n')
    except BaseException:
        for target in created:
            target.unlink(missing_ok=True)
        raise
    return summary
