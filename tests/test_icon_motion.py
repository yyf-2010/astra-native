"""Self-contained AIC1 slot and ABA1 timing tests with synthetic graphics only."""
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

from tools import asset_cache, icon_motion as motion, item_cache


RED = bytes((255, 0, 0, 255))
GREEN = bytes((0, 255, 0, 255))
BLUE = bytes((0, 0, 255, 255))
WHITE = b'\xff'*4
CLEAR = bytes(4)
BLACK = bytes((0, 0, 0, 255))
CRC = 0xfe192a46


def png(raw, width=16, height=None):
    def chunk(kind, payload):
        return (struct.pack('>I', len(payload)) + kind + payload +
                struct.pack('>I', zlib.crc32(kind+payload)))
    height = height or len(raw)//(4*width)
    assert len(raw) == 4*width*height
    data = b''.join(b'\0'+raw[i:i+width*4] for i in range(0, len(raw), width*4))
    return (b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))+
            chunk(b'IDAT', zlib.compress(data))+chunk(b'IEND', b''))


def texture(ref, data, meta=None):
    namespace, path = ref.split(':')
    key = 'assets/'+namespace+'/textures/'+path+'.png'
    result = {key: data}
    if meta is not None:
        result[key+'.mcmeta'] = {'animation': meta}
    return result


def model(ref, **spec):
    namespace, path = ref.split(':')
    return {'assets/'+namespace+'/models/'+path+'.json': spec}


def direct(ref, original=False):
    return ref, (), 'direct', original


class Atlas:
    """Standalone format reader. The preview requires dense, ordered step spans."""
    def __init__(self, blob, count):
        h = struct.unpack_from('<4sHH6I', blob)
        assert h[:5] == (b'ABA1', 774, 16, CRC, count)
        tracks, steps, tiles, check = h[5:]
        assert check == zlib.crc32(blob[32:], zlib.crc32(blob[:28]))
        assert 0 < tracks <= 1024 and 0 < steps <= 65536 and 0 < tiles <= 8192
        assert len(blob) == 32+16*tracks+8*steps+768*tiles <= 8 << 20
        table = struct.iter_unpack('<IIHHI', blob[32:32+tracks*16])
        start = 32+tracks*16
        seq = list(struct.iter_unpack('<IHH', blob[start:start+steps*8]))
        self.tracks = {}
        previous = -1
        pos = 0
        for slot, first, n, blend, period in table:
            assert previous < slot < count and first == pos and 0 < n <= 2048
            assert blend in (0, 1)
            last = 0
            row = []
            for end, index, reserved in seq[first:first+n]:
                assert 0 < end-last <= 65535 and index < tiles and reserved == 0
                row.append((end, index))
                last = end
            assert len(row) == n and last == period
            self.tracks[slot] = (row, blend)
            previous = slot
            pos += n
        assert pos == steps and {i for _, i, _ in seq} == set(range(tiles))
        self.tiles = [blob[i:i+768] for i in range(start+steps*8, len(blob), 768)]

    def frame(self, slot, tick):
        row, _ = self.tracks[slot]
        return self.tiles[next(i for end, i in row if tick % row[-1][0] < end)]

    def color(self, slot, tick, x=0, y=0):
        return struct.unpack_from('<H', self.frame(slot, tick), (16*y+x)*2)[0]


class IconMotionTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.serial = 0

    def build(self, recipes, jar, pack=None):
        self.serial += 1
        self.out = self.root/str(self.serial)
        self.out.mkdir(mode=0o700)
        pairs = []
        for custom, assets in enumerate((jar, pack)):
            if assets is None:
                continue
            path = self.out/('visual.zip' if custom else 'base.jar')
            with zipfile.ZipFile(path, 'w') as archive:
                for name, data in assets.items():
                    archive.writestr(name, data if isinstance(data, bytes) else json.dumps(data))
            source = asset_cache.Assets(path)
            self.addCleanup(source.close)
            pairs.append((source, bool(custom)))
        self.archives = pairs
        self.stats = motion.build(pairs, self.out, recipes, CRC)
        stats = self.stats
        self.assertEqual(stats['tracks']+stats['still']+stats['fallback']+stats['unimplemented'],
                         len(recipes))
        self.assertEqual(stats['single']+stats['multi'], stats['tracks'])
        self.assertEqual(stats['tracks'], sum(stats[k] for k in ('direct', 'elements', 'layers')))
        self.assertEqual(stats['fallback'], stats['limited']+stats['bad'])
        for label in ('limited', 'unimplemented', 'approximate'):
            self.assertEqual(stats[label], sum(n for k, n in stats.items() if k.startswith(label+'_')))
        self.assertEqual(stats['shortened_cycle']+stats['primary_only'], stats['approximate'])
        self.assertTrue(all(type(x) is int for x in stats.values()))
        file = self.out/'icons.aba'
        if not stats['tracks']:
            self.assertFalse(file.exists())
            self.assertEqual(stats['bytes'], 0)
            return None
        self.assertEqual(stat.S_IMODE(file.stat().st_mode), 0o600)
        self.blob = file.read_bytes()
        self.assertEqual(stats['bytes'], len(self.blob))
        a = Atlas(self.blob, len(recipes))
        self.assertEqual(len(a.tracks), stats['tracks'])
        self.assertEqual(len(a.tiles), stats['tiles'])
        return a

    def first_matches_static(self, atlas, slot, recipe):
        ref, tints, method, original = recipe
        with contextlib.closing(item_cache.Sources(self.archives)) as source:
            picture = source.render(dict(model=ref, tints=[dict(type='constant', value=t) for t in tints]),
                                    original)
            self.assertEqual(picture.method, method)
            self.assertEqual(atlas.frame(slot, 0), item_cache.tiles(picture.rgba)[1]+picture.rgba[3::4])

    def test_grid_order_duration_aliases_crc_and_privacy(self):
        key = 'example:item/private_fixture'
        grid = (RED*16+GREEN*16)*16+(BLUE*16+WHITE*16)*16
        server = texture(key, png(grid, 32), {'width': 16, 'height': 16, 'frametime': 2,
                         'interpolate': True, 'frames': [2, {'index': 1, 'time': 4}, 0, 2]})
        server.update(texture('example:item/still', png(WHITE*256)))
        recipes = [None, direct(key), direct('example:item/still'), direct(key)]
        a = self.build(recipes, {}, server)
        self.assertEqual(list(a.tracks), [1, 3])
        self.assertEqual(a.tracks[1], ([(2, 0), (6, 1), (8, 2), (10, 0)], 1))
        self.assertEqual(a.tracks[1], a.tracks[3])
        self.assertEqual([a.color(3, t) for t in (0, 2, 6, 8, 10)], [31, 2016, 63488, 31, 31])
        self.assertEqual((self.stats['frames'], self.stats['tiles'], self.stats['renders']), (8, 3, 3))
        self.assertEqual(self.stats['server_tracks'], 2)
        self.assertNotIn(b'private_fixture', self.blob)
        self.assertNotIn('example', json.dumps(self.stats))
        with self.assertRaises(FileExistsError):
            motion.build(self.archives, self.out, recipes, CRC)
        first = self.blob
        self.build(recipes, {}, server)
        self.assertEqual(first, self.blob)

    def test_no_guessed_strip_or_cross_archive_metadata(self):
        key = 'minecraft:item/base'
        strip = png(RED*256+GREEN*256)
        base = texture(key, strip, {'frames': [1, 0]})
        override = texture(key, png(BLUE*256+WHITE*256))
        recipes = [direct(key), direct(key, True)]
        a = self.build(recipes, base, override)
        self.assertEqual(list(a.tracks), [1])
        self.assertEqual(a.color(1, 0), 2016)
        self.assertEqual(self.stats['still'], 1)
        self.assertIsNone(self.build(recipes, texture(key, strip)))
        self.assertIsNone(self.build(recipes, texture(key, strip), {
            'assets/minecraft/textures/item/base.png.mcmeta': {'animation': {}}}))
        a = self.build(recipes, base, texture(key, b'broken', {}))
        self.assertEqual(a.tracks[0], a.tracks[1])
        self.assertEqual(self.stats['server_tracks'], 0)

    def test_inherited_layers_transform_tints_and_transparent_start(self):
        name = 'demo:item/child'
        jar = model('minecraft:item/root', textures={'layer0': '#base', 'layer2': 'item/over'},
                    display={'gui': {'scale': [.5, .5, 1]}})
        jar.update(texture('minecraft:item/over', png((BLUE+CLEAR*15)*16)))
        pack = model(name, parent='item/root', textures={'base': 'demo:item/strip'})
        pack.update(texture('demo:item/strip', png(CLEAR*256+WHITE*256), {}))
        recipe = name, (0xff0000, 0, 0xffffff), 'layers', False
        a = self.build([recipe, direct('demo:item/strip')], jar, pack)
        self.first_matches_static(a, 0, recipe)
        self.assertEqual((a.color(0, 1, 8, 8), a.color(0, 1)), (0xf800, 0))
        self.assertEqual(a.frame(1, 0), bytes(768))
        self.assertEqual(a.color(1, 1), 0xffff)

    def test_element_gui_fit_bare_variables_only_selected_faces(self):
        name = 'demo:item/tile'
        tex = {'all': 'demo:item/strip', 'particle': 'demo:item/ignored'}
        face = {'texture': 'all', 'tintindex': 0, 'rotation': 90}
        el = {'from': [0, -32, 0], 'to': [16, -16, 16], 'faces': {'south': face}}
        pack = model(name, parent='demo:item/base', textures=tex)
        pack.update(model('demo:item/base', gui_light='front', elements=[el]))
        pack.update(texture('demo:item/strip', png(WHITE*256+BLACK*256), {}))
        pack.update(texture('demo:item/ignored', png(WHITE*256+RED*256), {'frames': [-1]}))
        recipe = name, (0x00ff00,), 'elements', False
        a = self.build([recipe], {}, pack)
        self.first_matches_static(a, 0, recipe)
        self.assertEqual(a.color(0, 0, 8, 8), 0x07e0)
        self.assertEqual(a.color(0, 1, 8, 8), 1)
        self.assertEqual(a.frame(0, 1)[512+8*16+8], 255)
        self.assertEqual(self.stats['single'], 1)

    @staticmethod
    def two_layers(a, b):
        name = 'demo:item/twin'
        server = model(name, textures={'layer0': 'demo:item/a', 'layer1': 'demo:item/b'})
        server.update(texture('demo:item/a', png(RED*256+GREEN*256), a))
        right = ((CLEAR*8+BLUE*8)*16+(CLEAR*8+WHITE*8)*16)
        server.update(texture('demo:item/b', png(right), b))
        return (name, (), 'layers', False), server

    def test_disjoint_clocks_preserve_every_cut_over_common_period(self):
        recipe, data = self.two_layers({'frametime': 2}, {'frames': [0, {'index': 1, 'time': 2}]})
        a = self.build([recipe], {}, data)
        row, blend = a.tracks[0]
        self.assertEqual((row[-1][0], blend), (12, 0))
        self.assertEqual((self.stats['multi'], self.stats['renders']), (1, 4))
        for tick in range(36):
            self.assertEqual(a.color(0, tick, 3), 0xf800 if tick % 4 < 2 else 0x07e0)
            self.assertEqual(a.color(0, tick, 12), 31 if tick % 3 == 0 else 0xffff)

    def test_mixed_interpolation_without_blending_the_hard_cut(self):
        recipe, data = self.two_layers({'frametime': 2, 'interpolate': True}, {'frametime': 2})
        a = self.build([recipe], {}, data)
        self.assertEqual(a.tracks[0][1], 0)
        self.assertEqual(self.stats['sampled_mixed'], 1)
        self.assertEqual([a.color(0, t) for t in range(4)], [0xf800, 0x8400, 0x07e0, 0x8400])
        self.assertEqual([a.color(0, t, 15) for t in range(4)], [31, 31, 65535, 65535])
        recipe, data = self.two_layers({'frametime': 65535, 'interpolate': True},
                                       {'frametime': 65535})
        a = self.build([recipe], {}, data)
        self.assertEqual((a.tracks[0][0][-1][0], self.stats['frames']), (131070, 64))
        self.assertEqual(a.color(0, 65534, 15), 31)
        self.assertEqual(a.color(0, 65535, 15), 65535)

    def test_pack_recovery_is_scoped_to_the_selected_png(self):
        key = 'minecraft:item/blink'
        pngs = png(RED*256+GREEN*256+BLUE*256)
        odd = texture(key, pngs, {'frametime': 2.5, 'frames': [1, 2, 1, 0]})
        extra = 'demo:item/sparse'
        override = odd | texture(extra, pngs, {'frames': [3, 2, 0, 1]})
        recipes = [direct(key), direct(key, True), direct(extra), direct(key)]
        a = self.build(recipes, odd, override)
        self.assertEqual(list(a.tracks), [0, 2, 3])
        self.assertEqual([e for e, _ in a.tracks[0][0]], [3, 5, 8, 10])
        self.assertEqual([a.color(2, t) for t in range(3)], [31, 0xf800, 0x07e0])
        self.assertEqual((self.stats['bad'], self.stats['recovered_sheets'], self.stats['recovered']),
                         (1, 2, 3))
        bad = [{'frametime': 2.75}, {'frames': [42, 87]}, {'frametime': False},
               {'frames': [0, {'index': 1, 'time': 0}]}, {'frames': [0, 'bad']},
               {'interpolate': 'true'}, {'frames': [0, 1], 'frametime': 65536}]
        for meta in bad:
            with self.subTest(meta=meta):
                self.assertIsNone(self.build([direct(key)], {}, texture(key, pngs, meta)))
                self.assertEqual(self.stats['bad'], 1)

    def test_capped_cycles_invalid_metadata_and_static_fallback(self):
        recipe, data = self.two_layers({'frametime': 65535}, {'frametime': 65534})
        good = 'demo:item/ok'
        long = 'demo:item/long'
        invalid = 'demo:item/bad'
        data.update(texture(good, png(BLUE*256+BLACK*256), {}))
        data.update(texture(long, png(RED*256+WHITE*256), {'frames': [0, 1]*1025}))
        data.update(texture(invalid, png(RED*256+WHITE*256), {}))
        data['assets/demo/textures/item/bad.png.mcmeta'] = b'{'
        a = self.build([recipe, direct(long), direct(invalid), direct(good),
                        None, ('demo:a', (), 'composite', False), (good, (True,), 'direct', False)],
                       {}, data)
        self.assertEqual(list(a.tracks), [0, 3])
        self.assertEqual((self.stats['limited'], self.stats['bad'], self.stats['unimplemented']),
                         (1, 2, 2))
        self.assertEqual(self.stats['limited_sequence'], 1)
        self.assertEqual(self.stats['approximate_period'], 1)
        self.assertEqual(self.stats['shortened_cycle'], 1)
        self.assertEqual(self.stats['unimplemented_composite'], 1)
        self.assertEqual(self.stats['unimplemented_no_recipe'], 1)

    def test_large_step_count_keeps_all_layers_until_joint_restart(self):
        recipe, data = self.two_layers({'frames': [{'index': 0, 'time': 11}, {'index': 1, 'time': 2}]},
                                       {'frames': [{'index': 0, 'time': 17}, {'index': 1, 'time': 2}]})
        with patch.object(motion, 'MAX_SEQUENCE', 20):
            a = self.build([recipe, recipe], {}, data)
        self.assertEqual((self.stats['limited'], self.stats['approximate_sequence']), (0, 2))
        self.assertEqual((self.stats['shortened_cycle'], self.stats['primary_only']), (2, 0))
        self.assertEqual(a.tracks[0], a.tracks[1])
        ends, _ = a.tracks[0]
        period = ends[-1][0]
        self.assertLessEqual(len(ends), 20)
        self.assertTrue(19 <= period < 13*19)
        self.assertTrue(period % 13 < 11 and period % 19 < 17)
        for t in range(period+1):
            self.assertEqual(a.color(0, t, 2), 0xf800 if t % 13 < 11 else 0x07e0)
            self.assertEqual(a.color(0, t, 13), 31 if t % 19 < 17 else 0xffff)

    def test_primary_clock_only_if_no_joint_restart_fits(self):
        recipe, data = self.two_layers({}, {'frames': [0, {'index': 1, 'time': 2}]})
        with patch.object(motion, 'MAX_PERIOD', 5):
            a = self.build([recipe], {}, data)
        self.assertEqual(self.stats['primary_only'], 1)
        self.assertEqual([a.color(0, t) for t in range(3)], [0xf800, 0x07e0, 0xf800])
        self.assertEqual([a.color(0, t, 15) for t in range(3)], [31]*3)

    def test_redacted_audit_classifies_absent_recipes_only_for_this_atlas(self):
        hashed = item_cache.hash_key('test:anonymous')
        records = [(1, 0, 0., 0), (1, 0, 1., 1), (1505, 0, 0., 0), (hashed, 0, 0., 0)]
        data = b''.join(item_cache.ENTRY.pack(*row, bytes(128)) for row in records)
        crc = zlib.crc32(data)
        (self.root/'icons.ai1').write_bytes(struct.pack('<4sHHI', b'AIC1', 774, 4, crc)+data)
        audit = dict(protocol=774, summary={'records': 4}, items={'example': {
            'id': 1, 'method': 'special', 'variants': [
                {'method': 'composite', 'present': True, 'resolved': True}]}},
            item_models={f'@{hashed:016x}': {'method': 'material'}})
        (self.root/'items.audit.json').write_text(json.dumps(audit))
        stats = motion.build([], self.root, [None]*4, crc)
        self.assertEqual(stats['unimplemented'], 4)
        for kind in ('special', 'composite', 'material', 'auxiliary'):
            self.assertEqual(stats['unimplemented_'+kind], 1)
        unknown = motion.build([], self.root, [None]*4, crc ^ 1)
        self.assertEqual(unknown['unimplemented_no_recipe'], 4)
        self.assertNotIn('example', json.dumps(stats))

    def test_output_limits_prioritize_unique_variants_before_aliases(self):
        red, blue = 'test:item/red', 'test:item/blue'
        data = texture(red, png(RED*256+GREEN*256), {}) | texture(blue, png(BLUE*256+WHITE*256), {})
        recipes = [direct(red), direct(red), direct(blue)]
        for limit, cap, slots in [('MAX_TRACKS', 2, [0, 2]), ('MAX_TILES', 2, [0, 1]),
                                  ('MAX_STEPS', 3, [0]), ('MAX_TOTAL', 1600, [0]),
                                  ('MAX_RENDERS', 2, [0, 1])]:
            with self.subTest(limit=limit), patch.object(motion, limit, cap):
                a = self.build(recipes, data)
                self.assertEqual(list(a.tracks), slots)
                self.assertEqual(self.stats['limited'], 3-len(slots))
        with patch.object(motion, 'MAX_SECONDS', 0):
            self.assertIsNone(self.build(recipes, data))
            self.assertEqual(self.stats['limited'], 3)

    def test_tall_normalized_sheet_cutouts_and_invisible_animation(self):
        key = 'custom:item/very_tall'
        body = BLACK*256*66+(BLUE+CLEAR)*128+GREEN*256*13
        data = texture(key, png(body)+b'\0', {'frames': [66, 0, 79]})
        data.update(texture('custom:item/repeated', png(RED*512), {}))
        data.update(texture('custom:item/single', png(BLUE*512), {'frames': [1]}))
        a = self.build([direct(key), direct('custom:item/repeated'), direct('custom:item/single')],
                       {}, data)
        self.assertEqual(self.stats['still'], 2)
        self.assertEqual(a.frame(0, 0)[512:], bytes((255, 0))*128)
        self.assertEqual(a.color(0, 0, 1), 0)
        self.assertEqual([a.color(0, t) for t in range(3)], [31, 1, 2016])

    def test_empty_build_and_invalid_base_binding(self):
        self.assertIsNone(self.build([], {}))
        with self.assertRaises(ValueError):
            motion.build([], self.root/'invalid', [], -1)
        with self.assertRaises(ValueError):
            motion.build([], self.root/'invalid', [None]*65536, CRC)
        self.assertFalse((self.root/'invalid').exists())


if __name__ == '__main__':
    unittest.main()
