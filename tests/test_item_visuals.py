"""Offline visual-cache tests. All resources are generated in memory."""
import io
import json
import math
from pathlib import Path
import stat
import struct
import tempfile
import unittest
import zipfile
import zlib

from tools import item_cache as cache, item_visuals as visual


RED = b'\xff\x00\x00\xff'
GREEN = b'\x00\xff\x00\xff'
BLUE = b'\x00\x00\xff\xff'
WHITE = b'\xff'*4
CLEAR = b'\x00'*4


def tag(ref):
    return '@%016x' % cache.hash_key(ref)


def png(w, h, pixels, empty_crc=False):
    def chunk(name, data):
        crc = 0 if empty_crc else zlib.crc32(name+data)
        return struct.pack('>I', len(data))+name+data+struct.pack('>I', crc)
    if len(pixels) == 4:
        pixels *= w*h
    assert len(pixels) == w*h*4
    body = b''.join(b'\0'+pixels[start:start+w*4] for start in range(0, len(pixels), w*4))
    header = struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)
    return (b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR', header)+chunk(b'IDAT', zlib.compress(body))+
            chunk(b'IEND', b''))


def leaf(ref, *tints):
    return dict(type='minecraft:model', model=ref, tints=list(tints))


def number(cuts, fallback=None, **kwargs):
    return dict(type='minecraft:range_dispatch', property='minecraft:custom_model_data',
                entries=[dict(threshold=n, model=m) for n, m in cuts], fallback=fallback, **kwargs)


def option(labels, result, fallback=None):
    return dict(type='select', property='custom_model_data',
                cases=[dict(when=labels, model=result)], fallback=fallback)


class MeshTests(unittest.TestCase):
    def test_displays_share_the_sprite_selector_and_private_indices(self):
        from tools import item_meshes as meshes
        a = Archive()
        a.model('demo:block/panel', textures={'front': 'demo:block/ink'},
                elements=[{'from': [0, 0, 8], 'to': [16, 16, 8],
                           'faces': {d: {'texture': '#front', 'tintindex': 1} for d in ('north','south')}}],
                display={'ground': {'translation': [1, 2, 3], 'scale': [.5]*3}})
        a.texture('demo:block/ink', WHITE)
        a.model('demo:block/template', elements=[{'from':[0]*3, 'to':[16]*3,
                'faces':{'south':{'texture':'#unset'}}}])
        a.item('sample_1', number([(5, leaf('demo:block/panel',
               dict(type='constant', value=255),dict(type='constant', value=0x00ff00)))],
               a.sprite('sample_plain', RED)))
        a.item('demo:block/ink', a.sprite('demo:other', BLUE))
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            builder = meshes.MeshBuilder([(a, True)])
            cache.build([(a, True)], registry(out), out, builder)
            data = (out/'objects.abq').read_bytes()
            audit = json.loads((out/'objects.audit.json').read_bytes())
            icons = (out/'icons.ai1').read_bytes()
            magic, ver, stride, checksum, count, profiles, crc = meshes.HEADER.unpack_from(data)
            self.assertEqual((magic, ver, stride), (b'AOB1', 774, 432))
            self.assertEqual(checksum, zlib.crc32(icons[12:]))
            self.assertEqual(crc, zlib.crc32(data[24:]))
            self.assertEqual(audit['aliases'][tag('demo:block/ink')]['status'], 'existing')
            self.assertEqual(audit['aliases'][tag('demo:block/template')]['status'], 'unbound_template')
            self.assertNotIn('demo:', json.dumps(audit))
            self.assertEqual(data[24+4*count+stride*profiles:][:4], b'ABQ1')
            self.assertEqual(audit['selectors'][0][0], 'sprite')
            self.assertEqual(audit['selectors'][1][0], 'mesh')
            i = struct.unpack_from('<I', data, 28)[0]
            pose = meshes.POSE.unpack_from(data, 24+4*count+stride*i+7*48)
            self.assertEqual((pose[0],pose[4],pose[8]), (.5,)*3)
            self.assertEqual(pose[9:], (1/16,2/16,3/16))
            self.assertEqual(builder.summary['meshes'], 3)
            self.assertEqual(builder.summary['models'], 2)
            self.assertIn(struct.pack('<H', 0x07e0)*256, data)

    def test_invalid_transform_is_bounded(self):
        from tools import item_meshes as meshes
        pose = meshes.POSE.unpack(meshes._pose(dict(rotation=['bad']*3,
                translation=[2048,0,0],scale=[10, 0, -.5]), True))
        self.assertEqual((pose[0],pose[4],pose[8],pose[9]),(4,0,-.5,-5))


class Archive:
    def __init__(self):
        self.members = {}

    def read(self, name):
        return self.members[name]

    def item(self, name, node):
        self.members[cache.asset('items', cache.resource(name))] = json.dumps({'model': node}).encode()

    def model(self, name, **node):
        self.members[cache.asset('models', cache.resource(name))] = json.dumps(node).encode()

    def texture(self, name, color, w=16, h=16, animation=None):
        path = cache.asset('textures', cache.resource(name), '.png')
        self.members[path] = png(w, h, color)
        if animation is not None:
            self.members[path+'.mcmeta'] = json.dumps(dict(animation=animation)).encode()

    def sprite(self, name, data):
        self.model(name, textures={'layer0': name})
        self.texture(name, data)
        return leaf(name)


def registry(folder):
    path = folder/'items.json'
    rows = [dict(id=n, name='sample_'+str(n)) for n in range(1505)]
    for name, n in (('air', 0), ('slime_ball', 1030), ('compass', 1034)):
        rows[n]['name'] = name
    path.write_text(json.dumps(rows))
    return path


class FrameTests(unittest.TestCase):
    def test_strip_and_explicit_frame_order(self):
        raw = png(16, 48, RED*256+GREEN*256+BLUE*256)
        pic, plan = visual.frame(raw)
        self.assertEqual((pic, plan['mode']), ((16, 16, RED*256), 'strip'))
        for frames in ([2, 1], [{'index': 2, 'time': 3}, 0], [90, False, -1, 2]):
            pic, plan = visual.frame(raw, {'frames': frames})
            self.assertEqual(pic, (16, 16, BLUE*256))
            self.assertEqual((plan['index'], plan['count']), (2, 3))

    def test_sheet_and_invalid_metadata(self):
        raw = png(4, 4, (RED*2+GREEN*2)*2+(BLUE*2+WHITE*2)*2)
        pic, plan = visual.frame(raw, {'width': 2, 'height': 2, 'frames': [3]})
        self.assertEqual(pic, (2, 2, WHITE*4))
        self.assertEqual(plan['index'], 3)
        pic, plan = visual.frame(raw, {'width': 0, 'height': -1})
        self.assertEqual((pic[0], plan['mode']), (4, 'invalid_size'))
        pic, plan = visual.frame(raw, {'frames': [True, 4, -1]})
        self.assertEqual(plan['mode'], 'invalid_frame')

    def test_tall_sheet_and_transparency(self):
        raw = png(128, 2560, RED*(128*2432)+GREEN*(128*128))
        pic, plan = visual.frame(raw, {'frames': [19]})
        self.assertEqual(pic, (128, 128, GREEN*(128*128)))
        self.assertEqual(plan['index'], 19)
        self.assertEqual(plan['count'], 20)
        self.assertEqual(cache.icon(png(16, 16, CLEAR)), (bytes(128), bytes(512)))
        thin = png(16, 16, BLUE+CLEAR*255)
        small, detail = cache.icon(thin)
        self.assertEqual((small[:2], detail[:2]), (b'\x1f\0', b'\x1f\0'))

    def test_strip_predictor_crosses_frame_boundary(self):
        # Every scanline copies its predecessor using the PNG Up filter.
        body = b'\0'+BLUE*16+(b'\x02'+bytes(64))*1279
        data = (b'\x89PNG\r\n\x1a\n'+visual._chunk(b'IHDR', struct.pack('>IIBBBBB', 16, 1280, 8, 6, 0, 0, 0))
                + visual._chunk(b'IDAT', zlib.compress(body))+visual._chunk(b'IEND', b''))
        pic, selection = visual.frame(data, {'frames': [{'index': 79}]})
        self.assertEqual(selection['index'], 79)
        self.assertEqual(pic[2], BLUE*256)
        prev = bytes((12, 2, 240))
        cases = ((1, (5, 5, 5), (5, 10, 15)), (2, (1, 2, 3), (13, 4, 243)),
                 (3, (1, 2, 3), (7, 6, 126)), (4, (1, 2, 3), (13, 4, 243)))
        for mode, encoded, expected in cases:
            self.assertEqual(visual._previous_row(bytes((mode, *encoded)), prev, 1), bytes(expected))

    def test_local_png_normalization_is_narrow(self):
        data = png(16, 16, RED, empty_crc=True)
        with self.assertRaises(ValueError):
            visual.frame(data)
        pic, plan = visual.frame(data, pack=True)
        self.assertEqual((pic[2], plan['normalization']), (RED*256, 'zero_crcs'))
        valid = png(16, 16, GREEN)
        pic, plan = visual.frame(valid+b'ignored', pack=True)
        self.assertEqual((pic[2], plan['normalization']), (GREEN*256, 'after_iend'))
        for broken in (valid[:-1], valid[:29]+bytes(4)+valid[33:], valid[:-1]+b'\x00'):
            with self.assertRaises(ValueError):
                visual.frame(broken, pack=True)


class RenderingTests(unittest.TestCase):
    def setUp(self):
        self.archive = Archive()
        self.source = cache.Sources([(self.archive, True)])
        self.addCleanup(self.source.close)

    def test_child_material_alias_tints_and_layer_order(self):
        a = self.archive
        a.model('item/base', textures={'layer0': '#primary', 'layer1': 'item/overlay',
                                       'primary': 'item/bad', 'particle': 'item/bad'})
        a.model('item/child', parent='item/base', textures={'primary': 'item/cloth'})
        a.texture('item/cloth', WHITE)
        a.texture('item/overlay', CLEAR*128+WHITE*128)
        pic = self.source.render(leaf('item/child', {'type': 'dye', 'default': -65536},
                                      {'type': 'minecraft:custom_model_data', 'default': [0, 0, 1]}))
        self.assertEqual(pic.rgba, RED*128+BLUE*128)
        self.assertEqual(pic.dynamic, {'dye_color', 'custom_model_data_color'})
        self.assertEqual(len(pic.models), 2)
        self.assertFalse(pic.missing)

    def test_tint_cache_and_grass_lookup(self):
        self.archive.sprite('item/light', WHITE)
        self.archive.texture('colormap/grass', RED+BLUE+GREEN+WHITE, 2, 2)
        red = self.source.render(leaf('item/light', dict(type='grass', temperature=1, downfall=1)))
        green = self.source.render(leaf('item/light', dict(type='map_color', default=0x00ff00)))
        blue = self.source.render(leaf('item/light', dict(type='potion', default=-16776961)))
        self.assertEqual([p.rgba for p in (red, green, blue)], [RED*256, GREEN*256, BLUE*256])
        self.assertEqual(self.source.render(leaf('item/light')).rgba, WHITE*256)

    def test_composite_and_alpha(self):
        a = self.archive
        node = dict(type='minecraft:composite', models=[
            a.sprite('item/red', RED), a.sprite('item/blue', b'\x00\x00\xff\x80')])
        picture = cache.Selector(self.source, node).draw()
        self.assertEqual(picture.rgba, bytes((127, 0, 128, 255))*256)
        self.assertEqual(picture.method, 'composite')

    def test_blank_layer_never_hides_a_visible_layer_or_covers_a_missing_one(self):
        a = self.archive
        a.texture('item/blank', b'\xff\x12\xab\0')
        a.texture('item/paint', GREEN)
        a.model('item/mixed', textures=dict(layer0='item/blank', layer1='item/paint'))
        a.model('item/broken', textures=dict(layer0='item/absent', layer1='item/blank'))
        self.assertEqual(self.source.render(leaf('item/mixed')).rgba, GREEN*256)
        broken = self.source.render(leaf('item/broken'))
        self.assertFalse(broken.valid())
        self.assertFalse(broken.transparent)
        self.assertIn('missing_layer', broken.reasons)

    def test_offscreen_projection_is_not_an_explicit_blank(self):
        self.archive.texture('item/paint', GREEN)
        self.archive.model('item/edge', elements=[{'faces': {'north': {'texture': '#front'}}}],
                           textures=dict(front='item/paint'))
        p = self.source.render(leaf('item/edge'))
        self.assertTrue(p.valid())
        self.assertFalse(p.transparent)
        self.assertIn('empty_geometry', p.reasons)

    def test_virtual_trim_palette_and_inactive_branch(self):
        a = self.archive
        a.sprite('item/base', BLUE)
        a.model('item/trimmed', textures=dict(layer0='item/base', layer1='trims/items/helmet_trim_gold'))
        a.texture('trims/items/helmet_trim', CLEAR*128+RED*128)
        a.texture('trims/color_palettes/trim_palette', RED, 1, 1)
        a.texture('trims/color_palettes/gold', GREEN, 1, 1)
        node = dict(type='select', property='trim_material', fallback=leaf('item/base'),
                    cases=[dict(when='gold', model=leaf('item/trimmed'))])
        selector = cache.Selector(self.source, node)
        self.assertEqual(selector.draw().rgba, BLUE*256)
        count, alternatives = selector.alternatives(node)
        self.assertEqual((count, len(alternatives)), (2, 1))
        self.assertEqual(alternatives[0]['adjustments'], ['palette'])
        self.assertFalse(alternatives[0]['fallback'])
        self.assertEqual(self.source.render(leaf('item/trimmed')).rgba, BLUE*128+GREEN*128)

    def test_elements_ignore_particle_and_respect_bare_key_and_uv_rotation(self):
        a = self.archive
        a.texture('item/cloth', (RED*8+GREEN*8)*16)
        a.texture('item/other', BLUE)
        face = dict(texture='all', uv=[0, 0, 16, 16], rotation=90)
        a.model('item/shape', gui_light='front',
                textures=dict(all='item/cloth', particle='item/other'),
                elements=[{'from': [0, 0, 0], 'to': [16, 16, 16], 'faces': {'south': face}}])
        pic = self.source.render(leaf('item/shape'))
        self.assertEqual(pic.rgba, RED*128+GREEN*128)
        self.assertEqual(pic.method, 'elements')
        self.assertNotIn('minecraft:item/other', pic.textures)

    def test_geometry_origin_rotation_and_reframing(self):
        a = self.archive
        a.texture('block/a', WHITE)
        faces = {side: {'texture': '#top', 'tintindex': 0} for side in ('south', 'up', 'east')}
        box = {'from': [0, 0, 0], 'to': [16, 16, 16], 'faces': faces,
               'rotation': {'axis': 'z', 'origin': [8, 8, 8], 'angle': 22.5, 'rescale': True}}
        a.model('block/moved', textures={'top': 'block/a'}, elements=[box],
                display={'gui': {'rotation': [25, -30, 0], 'translation': [0, -40, 0]}})
        pic = self.source.render(leaf('block/moved', dict(type='constant', value=0x00ff00)))
        self.assertEqual(pic.adjustments, {'fit_gui'})
        self.assertEqual(pic.method, 'elements')
        self.assertGreater(sum(x > 0 for x in pic.rgba[1::4]), 70)
        self.assertFalse(any(pic.rgba[0::4]))
        self.assertFalse(any(pic.rgba[2::4]))

    def test_entity_atlas_and_banner_colors(self):
        a = self.archive
        a.texture('entity/banner_base', WHITE, 64, 64)
        a.texture('entity/banner/base', WHITE, 64, 64)
        a.texture('entity/skeleton/skeleton', (CLEAR*8+GREEN*8+CLEAR*48)*32, 64, 32)
        def special(renderer, **extra):
            return self.source.render(dict(type='special', base='item/template',
                                           model=dict(type='minecraft:'+renderer, **extra)))
        red = special('banner', color='red')
        blue = special('banner', color='blue')
        skull = special('head', kind='skeleton')
        self.assertTrue(red.valid() and blue.valid() and skull.valid())
        self.assertNotEqual(red.rgba, blue.rgba)
        self.assertIn('minecraft:entity/skeleton/skeleton', skull.textures)

    def test_cyclic_parent_and_texture_fail_closed(self):
        self.archive.model('item/loop', parent='item/loop', textures={'layer0': '#a', 'a': '#a'})
        pic = self.source.render(leaf('item/loop'))
        self.assertFalse(pic.valid())
        self.assertIn('parent_cycle', pic.reasons)
        self.assertIsNone(cache.resource('bad:../item/unsafe'))


class SelectorTests(unittest.TestCase):
    def setUp(self):
        a = self.archive = Archive()
        self.red = a.sprite('item/r', RED)
        self.green = a.sprite('item/g', GREEN)
        self.blue = a.sprite('item/b', BLUE)
        self.source = cache.Sources([(a, True)])
        self.addCleanup(self.source.close)

    def test_default_is_not_a_selected_state(self):
        raw = number([(1, self.red)], number([(0, self.blue)], self.green))
        sel = cache.Selector(self.source, raw)
        self.assertEqual(sel.draw().rgba, GREEN*256)
        self.assertEqual(sel.draw(0).rgba, BLUE*256)
        self.assertEqual(sel.draw(1).rgba, RED*256)
        sel = cache.Selector(self.source, option(['x'], self.red))
        self.assertFalse(sel.draw().valid())
        self.assertEqual(sel.draw(tag=cache.hash_key('x')).rgba, RED*256)

    def test_nested_threshold_shadowing_and_scaling(self):
        inner = number([(30, self.blue), (-2, self.green), (6, self.blue)], self.red, scale=2)
        root = number([(10, self.green), (3, self.red)], inner)
        sel = cache.Selector(self.source, root)
        self.assertEqual(sel.numbers, {-1., 3., 10.})
        expected = [RED, GREEN, GREEN, RED, GREEN, GREEN]
        for n, color in zip((-2, -1, 2.75, 3, 10, 15), expected):
            self.assertEqual(sel.draw(n).rgba, color*256)
        self.assertEqual(cache._threshold(1, 2), .5)
        self.assertIsNone(cache._threshold(float('inf'), 1))
        self.assertIsNone(cache._threshold(4, 0))

    def test_scaled_threshold_uses_first_matching_float32(self):
        # Both floats around the rounded quotient can yield the same
        # float32 product. Native lookup must include the lower neighbor.
        for t, factor in ((.05, .9), (.07, 5), (-.07, 5), (-1.1, .3), (1, 3)):
            with self.subTest(t=t, scale=factor):
                cut = cache._threshold(t, factor)
                bits = struct.unpack('<I', struct.pack('<f', cut))[0]
                prev = struct.unpack('<f', struct.pack('<I', bits+1 if cut < 0 else bits-1))[0]
                f32 = lambda v: struct.unpack('<f', struct.pack('<f', v))[0]
                self.assertLess(f32(prev*f32(factor)), f32(t))
                self.assertGreaterEqual(f32(cut*f32(factor)), f32(t))

    def test_gui_display_context_and_false_branch(self):
        nested = dict(type='condition', property='using_item', on_true=self.blue,
                      on_false=option(['m', 'n'], self.green, self.red))
        node = dict(type='select', property='minecraft:display_context',
                    cases=[dict(when=['ground', 'gui'], model=nested)], fallback=self.blue)
        sel = cache.Selector(self.source, node)
        self.assertEqual(sel.draw().rgba, RED*256)
        self.assertEqual(sel.tags, {cache.hash_key('m'), cache.hash_key('n')})
        self.assertEqual(sel.draw(tag=cache.hash_key('n')).rgba, GREEN*256)

    def test_flags_and_higher_indices_do_not_claim_float_zero(self):
        flag = dict(type='condition', property='custom_model_data', on_true=self.red,
                    on_false=dict(type='condition', property='has_component', on_true=self.green,
                                  on_false=self.blue))
        node = number([(0, self.green)], flag, index=1)
        sel = cache.Selector(self.source, node)
        self.assertFalse(sel.numbers)
        self.assertEqual(sel.draw(1).rgba, BLUE*256)
        self.assertIn('custom_model_data_flag', sel.dynamic)
        self.assertIn('custom_model_data_index', sel.dynamic)

    def test_legacy_override_only_without_modern_predicate(self):
        self.archive.model('item/old', textures={'layer0': 'item/r'}, overrides=[
            dict(predicate={'custom_model_data': 2}, model='item/g'),
            dict(predicate={'custom_model_data': 3, 'cast': 1}, model='item/b')])
        old = leaf('item/old')
        selector = cache.Selector(self.source, old)
        self.assertEqual(selector.numbers, {2.})
        self.assertEqual(selector.draw(3).rgba, GREEN*256)
        modern = cache.Selector(self.source, number([(5, self.blue)], old))
        self.assertEqual(modern.numbers, {5.})
        self.assertEqual(modern.draw(3).rgba, RED*256)

    def test_option_hash_is_utf8_and_has_native_byte_limit(self):
        self.assertEqual(cache.hash_key('minecraft:slime_ball'), 0xb29ab93599e0383e)
        self.assertEqual(cache.hash_key('selected'), 0x83c44f5a1b0581d4)
        self.assertEqual(cache.hash_key('变化'), 0xe8b6e295df5a78d0)
        labels = ['x'+str(n) for n in range(25)] + ['变'*80, '变'*81, None, '', '\udfff']
        sel = cache.Selector(self.source, option(labels, self.green, self.blue))
        self.assertEqual(len(sel.tags), 26)
        self.assertEqual(sel.draw(tag=cache.hash_key('变'*80)).rgba, GREEN*256)
        self.assertEqual(sel.draw(tag=cache.hash_key('变'*81)).rgba, BLUE*256)


class CacheTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        cls.registry = registry(out)
        pack, stock = Archive(), Archive()
        red = stock.sprite('item/base', RED)
        green = pack.sprite('local:item/green', GREEN)
        blue = pack.sprite('local:item/blue', BLUE)
        stock.item('slime_ball', red)
        # Longer than the previous 256-entry cap, reversed and non-unit scale.
        thresholds = [(2*n, green if n % 2 else blue) for n in range(310)]
        thresholds[6] = (12, leaf('local:item/missing'))
        pack.model('local:item/missing', textures={'layer0': 'local:item/absent'})
        pack.item('slime_ball', number(list(reversed(thresholds)), scale=2))
        stock.item('compass', leaf('item/shared'))
        stock.model('item/shared', textures={'layer0': 'item/animated'})
        stock.texture('item/animated', RED*256+GREEN*256, 16, 32, {'frames': [1]})
        # No pack mcmeta: a vanilla frame order must not be borrowed.
        pack.texture('item/animated', BLUE*256+RED*256, 16, 32)
        pack.item('local:menu', option(['selected', 'private-option'], green, blue))
        pack.item('local:other', number([(15, green)], blue))
        pack.item('local:frame', leaf('local:item/anim'))
        pack.model('local:item/anim', textures={'layer0': 'local:item/anim'})
        pack.texture('local:item/anim', RED*256+GREEN*256, 16, 32, {'frames': [{'index': 1}]})
        pack.item('local:unavailable', leaf('local:item/missing'))
        for name in cache.CRAFTING:
            stock.texture('block/'+name, WHITE)
        # Exercise a real independent ZipFile alongside a duck-typed index.
        raw = io.BytesIO()
        with zipfile.ZipFile(raw, 'w') as z:
            for key, data in pack.members.items():
                z.writestr(key, data)
        with zipfile.ZipFile(raw) as z:
            cls.summary = cache.build(iter([(stock, False), (z, True)]), cls.registry, out)
        cls.base = (out/'icons.ai1').read_bytes()
        cls.detail = (out/'icons.hd1').read_bytes()
        cls.entries = list(cache.ENTRY.iter_unpack(cls.base[12:]))
        cls.audit_path = out/'items.audit.json'
        cls.audit = json.loads(cls.audit_path.read_bytes())

    def lookup(self, key, number=None, option=0):
        # Same ascending-key/last-matching-threshold rule as preview_icon().
        result = None
        for n, (model, tag, threshold, kind, small) in enumerate(self.entries):
            if key != model:
                continue
            if not kind or kind == 1 and number is not None and threshold <= number or kind == 2 and tag == option:
                idx = struct.unpack_from('<H', self.detail, 16+2*n)[0]
                hd = 16+2*len(self.entries)+512*idx
                result = struct.unpack_from('<H', small)[0]
                self.assertEqual(result, struct.unpack_from('<H', self.detail, hd)[0])
                if kind == 2:
                    break
        return result

    def test_abi_and_atlas_dedup(self):
        n = len(self.entries)
        crc = zlib.crc32(self.base[12:])
        self.assertEqual(cache.ENTRY.size, 152)
        self.assertEqual(struct.unpack_from('<4sHHI', self.base), (b'AIC1', 774, n, crc))
        self.assertEqual(struct.unpack_from('<4sHHII', self.detail),
                         (b'AHD1', 774, n, crc, zlib.crc32(self.detail[16:])))
        self.assertEqual(len(self.detail), 16+2*n+4*512)
        self.assertEqual(self.summary['records'], n)
        self.assertEqual(self.summary['variants'], 313)
        self.assertEqual(self.summary['icons'], 2)
        self.assertEqual(len(set(row[:4] for row in self.entries)), n)
        self.assertEqual(self.entries, sorted(self.entries, key=lambda x: (x[0], x[3], x[1], x[2])))
        for key, tag, threshold, kind, data in self.entries:
            self.assertTrue(key and math.isfinite(threshold) and any(data))
            self.assertEqual(kind == 2, bool(tag))
        for n in range(1505, 1509):
            self.assertEqual(self.lookup(n), 0xffff)

    def test_numeric_id_and_model_hash_agree_across_missing_variant(self):
        for key in (1030, cache.hash_key('minecraft:slime_ball')):
            for value, color in ((None, 0xf800), (-1, 0xf800), (0, 31), (5.5, 0x7e0),
                                 (6, 0xf800), (6.9, 0xf800), (7, 0x7e0), (309, 0x7e0)):
                self.assertEqual(self.lookup(key, number=value), color)
        self.assertEqual(self.lookup(1034), 31)
        self.assertEqual(self.lookup(cache.hash_key('local:frame')), 0x7e0)

    def test_string_and_model_only_entries(self):
        menu = cache.hash_key('local:menu')
        self.assertEqual(self.lookup(menu), 31)
        self.assertEqual(self.lookup(menu, option=cache.hash_key('selected')), 0x7e0)
        self.assertEqual(self.lookup(cache.hash_key('local:other'), number=15), 0x7e0)
        self.assertIsNone(self.lookup(cache.hash_key('local:unavailable')))

    def test_private_visual_report(self):
        audit = self.audit
        self.assertEqual(stat.S_IMODE(self.audit_path.stat().st_mode), 0o600)
        self.assertNotIn(b'private-option', self.audit_path.read_bytes())
        self.assertNotIn(b'local:', self.audit_path.read_bytes())
        self.assertNotIn(str(self.registry.parent).encode(), self.audit_path.read_bytes())
        self.assertEqual(len(audit['items']), 1505)
        self.assertFalse(audit['items']['air']['present'])
        row = audit['items']['slime_ball']
        self.assertTrue(row['server_override'])
        self.assertEqual(row['variant_count'], 310)
        self.assertEqual(row['resolved_variant_count'], 309)
        self.assertIn('vanilla_definition', row['reasons'])
        self.assertEqual(row['variants'][6]['fallback_to'], 'base')
        self.assertEqual(row['variants'][6]['missing_textures'], [tag('local:item/absent')])
        self.assertEqual(audit['static_frames'][tag('local:item/anim')]['index'], 1)
        self.assertEqual(audit['static_frames']['minecraft:item/animated']['mode'], 'strip')
        self.assertEqual(audit['item_models'][tag('local:menu')]['variant_count'], 2)
        self.assertTrue(audit['shared_item_models'])
        self.assertTrue(audit['shared_variant_icons'])


class TransparentOverrideTests(unittest.TestCase):
    def test_transparent_model_and_selector_block_all_fallbacks(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            pack, stock = Archive(), Archive()
            ordinary = stock.sprite('item/ordinary', RED)
            stock.item('slime_ball', ordinary)
            stock.sprite('item/blank', BLUE)
            pack.texture('item/blank', b'\x10\xff\x90\0')
            pack.model('item/blank', textures=dict(layer0='item/blank', particle='item/ordinary'))
            blank = leaf('item/blank')
            pack.item('local:hidden', blank)
            pack.item('local:missing', leaf('item/not_present'))
            pack.item('slime_ball', number([(1, blank), (2, leaf('item/not_present'))], ordinary))
            result = cache.build([(pack, True), (stock, False)], registry(out), out)
            rows = list(cache.ENTRY.iter_unpack((out/'icons.ai1').read_bytes()[12:]))
            detail = (out/'icons.hd1').read_bytes()
            blanks = []
            for n, (key, _, threshold, kind, small) in enumerate(rows):
                idx = struct.unpack_from('<H', detail, 16+2*n)[0]
                pos = 16+2*len(rows)+512*idx
                hd = detail[pos:pos+512]
                if key == cache.hash_key('local:hidden') or (kind == 1 and threshold == 1):
                    blanks.append(key)
                    self.assertEqual(small, bytes(128))
                    self.assertEqual(hd, bytes(512))
                else:
                    self.assertTrue(any(small) and any(hd))
            self.assertCountEqual(blanks, [cache.hash_key('local:hidden'),
                                           cache.hash_key('minecraft:slime_ball'), 1030])
            audit = json.loads((out/'items.audit.json').read_bytes())
            model = audit['item_models'][tag('local:hidden')]
            row = audit['items']['slime_ball']
            for entry in (model, row['variants'][0]):
                self.assertTrue(entry['present'] and entry['transparent'])
                self.assertFalse(entry['fallback'] or entry['reasons'])
            self.assertTrue(row['variants'][1]['fallback'])
            self.assertFalse(row['variants'][1]['transparent'])
            for key in ('transparent_models', 'missing_models', 'transparent_variants', 'missing_variants'):
                self.assertEqual(audit['summary'][key], 1)
                self.assertEqual(result[key], 1)


if __name__ == '__main__':
    unittest.main()
