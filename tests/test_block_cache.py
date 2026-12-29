"""Independent ABQ1 reader and small offline, synthetic model fixtures."""
import contextlib
import json
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest.mock import patch
import zipfile
import zlib

from tools import asset_cache, block_cache


RED = bytes((255, 0, 0, 255))
GREEN = bytes((0, 255, 0, 255))
BLUE = bytes((0, 0, 255, 255))
WHITE = bytes((255, 255, 255, 255))
SIDES = ('west', 'east', 'down', 'up', 'north', 'south')
NORMALS = ((-1, 0, 0), (1, 0, 0), (0, -1, 0), (0, 1, 0), (0, 0, -1), (0, 0, 1))


def png(pixels, w=16, h=16):
    def chunk(kind, payload):
        return (struct.pack('>I', len(payload)) + kind + payload +
                struct.pack('>I', zlib.crc32(kind + payload)))
    if len(pixels) == 4:
        pixels *= w*h
    assert len(pixels) == w*h*4
    raw = b''.join(b'\0' + pixels[i:i+4*w] for i in range(0, len(pixels), 4*w))
    header = struct.pack('>2I5B', w, h, 8, 6, 0, 0, 0)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b'')


def box(lo=(0, 0, 0), hi=(16, 16, 16), sides=SIDES, texture='#all', **kwargs):
    return {'from': lo, 'to': hi, 'faces': {d: {'texture': texture, 'cullface': d}
                                           for d in sides}, **kwargs}


def model(texture='block/base', elements=None):
    return {'textures': {'all': texture}, 'elements': [box()] if elements is None else elements}


def variant(name, **kwargs):
    return {'model': 'block/' + name, **kwargs}


def normal(name, **kwargs):
    return {'variants': {'': variant(name, **kwargs)}}


def entry(*rows):
    return {'states': [{'id': sid, 'properties': props} for sid, props in rows]}


def fixture(name, definition, models, images=None):
    assets = {'assets/minecraft/blockstates/' + name + '.json': definition}
    for key, value in models.items():
        assets['assets/minecraft/models/block/' + key + '.json'] = value
    for key, value in (images or {}).items():
        assets['assets/minecraft/textures/' + key + '.png'] = value
    return assets


def cross(vertices):
    a, b, _, d = vertices
    u = [b[i]-a[i] for i in range(3)]
    v = [d[i]-a[i] for i in range(3)]
    return tuple(u[i-2]*v[i-1] - u[i-1]*v[i-2] for i in range(3))


class Atlas:
    """Verify layout using the published format, independent of encoder helpers."""
    def __init__(self, file):
        data = file.read_bytes()
        (magic, proto, edge, ns, nr, nm, nq, nt, length, crc) = struct.unpack_from('<4sHH7I', data)
        assert (magic, proto, edge) == (b'ABQ1', 774, 16)
        assert length == len(data)-36 == 8*ns+2*nr+8*nm+44*nq+768*nt
        assert zlib.crc32(data[36:]) == crc
        self.counts = ns, nr, nm, nq, nt
        self.states = list(struct.iter_unpack('<IHH', data[36:36+8*ns]))
        start = 36+8*ns
        self.refs = struct.unpack_from(f'<{nr}H', data, start)
        start += 2*nr
        self.models = list(struct.iter_unpack('<IHH', data[start:start+8*nm]))
        start += 8*nm
        self.faces = []
        for i in range(nq):
            offset = start+44*i
            points = list(struct.iter_unpack('<5h', data[offset:offset+40]))
            tid, side, flags = struct.unpack_from('<HBB', data, offset+40)
            assert tid < nt and side <= 6 and not flags & ~15
            assert not flags & 4 or flags & 2
            assert all(abs(a+c-b-d) <= 2 for a, b, c, d in zip(*points))
            self.faces.append((points, tid, side, flags))
        start += nq*44
        self.tiles = [(struct.unpack_from('<256H', data, p), data[p+512:p+768])
                      for p in range(start, len(data), 768)]
        assert all(mid < nm for mid in self.refs)
        assert all(off+n <= nq and 0 < n <= 2048 and not r for off, n, r in self.models)
        assert all(off+n <= nr and n <= 64 and f in (0, 1, 2) and
                   (not (n and f == 2)) and (n or f != 1) for off, n, f in self.states)

    def quads(self, state):
        first, count, _ = self.states[state]
        result = []
        for mid in self.refs[first:first+count]:
            start, n, _ = self.models[mid]
            result.extend(self.faces[start:start+n])
        return result

    def color(self, state, index=0):
        return self.tiles[self.quads(state)[index][1]][0][0]


class BlockCacheTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.registry = self.root / 'blocks.json'
        self.serial = 0

    def build(self, report, jar, pack=None):
        self.serial += 1
        self.registry.write_text(json.dumps({'minecraft:'+k: v for k, v in report.items()}))
        out = self.root / str(self.serial)
        with contextlib.ExitStack() as stack:
            archives = []
            # Reverse order intentionally. A server override must still win.
            for custom, entries in enumerate((jar, pack)):
                if entries is None:
                    continue
                path = self.root / ('server.zip' if custom else 'base.jar')
                with zipfile.ZipFile(path, 'w') as file:
                    for key, data in entries.items():
                        file.writestr(key, data if isinstance(data, bytes) else json.dumps(data))
                archive = stack.enter_context(contextlib.closing(asset_cache.Assets(path)))
                archives.append((archive, bool(custom)))
            stats = block_cache.build(archives, self.registry, out)
        self.out = out
        self.stats = stats
        self.audit = json.loads((out / 'blocks.audit.json').read_bytes())
        self.blocks = self.audit['blocks']
        self.assertEqual(stats, self.audit['summary'])
        self.assertEqual(stats['states'], sum(stats[k] for k in
                         ('covered', 'missing', 'invisible', 'native_fluid')))
        for file in out.iterdir():
            self.assertEqual(stat.S_IMODE(file.stat().st_mode), 0o600)
        return Atlas(out / 'blocks.abq')

    def test_explicit_global_ids_parent_alias_bare_slot_and_span_dedup(self):
        props = {'properties': {'power': ['0', '1', '2']}}
        props.update(entry((3, {'power': '0'}), (2, {'power': '2'}), (1, {'power': '1'})))
        definitions = {'variants': {'power=0': variant('up'), 'power=1': variant('down'),
                                    'power=2': variant('alias')}}
        models = {
            'root': model('#side'), 'up': {'parent': 'block/root', 'textures': {'side': 'block/base'}},
            'down': model('block/pressed', [box(hi=(16, 1, 16))]),
            'alias': model('block/pressed', [box(hi=(16, 1, 16), texture='all')]),
        }
        assets = fixture('plate', definitions, models, {'block/base': png(RED), 'block/pressed': png(GREEN)})
        report = {'plate': props, 'air': entry((0, {}))}
        atlas = self.build(report, assets)
        self.assertEqual(atlas.counts, (4, 2, 2, 12, 2))
        self.assertEqual(atlas.states[0], (0, 0, 2))
        self.assertEqual(atlas.states[1], atlas.states[2])
        self.assertEqual(atlas.states[1][2], 0)
        self.assertEqual(atlas.states[3][2], 1)
        self.assertEqual((atlas.color(3), atlas.color(2)), (0xf800, 0x07e0))
        self.assertEqual(max(v[1] for q in atlas.quads(1) for v in q[0]), 16)
        self.assertIn('minecraft:block/root', self.blocks['plate']['models'])
        for pts, tid, side, flags in atlas.quads(3):
            self.assertEqual(cross(pts), tuple(n*65536 for n in NORMALS[side-1]))
            self.assertEqual(flags, 1)
            self.assertEqual(atlas.tiles[tid][1], b'\xff'*256)

    def test_multipart_and_or_alternatives_negation_and_determinism(self):
        parts = [{'apply': variant('post')},
                 {'when': {'AND': [{'OR': [{'east': 'side|up'}, {'north': True}]},
                                   {'color': '!blue|white'}]},
                  'apply': variant('side', y=90)},
                 {'when': {'absent': '!no'}, 'apply': variant('absent')},
                 {'apply': [variant('red', weight=1), variant('green', weight=3)]}]
        assets = fixture('fence', {'multipart': parts}, {
            'post': model(elements=[box(sides=['up'])]),
            'side': model(elements=[box(sides=['north'])]),
            'red': model('block/red', [box(sides=['south'])]),
            'green': model('block/green', [box(sides=['south'])]),
        }, {'block/base': png(WHITE), 'block/red': png(RED), 'block/green': png(GREEN)})
        rows = [(i, {'east': 'up' if i % 2 else 'none', 'color': 'blue' if i%3 else 'black',
                     'north': 'true' if i%5 == 0 else 'false'}) for i in range(128)]
        report = {'fence': entry(*rows)}
        a = self.build(report, assets)
        for sid, props in rows:
            active = (props['east'] == 'up' or props['north'] == 'true') and props['color'] == 'black'
            self.assertEqual([f[2] for f in a.quads(sid)], [4, 2, 6] if active else [4, 6])
        n_green = sum(a.color(i, -1) == 0x07e0 for i, _ in rows)
        self.assertTrue(75 < n_green < 115)
        self.assertLess(a.counts[1], 16)
        first = self.out
        self.build(report, assets)
        for filename in ('blocks.abq', 'blocks.audit.json'):
            self.assertEqual((first/filename).read_bytes(), (self.out/filename).read_bytes())

    def test_uvlock_all_faces_and_quarter_turns(self):
        variants, rows = {}, []
        for x in range(0, 360, 90):
            for y in range(0, 360, 90):
                i = len(rows)
                rows.append((i, {'index': str(i)}))
                variants['index='+str(i)] = variant('piece', x=x, y=y, uvlock=True)
        variants['index=16'] = variant('piece', y=90, uvlock=False)
        rows.append((16, {'index': '16'}))
        piece = model(elements=[box((1, 2, 3), (11, 13, 14))])
        atlas = self.build({'rotor': entry(*rows)}, fixture('rotor', {'variants': variants},
                           {'piece': piece}, {'block/base': png(WHITE)}))
        for i in range(16):
            faces = atlas.quads(i)
            self.assertEqual({q[2] for q in faces}, set(range(1, 7)))
            for points, _, side, _ in faces:
                normal = cross(points)
                self.assertEqual(tuple((n > 0)-(n < 0) for n in normal), NORMALS[side-1])
                for x, y, z, u, v in points:
                    uv = ((z, 256-y), (256-z, 256-y), (x, 256-z),
                          (x, z), (256-x, 256-y), (x, 256-y))[side-1]
                    self.assertEqual((u, v), uv)
        self.assertEqual([f[2] for f in atlas.quads(1)], [5, 6, 3, 4, 2, 1])
        self.assertEqual([f[2] for f in atlas.quads(4)], [1, 2, 6, 5, 3, 4])
        self.assertEqual(atlas.quads(16)[3][0][0][3:], (16, 48))
        self.assertNotEqual(atlas.quads(1)[3][0], atlas.quads(16)[3][0])

    def test_element_rescale_overhang_uv_rotation_and_inner_winding(self):
        plane = box((0, -1, 8), (16, 17, 8), ('south',), shade=False,
                    rotation={'axis': 'y', 'origin': [8, 8, 8], 'angle': 45, 'rescale': True})
        face = plane['faces']['south']
        face.pop('cullface')
        face.update(uv=[-2, 1, 19, 17], rotation=90, double_sided=True)
        inner = box((15.998, .002, .002), (.002, 15.998, 15.998))
        el = [plane, box(), inner]
        atlas = self.build({'cage': entry((0, {}))}, fixture('cage', normal('cage'),
                           {'cage': model(elements=el)}, {'block/base': png(RED)}))
        faces = atlas.quads(0)
        self.assertEqual(len(faces), 13)
        points, _, side, flags = faces[0]
        self.assertEqual((side, flags), (0, 8))
        self.assertEqual(points, [(0, 272, 256, -32, 272), (0, -16, 256, 304, 272),
                                  (256, -16, 0, 304, 16), (256, 272, 0, -32, 16)])
        for index, (points, _, _, _) in enumerate(faces[1:]):
            n = cross(points)
            orientation = sum(n[k]*(points[0][k]-128) for k in range(3))
            self.assertGreater(orientation if index < 6 else -orientation, 0)

    def test_server_precedence_through_custom_parent_and_metadata(self):
        state = 'assets/minecraft/blockstates/sample.json'
        texture = 'assets/example/textures/block/sheet.png'
        jar = fixture('sample', normal('base'), {'base': model()}, {'block/base': png(RED)})
        jar[texture] = png(GREEN)
        pack = {
            state: {'variants': {'': {'model': 'example:block/child'}}},
            'assets/example/models/block/child.json': {'parent': 'example:block/parent',
                                                        'textures': {'side': 'example:block/sheet'}},
            'assets/example/models/block/parent.json': model('#side'),
            texture: png(RED*256 + GREEN*256 + BLUE*256, 16, 48),
            texture + '.mcmeta': {'animation': {'frames': [{'index': 2, 'time': 5}, 0],
                                                'frametime': 7, 'interpolate': True}},
        }
        atlas = self.build({'sample': entry((0, {}))}, jar, pack)
        self.assertEqual(atlas.color(0), 0x001f)
        block = self.blocks['sample']
        self.assertEqual((block['server_states'], block['server_blockstate']), (1, True))
        self.assertEqual(block['server_models'], ['example:block/child', 'example:block/parent'])
        self.assertEqual(block['server_textures'], ['example:block/sheet'])
        self.assertEqual(block['server_metadata'], block['server_textures'])
        self.assertEqual(self.stats['server_blocks'], 1)
        self.assertEqual(self.audit['server_inventory'], dict(blockstates=1, models=2, textures=1, metadata=1))
        f, = self.audit['static_frames']
        self.assertEqual((f['rect'], f['sheet'], f['frame']), ([0, 32, 16, 16], [16, 48], 2))
        self.assertEqual((f['texture_id'], f['resource'], f['tint']), (0, 'example:block/sheet', 0xffffff))
        self.assertEqual((f['duration'], f['frametime'], f['interpolate'], f['inferred']),
                         (5, 7, True, False))
        self.assertEqual((f['sequence_length'], f['frame_count']), (2, 3))

    def test_multi_column_animation_strip_inference_and_equal_first_frames(self):
        def side(name):
            return model('block/'+name, [box(sides=('west',))])
        definitions = {'multipart': [{'apply': variant(n)} for n in ('a', 'b', 'c', 'd')]}
        images = {
            'block/a': png((RED*16 + GREEN*16)*16 + (BLUE*16 + WHITE*16)*16, 32, 32),
            'block/b': png(WHITE*256 + RED*256, 16, 32),
            'block/c': png(WHITE*256 + GREEN*256, 16, 32),
            'block/d': png(WHITE),
        }
        jar = fixture('sample', definitions, {n: side(n) for n in 'abcd'}, images)
        jar['assets/minecraft/textures/block/a.png.mcmeta'] = {
            'animation': {'width': 16, 'height': 16, 'frames': [3, 1, 2]}}
        jar['assets/minecraft/textures/block/c.png.mcmeta'] = {'animation': {'frames': [1, 0]}}
        # A higher priority image without metadata must not inherit the lower
        # pack's unrelated frame list.
        pack = {'assets/minecraft/textures/block/c.png': images['block/c']}
        atlas = self.build({'sample': entry((0, {}))}, jar, pack)
        self.assertEqual([atlas.color(0, i) for i in range(4)], [0xffff]*4)
        self.assertEqual(atlas.counts[-1], 4)
        frames = self.audit['static_frames']
        self.assertEqual([f['texture_id'] for f in frames], [0, 1, 2])
        self.assertEqual([f['frame'] for f in frames], [3, 0, 0])
        self.assertEqual([f['inferred'] for f in frames], [False, True, True])
        self.assertEqual(self.blocks['sample']['warnings'], {'inferred_frame': 1})

    def test_straight_alpha_black_and_cutout_coverage(self):
        red_edge = png((RED + bytes((0, 0, 255, 0)))*512, 32, 32)
        black_cutout = png((bytes((0, 0, 0, 255)) + bytes((255, 10, 40, 0)))*128)
        assets = fixture('test', {'variants': {'a=true': variant('a'), 'a=false': variant('b')}},
                         {'a': model(), 'b': model('block/cut')},
                         {'block/base': red_edge, 'block/cut': black_cutout})
        atlas = self.build({'test': entry((0, {'a': 'true'}), (1, {'a': 'false'}))}, assets)
        self.assertEqual(atlas.states[0][-1], 0)
        self.assertEqual([f[3] for f in atlas.quads(0)], [7]*6)
        self.assertEqual([f[3] for f in atlas.quads(1)], [3]*6)
        self.assertEqual(atlas.tiles[0], ((0xf800,)*256, bytes([128])*256))
        self.assertEqual(atlas.tiles[1], ((0,)*256, bytes([255, 0])*128))

    def test_per_face_tint_uses_power_and_active_colormap(self):
        el = box(sides=('up', 'north'))
        el['faces']['up']['tintindex'] = 0
        jar = fixture('redstone_wire', normal('test'), {'test': model(elements=[el])},
                      {'block/base': png(WHITE)})
        jar.update(fixture('grass_block', normal('test'), {}))
        jar.update(fixture('stonecutter', normal('test'), {}))
        report = {'redstone_wire': entry((0, {'power': '0'}), (1, {'power': '15'})),
                  'grass_block': entry((2, {})), 'stonecutter': entry((3, {}))}
        pack = {'assets/minecraft/textures/colormap/grass.png': png(BLUE, 1, 1)}
        a = self.build(report, jar, pack)
        self.assertEqual([a.color(s, 1) for s in range(4)], [0xffff]*4)
        self.assertEqual(a.color(0), 0x4800)
        self.assertEqual(a.color(1), 0xf980)
        self.assertEqual(a.color(2), 0x001f)
        self.assertEqual(a.color(3), 0xffff)
        self.assertEqual(self.blocks['grass_block']['server_textures'], ['minecraft:colormap/grass'])
        self.assertEqual(self.stats['server_states'], 1)

    def test_waterlogged_geometry_invisible_and_native_fluids(self):
        keys = {'waterlogged=true': variant('wet'), 'waterlogged=false': variant('dry')}
        assets = fixture('sea_pickle', {'variants': keys},
                         {'wet': model(elements=[box(hi=(8, 9, 8))]),
                          'dry': model(elements=[box(hi=(8, 6, 8))])},
                         {'block/base': png(RED)})
        from_water = {'waterlogged': 'true'}
        off = {'waterlogged': 'false'}
        report = {'air': entry((0, {})), 'water': entry((1, {})), 'lava': entry((2, {})),
                  'bubble_column': entry((3, {})), 'sea_pickle': entry((4, from_water), (5, off)),
                  'seagrass': entry((6, {})), 'barrier': entry((7, from_water)),
                  'pitcher_crop': entry((8, {'age': '1', 'half': 'upper'})),
                  'sample_wall': entry((9, dict.fromkeys(('north', 'east', 'south', 'west'), 'none') |
                                           {'up': 'false'}))}
        assets.update(fixture('seagrass', normal('wet'), {}))
        assets.update(fixture('sample_wall', {'multipart': [
            {'when': {'up': 'true'}, 'apply': variant('wet')}]}, {}))
        with patch.object(block_cache, 'special') as special:
            atlas = self.build(report, assets)
            special.assert_not_called()
        self.assertEqual([s[2] for s in atlas.states], [2, 0, 0, 0, 0, 0, 0, 2, 2, 2])
        self.assertEqual([s[1] for s in atlas.states], [0, 0, 0, 0, 1, 1, 1, 0, 0, 0])
        self.assertEqual(atlas.states[4], atlas.states[6])
        self.assertNotEqual(atlas.states[4], atlas.states[5])
        self.assertEqual((self.stats['waterlogged'], self.stats['submerged']), (2, 1))
        self.assertEqual((self.stats['native_fluid'], self.stats['invisible'], self.stats['missing']),
                         (3, 4, 0))

    def test_special_adapter_is_fallback_only_and_has_no_extra_rotation(self):
        assets = fixture('sample', normal('empty', y=90),
                         {'empty': {'parent': 'builtin/entity'}, 'solid': model()},
                         {'block/base': png(BLUE), 'entity/atlas': png(RED, 2, 2)})
        assets.update(fixture('ordinary', normal('solid'), {}))
        assets.update(fixture('partial', normal('broken'), {'broken': model(elements=[
            box(sides=('west',)), box(sides=('east',), texture='#missing')])}))
        report = {'sample': entry((0, {'facing': 'south'})), 'ordinary': entry((1, {})),
                  'partial': entry((2, {}))}
        pack = {'assets/minecraft/textures/entity/atlas.png': png(GREEN, 2, 2)}

        def special(name, props, load_png):
            self.assertEqual((name, props), ('sample', {'facing': 'south'}))
            self.assertIsNone(load_png('minecraft:entity/absent'))
            self.assertIsNone(load_png('not a resource'))
            self.assertEqual(load_png('minecraft:entity/atlas'), (2, 2, GREEN*4))
            el = [box(sides=('north',)), box(sides=('east',), texture='minecraft:block/base')]
            return model('astra:atlas', el), {'astra:atlas': (16, 16, GREEN*256)}

        with patch.object(block_cache, 'special', side_effect=special) as adapter:
            atlas = self.build(report, assets, pack)
            adapter.assert_called_once()
        self.assertEqual([q[2] for q in atlas.quads(0)], [5, 2])
        self.assertEqual((atlas.color(0), atlas.color(0, 1)), (0x07e0, 0x001f))
        self.assertEqual(self.blocks['sample']['server_textures'], ['minecraft:entity/atlas'])
        self.assertEqual((self.stats['special'], self.stats['partial'], self.stats['missing']), (1, 1, 1))
        self.assertEqual(self.blocks['partial']['missing_ids'], [2])

    def test_book_supplements_only_complete_vanilla_stands_without_second_turn(self):
        jar = fixture('lectern', normal('stand', y=90), {
            'stand': model(elements=[box(hi=(16, 12, 16), sides=('north',))])},
            {'block/base': png(RED), 'entity/book': png(WHITE)})
        jar.update(fixture('enchanting_table', normal('stand'), {}))
        jar.update(fixture('shelf', normal('stand'), {}))
        report = {'lectern': entry((0, {'has_book': 'false'}), (1, {'has_book': 'true'})),
                  'enchanting_table': entry((2, {})), 'shelf': entry((3, {'has_book': 'true'}))}

        def supplement(name, props, load_png):
            image = load_png('minecraft:entity/book')
            return (model('astra:book', [box((1, 13, 1), (15, 17, 15), ('north',))]),
                    {'astra:book': image})

        pack = {'assets/minecraft/textures/entity/book.png': png(BLUE)}
        with patch.object(block_cache, 'supplement', side_effect=supplement) as adapter:
            a = self.build(report, jar, pack)
            self.assertEqual([c.args[:2] for c in adapter.call_args_list],
                             [('lectern', {'has_book': 'true'}), ('enchanting_table', {})])
        self.assertEqual([s[1] for s in a.states], [1, 2, 2, 1])
        self.assertEqual([q[2] for q in a.quads(1)], [2, 5])
        self.assertEqual((a.color(1), a.color(1, 1)), (0xf800, 0x001f))
        self.assertEqual(self.stats['supplement'], 2)
        self.assertEqual((self.stats['covered'], self.stats['special'], self.stats['missing']), (4, 0, 0))
        self.assertEqual(self.blocks['lectern']['server_states'], 1)
        self.assertEqual(self.blocks['enchanting_table']['supplement'], 1)
        self.assertIn('astra:supplement/lectern', self.blocks['lectern']['models'])
        for override in ({'assets/minecraft/textures/block/base.png': png(GREEN)},
                         {'assets/minecraft/models/block/stand.json': model()},
                         {'assets/minecraft/blockstates/lectern.json': normal('stand'),
                          'assets/minecraft/blockstates/enchanting_table.json': normal('stand')}):
            with self.subTest(assets=list(override)), patch.object(block_cache, 'supplement') as adapter:
                a = self.build(report, jar, override)
                adapter.assert_not_called()
                self.assertTrue(all(s[1] == 1 for s in a.states))
                self.assertEqual(self.stats['supplement'], 0)

    def test_book_failure_or_incomplete_model_never_displaces_stand(self):
        jar = fixture('enchanting_table', normal('base'), {'base': model()}, {'block/base': png(RED)})
        report = {'enchanting_table': entry((0, {}))}
        broken = model(elements=[box(sides=('up',)), box(sides=('north',), texture='#invalid')])
        for adapter in (None, lambda *_: None, lambda *_: (broken, {}), lambda *_: 1/0):
            with self.subTest(adapter=adapter), patch.object(block_cache, 'supplement', adapter):
                a = self.build(report, jar)
                self.assertEqual(a.counts, (1, 1, 1, 6, 1))
                self.assertEqual((a.color(0), self.stats['supplement'], self.stats['missing']),
                                 (0xf800, 0, 0))
                self.assertEqual(self.stats['covered'], 1)
                self.assertTrue(self.blocks['enchanting_table']['warnings'])

    def test_bell_body_appends_to_four_mounts_and_skips_pack_models(self):
        mounts = {'ceiling': 'bell_ceiling', 'floor': 'bell_floor',
                  'single_wall': 'bell_wall', 'double_wall': 'bell_between_walls'}
        rows, variants, models = [], {}, {}
        for i, (mount, name) in enumerate(mounts.items()):
            bar = box((i, 13, 7), (16, 16, 9), ('north',))
            models[name] = model(elements=[bar])
            for turn, facing in enumerate(('north', 'east', 'south', 'west')):
                angle = (turn - int(mount.endswith('_wall'))) % 4 * 90
                variants[f'attachment={mount},facing={facing}'] = variant(name, y=angle)
                for powered in ('true', 'false'):
                    rows.append((len(rows), dict(attachment=mount, facing=facing, powered=powered)))
        jar = fixture('bell', {'variants': variants}, models,
                      {'block/base': png(RED), 'entity/bell/bell_body': png(GREEN)})
        report = {'bell': entry(*rows)}
        body = model('astra:body', [box((4, 4, 4), (12, 13, 12), ('north',))])

        def supplement(name, props, load_png):
            return body, {'astra:body': load_png('minecraft:entity/bell/bell_body')}

        with patch.object(block_cache, 'supplement', side_effect=supplement) as adapter:
            a = self.build(report, jar)
            self.assertEqual([c.args[:2] for c in adapter.call_args_list],
                             [('bell', props) for _, props in rows])
        self.assertEqual((self.stats['supplement'], self.stats['covered'], self.stats['special']),
                         (32, 32, 0))
        self.assertEqual(self.blocks['bell']['supplement'], 32)
        self.assertEqual(len(set(a.states)), 16)
        for i, props in rows:
            self.assertEqual(a.states[i][1], 2)
            self.assertEqual(a.states[i], a.states[i ^ 1])
            self.assertEqual((a.color(i), a.color(i, 1)), (0xf800, 0x07e0))
            self.assertEqual(a.quads(i)[1][2], 5)  # No additional mount rotation.
        override = {'assets/minecraft/models/block/bell_wall.json': model()}
        with patch.object(block_cache, 'supplement', side_effect=supplement):
            b = self.build(report, jar, override)
        self.assertEqual((self.stats['supplement'], self.stats['server_states']), (24, 8))
        for i, props in rows:
            if props['attachment'] == 'single_wall':
                self.assertEqual((b.states[i][1], len(b.quads(i))), (1, 6))
            else:
                self.assertEqual(b.states[i][1], 2)
        with patch.object(block_cache, 'supplement', side_effect=ValueError):
            c = self.build(report, jar)
        self.assertEqual((self.stats['covered'], self.stats['supplement']), (32, 0))
        self.assertTrue(all(s[1] == 1 for s in c.states))

    def test_tall_strip_uses_first_valid_frame_and_normalizes_server_png(self):
        assets = fixture('sample', normal('cube'), {'cube': model()}, {'block/base': png(BLUE)})
        path = 'assets/minecraft/textures/block/base.png'
        pixels = RED*256*66 + GREEN*256 + BLUE*256*13
        pack = {path: png(pixels, 16, 1280)+b'\0\0',
                path+'.mcmeta': {'animation': {'frames': [-1, {'index': 66, 'time': 4}, 0]}}}
        a = self.build({'sample': entry((0, {}))}, assets, pack)
        self.assertEqual(a.color(0), 0x07e0)
        f, = self.audit['static_frames']
        self.assertEqual((f['rect'], f['duration']), ([0, 1056, 16, 16], 4))
        self.assertEqual(self.blocks['sample']['warnings'], {'normalized_png': 1})

    def test_bad_override_resolves_base_and_cache_is_per_build(self):
        assets = fixture('stone', normal('cube'), {'cube': model()}, {'block/base': png(RED)})
        report = {'stone': entry((0, {}))}
        path = 'assets/minecraft/textures/block/base.png'
        server = {path: png(GREEN)}
        self.assertEqual(self.build(report, assets, server).color(0), 0x07e0)
        self.assertEqual(self.stats['server_states'], 1)
        self.assertEqual(self.build(report, assets, {path: b'invalid'}).color(0), 0xf800)
        self.assertEqual(self.stats['server_states'], 0)
        self.assertEqual(self.blocks['stone']['warnings'], {'invalid_png': 1})
        broken = {'assets/minecraft/models/block/cube.json': model('block/nonexistent')}
        self.assertEqual(self.build(report, assets, broken).color(0), 0xf800)
        self.assertEqual(self.blocks['stone']['warnings'], {'server_fallback': 1, 'missing_texture': 1})
        self.assertEqual(self.stats['missing'], 0)
        self.assertEqual(self.build(report, assets, broken | server).color(0), 0x07e0)
        self.assertEqual(self.stats['server_textures'], 1)

    def test_over_budget_multipart_falls_back_without_dropping_other_states(self):
        jar = fixture('custom', normal('cube'), {'cube': model()}, {'block/base': png(RED)})
        jar.update(fixture('normal', normal('cube'), {}))
        parts = [{'apply': variant('piece'+str(i))} for i in range(65)]
        models = {'piece'+str(i): model(elements=[box(hi=(16, 1+i/16, 16), sides=('up',))])
                  for i in range(65)}
        pack = fixture('custom', {'multipart': parts}, models)
        report = {'custom': entry((0, {})), 'normal': entry((1, {}))}
        a = self.build(report, jar, pack)
        self.assertEqual(a.counts, (2, 1, 1, 6, 1))
        self.assertEqual(self.blocks['custom']['warnings'], {'server_fallback': 1, 'state_geometry_limit': 1})
        self.assertEqual(self.stats['covered'], 2)
        repeated = fixture('custom', {'multipart': [parts[0]]*65}, models)
        b = self.build(report, jar, repeated)
        self.assertEqual(b.states[0][1], 1)
        self.assertEqual(len(b.quads(0)), 1)
        self.assertTrue(self.blocks['custom']['server_override'])

    def test_cycles_partial_assets_and_fixed_error_codes(self):
        assets = fixture('cycle', normal('cycle'),
                         {'cycle': {'parent': 'block/alias'}, 'alias': {'parent': 'block/cycle'},
                          'vars': model('#all'), 'blank': model('block/empty'),
                          'missing': model('block/no_image'), 'valid': model()},
                         {'block/empty': png(bytes(4)), 'block/base': png(RED)})
        for name in ('vars', 'blank', 'missing', 'valid'):
            assets.update(fixture(name, normal(name), {}))
        report = {name: entry((i, {})) for i, name in
                  enumerate(('cycle', 'vars', 'blank', 'missing', 'valid', 'unmapped'))}
        with patch.object(block_cache, 'special', side_effect=RuntimeError('do not copy this message')):
            atlas = self.build(report, assets)
        self.assertEqual(self.stats['missing'], 4)
        self.assertEqual(self.stats['fallback'], 4)
        self.assertEqual(atlas.states[2], (0, 0, 2))
        self.assertEqual(atlas.color(4), 0xf800)
        for name, reason in (('cycle', 'model_cycle_or_depth'), ('vars', 'texture_cycle_or_depth'),
                             ('missing', 'missing_texture'), ('unmapped', 'missing_blockstate')):
            self.assertEqual(self.blocks[name]['reasons'], {reason: 1, 'special_error': 1})
        self.assertNotIn('do not copy', json.dumps(self.audit))

    def test_registry_validation_sparse_ids_and_private_publication(self):
        for invalid in ([], {}, {'minecraft:bad': entry((-1, {}))},
                        {'minecraft:bad': entry((65535, {}))},
                        {'minecraft:bad': entry((1, {}), (1, {}))},
                        {'minecraft:bad': entry((1, {'age': 2}))},
                        {'minecraft:bad': {'properties': {'age': ['1']}, 'states': [{'id': 0}]}},
                        {'minecraft:bad': {'properties': {'age': ['1']},
                                           'states': [{'id': 0, 'properties': {'age': '0'}}]}}):
            with self.subTest(invalid=invalid):
                self.registry.write_text(json.dumps(invalid))
                out = self.root / 'bad'
                with self.assertRaises(ValueError):
                    block_cache.build([], self.registry, out)
                self.assertFalse(out.exists())
        self.registry.write_text('{"minecraft:a":{"states":[{"id":1}]}}junk')
        with self.assertRaises(ValueError):
            block_cache.build([], self.registry, self.root / 'bad')
        assets = fixture('x', normal('base'), {'base': model()}, {'block/base': png(BLUE)})
        report = {'air': entry((0, {})), 'x': entry((65534, {}))}
        a = self.build(report, assets)
        self.assertEqual(a.counts, (65535, 1, 1, 6, 1))
        self.assertEqual(a.states[1234], (0, 0, 0))
        self.assertEqual(a.color(65534), 0x001f)
        old = (self.out/'blocks.abq').read_bytes()
        with self.assertRaises(FileExistsError):
            block_cache.build([], self.root, self.out)
        self.assertEqual((self.out/'blocks.abq').read_bytes(), old)
        with patch.object(block_cache, 'MAX_BYTES', len(old)):
            with self.assertRaisesRegex(ValueError, '32 MiB'):
                self.build(report, assets)
        self.assertFalse((self.root/str(self.serial)/'blocks.abq').exists())


if __name__ == '__main__':
    unittest.main()
