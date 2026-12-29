"""Offline AOB1. Link 3-D item visuals to the exact AIC1 selector result.

Names are used only while compiling. Nothing is extracted by path and an
unreferenced pack model never changes a numeric world block state.
"""
from collections import Counter
from functools import lru_cache
import json
import math
import re
import struct
import zlib

from tools import block_cache as blocks
from tools import block_motion
from tools import item_cache as items

HEADER = struct.Struct('<4sHHIIII')
POSE = struct.Struct('<12f')
CONTEXTS = ('', 'thirdperson_lefthand', 'thirdperson_righthand',
            'firstperson_lefthand', 'firstperson_righthand',
            'head', 'gui', 'ground', 'fixed')
STRIDE = len(CONTEXTS)*POSE.size


def _pose(display, left):
    """Java model space in blocks, pivot at (8,8,8). Matrix columns, then T."""
    if not isinstance(display, dict):
        display = {}
    def read(name, limit, default=0):
        try:
            v = blocks._vector(display.get(name, [default]*3), 3)
        except blocks.Invalid:
            v = [default]*3
        return [max(-limit, min(limit, x)) for x in v]

    rot, offset, scale = read('rotation', 4096), read('translation', 80), read('scale', 4, 1)
    if left:
        rot[1], rot[2], offset[0] = -rot[1], -rot[2], -offset[0]
    x, y, z = map(math.radians, rot)
    a, b, c = map(math.cos, (x,y,z))
    d, e, f = map(math.sin, (x,y,z))
    columns = [(b*c, a*f+d*e*c, d*f-a*e*c), (-b*f, a*c-d*e*f, d*c+a*e*f), (e, -d*b, a*b)]
    return POSE.pack(*(n*r for n, col in zip(scale, columns) for r in col),
                     *(t/16 for t in offset))


def _profile(source, name):
    display = {}
    seen = set()
    for _ in range(32):
        if not name or name in seen:
            break
        seen.add(name)
        model = source.document(blocks._path('models', name))[0]
        if not model:
            break
        settings = model.get('display')
        if isinstance(settings, dict):
            for key in CONTEXTS[1:]:
                if isinstance(settings.get(key), dict):
                    display.setdefault(key, settings[key])
        name = items.resource(model.get('parent'))
    return b''.join(_pose(display.get(context, display.get(context.replace('lefthand', 'righthand'))),
                          'lefthand' in context) for context in CONTEXTS)


class MeshBuilder:
    def __init__(self, archives, *, compact=False):
        self.archives = archives
        self.compact = compact
        self.recipes = {}
        self.icons = {}
        self.base_crc = 0
        self.selections = []
        self.aliases = {}
        self.summary = {}

    def select(self, key, picture):
        colors = ()
        if picture.method in ('layers', 'elements', 'direct'):
            first = picture.textures if picture.method == 'direct' else picture.models
            if first:
                colors = tuple(r << 16 | g << 8 | b for r,g,b in picture.tints)
                self.icons[key] = (next(iter(first)), colors, picture.method,
                                   'vanilla_model' in picture.reasons)
        elif self.compact:
            # The compact path has no audit to classify static-only slots.
            self.icons[key] = ('', (), picture.method, False)
        # GUI projection can be blank at tick zero while a later animation
        # step has visible geometry. The mesh baker retains animated tiles
        # and still rejects a genuinely empty or transparent static model.
        if not picture.models or (picture.transparent and picture.method != 'elements'):
            self.recipes.pop(key, None)
            return
        self.recipes[key] = (next(iter(picture.models)), colors, picture.method == 'elements',
                             'vanilla_model' in picture.reasons)

    def add_aliases(self, sources, records, put, limit):
        # Some servers send a block model ID directly as an item model.
        # Resolve only that exact ID, only when no item definition owns it.
        models, textures = set(), set()
        for archive, members, origin in sources.archives:
            if origin != 'server':
                continue
            for path in members:
                m = re.fullmatch(r'assets/([^/]+)/models/(block/.+)\.json', path)
                t = re.fullmatch(r'assets/([^/]+)/textures/(block/.+)\.png', path)
                if m or t:
                    name = items.resource(':'.join((m or t).groups()))
                    if name:
                        (models if m else textures).add(name)
        occupied = {k[0] for k in records}
        for name in sorted(models | textures, key=lambda v: (v not in models, v)):
            key = items.hash_key(name)
            report = dict(model=name in models, texture=name in textures)
            if not self.compact:
                self.aliases['@%016x' % key] = report
            # In compact mode only a drawable alias consumes capacity. Let
            # put() fail explicitly rather than silently losing that alias.
            if key in occupied or (not self.compact and len(records) >= limit):
                report['status'] = 'existing' if key in occupied else 'capacity'
                continue
            picture = sources.render({'model': name}) if name in models else None
            if (not picture or not picture.valid()) and name in textures:
                picture = sources.direct(name)
            tile = items.tiles(picture.rgba)
            if not tile:
                report['status'] = 'unbound_template' if name in models else 'invalid'
                continue
            put([key], tile, picture=picture)
            report['status'] = picture.method
            occupied.add(key)
        if self.compact:
            self.summary['aliases'] = len(models | textures)

    def write(self, order, base_crc, out):
        self.base_crc = base_crc
        self.selections = [self.icons.get(key) for key in order]
        if self.compact:
            self.icons.clear()
            for index, (key, kind, _, _) in enumerate(order):
                if not kind and 1505 <= key < 1505+len(items.CRAFTING):
                    self.selections[index] = ('', (), 'auxiliary', False)
        source = blocks.Visuals(self.archives, compact=self.compact)
        vanilla = blocks.Visuals([entry for entry in self.archives if not entry[1]], compact=self.compact)
        tables = blocks.Tables()
        profiles, indices = {}, bytearray()
        stats, errors, shared = Counter(), {}, {}
        server_textures = set()
        rows = []

        @lru_cache(4 if self.compact else 256)
        def bake(ref, tints, original):
            stack = vanilla if original else source
            mesh = blocks.Mesh()
            try:
                textures, elements = stack.model(ref, mesh.trace)
                blocks._bake(mesh, stack, elements, textures, 0, 0, False, tints)
                if mesh.trace.errors:
                    return None, sorted(mesh.trace.errors)[0]
                if not mesh.quads or len(mesh.quads) > blocks.MAX_QUADS:
                    return None, 'mesh_size'
                return mesh, ''
            except blocks.Invalid as exc:
                return None, str(exc)

        profile = lru_cache(32 if self.compact else 256)(_profile)
        try:
            identity = _profile(source, None)
            for i, key in enumerate(order, 1):
                mesh, pose, note = None, identity, 'sprite'
                recipe = self.recipes.pop(key, None) if self.compact else self.recipes.get(key)
                if recipe:
                    ref, tints, geometry, original = recipe
                    pose = profile(vanilla if original else source, ref)
                    if geometry:
                        stats['candidates'] += 1
                        mesh, reason = bake(ref, tints, original)
                        if mesh:
                            note = 'mesh'
                            stats['meshes'] += 1
                            server_textures.update(mesh.trace.server_textures)
                            if mesh.trace.custom():
                                stats['server_records'] += 1
                        else:
                            note = 'sprite_fallback'
                            stats['fallbacks'] += 1
                            errors[str(i)] = reason
                pose_id = profiles.setdefault(pose, len(profiles))
                indices.extend(struct.pack('<I', pose_id))
                tables.put(i, [mesh] if mesh else [], 0)
                if self.compact:
                    continue
                if mesh:
                    shared.setdefault(str(mesh.index), []).append(i)
                rows.append([note, mesh.index if mesh else None, pose_id])
        finally:
            bake.cache_clear()
            profile.cache_clear()
            source.close()
            vanilla.close()

        if tables.models:
            size = (HEADER.size + len(indices) + STRIDE*len(profiles)
                    + blocks.HEADER.size + tables.payload_size())
            if size > blocks.MAX_BYTES:
                raise ValueError('AOB1 exceeds 32 MiB')
            # The inner header is backpatched by Tables.write. Calculate
            # the outer CRC from that final stream, one chunk at a time.
            path = out/'objects.abq'
            with blocks._private(path) as stream:
                stream.write(bytes(HEADER.size))
                stream.write(indices)
                stream.writelines(profiles)
                baked = tables.write(stream)
                stream.flush()
                crc = 0
                with path.open('rb') as body:
                    body.seek(HEADER.size)
                    for chunk in iter(lambda: body.read(65536), b''):
                        crc = zlib.crc32(chunk, crc)
                stream.seek(0)
                stream.write(HEADER.pack(b'AOB1', 774, STRIDE, base_crc, len(order),
                                         len(profiles), crc))
            stats.update(bytes=size, profiles=len(profiles),
                         models=baked['nmodels'], quads=baked['nquads'], tiles=baked['ntextures'])
            entries = [dict(tile.frame._asdict(), texture_id=index)
                       for tile,index in tables.tiles.items() if tile.frame]
            del tables, indices, profiles
            self.summary['motion'] = block_motion.bake(self.archives, out, baked['crc32'],
                                                      baked['ntextures'], entries, objects=True,
                                                      compact=self.compact)
        self.summary.update(records=len(order), server_textures=len(server_textures), **stats)
        if self.compact:
            return
        self.summary['aliases'] = len(self.aliases)
        audit = dict(protocol=774, summary=self.summary, aliases=self.aliases,
                     selectors=rows, errors=errors,
                     shared={k:v for k,v in shared.items() if len(v)>1})
        with blocks._private(out/'objects.audit.json', text=True) as stream:
            json.dump(audit, stream, sort_keys=True, separators=(',', ':'))
            stream.write('\n')
