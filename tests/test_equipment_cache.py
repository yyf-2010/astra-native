"""Private synthetic AGE1 fixtures, never requiring a player or game install."""
import contextlib
import hashlib
import json
import math
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest.mock import patch
import zipfile
import zlib

from tools import asset_cache
from tools import equipment_cache as gear


WHITE = (255, 255, 255, 255)
RED = (255, 0, 0, 255)
BLUE = (0, 0, 255, 255)
CLEAR = (0, 0, 0, 0)
MATERIALS = ('leather', 'copper', 'chainmail', 'iron', 'diamond', 'golden', 'netherite')


def registry():
    # Only the public equipment IDs and the protocol sentinels are needed.
    rows = [dict(name=f'item_{i}', id=i) for i in range(1505)]
    for i, name in ((0, 'air'), (862, 'elytra'), (887, 'turtle_helmet'),
                    (1030, 'slime_ball'), (1034, 'compass')):
        rows[i]['name'] = name
    for n, mat in enumerate(MATERIALS):
        for k, part in enumerate(('helmet', 'chestplate', 'leggings', 'boots')):
            rows[954+n*4+k]['name'] = mat+'_'+part
    return rows


def tag(asset):
    if ':' not in asset:
        asset = 'minecraft:'+asset
    result = 14695981039346656037
    for byte in asset.encode():
        result = (result ^ byte)*1099511628211 % 2**64
    return result | (1 << 63)


def png(color, w=64, h=32):
    def chunk(key, data):
        return struct.pack('>I', len(data))+key+data+struct.pack('>I', zlib.crc32(key+data))
    def pixel(x, y):
        return bytes(color(x, y) if callable(color) else color)
    bitmap = b''.join(b'\0'+b''.join(pixel(x, y) for x in range(w)) for y in range(h))
    header = struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)
    return (b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR', header)+chunk(b'IDAT', zlib.compress(bitmap))+
            chunk(b'IEND', b''))


def definition(name, **layers):
    ns, _, file = name.rpartition(':')
    return {'assets/'+(ns or 'minecraft')+'/equipment/'+file+'.json': {'layers': layers}}


def texture(kind, name, data):
    ns, _, file = name.rpartition(':')
    return {'assets/'+(ns or 'minecraft')+'/textures/entity/equipment/'+kind+'/'+file+'.png': data}


def layer(name, **kwargs):
    return [dict(texture=name, **kwargs)]


class Age:
    def __init__(self, data):
        header = struct.unpack_from('<4sHH5I32sI', data)
        magic, protocol, stride, nr, np, nd, part, size, digest, crc = header
        assert (magic, protocol, stride, part) == (b'AGE1', 774, 24, 844)
        assert len(data)-64 == size == nr*24+np*(8+844)+nd*8
        assert crc == zlib.crc32(data[64:], zlib.crc32(data[:60]))
        self.digest = digest.hex()
        self.crc = crc
        self.entries = {}
        p = 64
        for key, first, count, slot, reserved, radius, vertical in struct.iter_unpack(
                '<QIHBBff', data[p:p+nr*24]):
            assert first+count <= np and slot in (2, 3, 4, 5) and 1 <= count <= 8
            assert not reserved and 0 < radius < 2 and 0 < vertical < 2
            self.entries[key, slot] = list(range(first, first+count))
        assert list(self.entries) == sorted(self.entries) and len(self.entries) == nr
        assert set(range(np)) == set(i for seq in self.entries.values() for i in seq)
        p += nr*24
        self.info = list(struct.iter_unpack('<IHBB', data[p:p+np*8]))
        p += np*8
        self.parts = list(struct.iter_unpack('<18fI384H', data[p:p+np*844]))
        p += np*844
        self.dyes = list(struct.iter_unpack('<H6B', data[p:]))
        used = 0
        for (first, count, role, reserved), model in zip(self.info, self.parts):
            assert first == used and first+count <= nd and not reserved and 0 <= role < 8
            assert all(math.isfinite(v) for v in model[:18]) and min(model[3:6]) > 0
            assert model[18] == int(role == 0)
            for axis in range(3):
                u = model[6+3*axis:9+3*axis]
                other = (axis+1) % 3
                v = model[6+3*other:9+3*other]
                assert abs(sum(t*t for t in u)-1) < 1e-5
                assert abs(sum(a*b for a, b in zip(u, v))) < 1e-5
            patches = self.dyes[first:first+count]
            assert [d[0] for d in patches] == sorted(set(d[0] for d in patches))
            assert all(n < 384 and max(r+x, g+y, b+z) <= 255 for n, r, g, b, x, y, z in patches)
            used += count
        assert used == nd

    def texels(self, i, rgb=None):
        out = list(self.parts[i][19:])
        if rgb is not None:
            first, count, _, _ = self.info[i]
            for index, *row in self.dyes[first:first+count]:
                r, g, b = (a+(b*c+127)//255 for a, b, c in zip(row[:3], row[3:], rgb))
                out[index] = max(1, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
        return out


class GearCacheTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.items = self.root/'items.json'
        self.items.write_text(json.dumps(registry()))
        self.serial = 0

    def build(self, jar, pack=None):
        self.serial += 1
        self.out = self.root/str(self.serial)
        with contextlib.ExitStack() as stack:
            pairs = []
            for name, mapping in (('base.jar', jar), ('visual.zip', pack)):
                if mapping is None:
                    continue
                path = self.root/name
                with zipfile.ZipFile(path, 'w') as z:
                    for key, value in mapping.items():
                        z.writestr(key, value if isinstance(value, bytes) else json.dumps(value))
                a = stack.enter_context(contextlib.closing(asset_cache.Assets(path)))
                pairs.append((a, name.endswith('zip')))
            self.stats = gear.build(pairs, self.items, self.out)
        self.audit = json.loads((self.out/'equipment.audit.json').read_bytes())
        self.assertEqual(self.stats, self.audit['summary'])
        for p in self.out.iterdir():
            self.assertEqual(stat.S_IMODE(p.stat().st_mode), 0o600)
        if not self.stats['records']:
            self.assertFalse((self.out/'equipment.age1').exists())
            return None
        self.raw = (self.out/'equipment.age1').read_bytes()
        age = Age(self.raw)
        self.assertEqual(self.stats['sha256'], hashlib.sha256(self.raw).hexdigest())
        self.assertEqual(self.stats['crc32'], age.crc)
        self.assertEqual(self.audit['registry_sha256'], age.digest)
        self.assertEqual(self.stats['parts'], len(age.parts))
        return age

    def test_official_items_alias_correct_asset_and_slot(self):
        shell = png(lambda x, y: WHITE if y >= 16 or x < 32 else CLEAR)
        jar = {}
        expected = {862: ('elytra', 4), 887: ('turtle_scute', 5)}
        for i, material in enumerate(MATERIALS):
            asset = 'gold' if material == 'golden' else material
            jar.update(definition(asset, humanoid=layer('outer'), humanoid_leggings=layer('inner')))
            for k in range(4):
                expected[954+i*4+k] = asset, 5-k
        jar.update(definition('turtle_scute', humanoid=layer('shell')))
        jar.update(definition('elytra', wings=layer('feather', use_player_texture=True)))
        jar.update(texture('humanoid', 'outer', shell))
        jar.update(texture('humanoid', 'shell', png(lambda x, y: RED if x < 32 and y < 16 else CLEAR)))
        jar.update(texture('humanoid_leggings', 'inner', png(BLUE)))
        jar.update(texture('wings', 'feather', png(RED)))
        a = self.build(jar)
        self.assertEqual((self.stats['default_items'], self.stats['records']), (30, 60))
        self.assertEqual(self.stats['player_texture_fallback'], 1)
        self.assertEqual(self.stats['unique_layers'], 6)
        for item, (name, slot) in expected.items():
            ids = a.entries[item, slot]
            self.assertEqual(ids, a.entries[tag(name), slot])
            self.assertEqual([s for key, s in a.entries if key == item], [slot])
            roles = {a.info[i][2] for i in ids}
            if item == 862:
                self.assertEqual(roles, {6, 7})
            else:
                self.assertEqual(roles, {2: {4, 5}, 3: {1, 4, 5}, 4: {1, 2, 3}, 5: {0}}[slot])
        self.assertNotIn((tag('turtle_scute'), 2), a.entries)
        self.assertNotIn((tag('golden'), 4), a.entries)
        self.assertNotIn((0, 4), a.entries)

    def test_custom_precedence_nested_asset_and_no_private_names(self):
        private = 'custom:folder/private_fixture'
        base = definition('iron', humanoid=layer('metal'))
        base.update(texture('humanoid', 'metal', png(RED)))
        pack = definition(private, wings=layer('custom:private_feather'))
        pack.update(texture('wings', 'custom:private_feather', png(BLUE, 128, 64)))
        pack.update(texture('wings', 'custom:private_unreferenced', png(WHITE)))
        pack.update(texture('humanoid', 'metal', png(BLUE)))
        a = self.build(base, pack)
        self.assertEqual((self.stats['server_assets'], self.stats['server_definitions']), (2, 1))
        self.assertEqual((self.stats['server_png_used'], self.stats['server_png_unreferenced']), (2, 1))
        self.assertEqual(self.audit['unreferenced_server_textures'], {'wings': 1})
        self.assertEqual(set(a.texels(a.entries[966, 5][0])), {0x001f})
        wings = a.entries[tag(private), 4]
        self.assertEqual(len(wings), 2)
        for i in wings:
            self.assertEqual(set(a.texels(i)), {0x001f})
            p = a.parts[i]
            self.assertLess(p[2], p[17])
            self.assertGreater(abs(p[0]), abs(p[15]))
            self.assertEqual(p[0] > 0, a.info[i][2] == 6)
        first = self.raw
        data = (self.out/'equipment.audit.json').read_bytes()
        for needle in (b'private_', b'custom:', b'assets/', b'folder/'):
            self.assertNotIn(needle, data)
            self.assertNotIn(needle, first)
        self.build(base, dict(reversed(list(pack.items()))))
        self.assertEqual(self.raw, first)
        self.assertEqual((self.out/'equipment.audit.json').read_bytes(), data)

    def test_uv_orientation_mirror_pivots_and_second_helmet_shell(self):
        def gradient(x, y):
            return (x*4, y*8, 24, 255)
        base = definition('iron', humanoid=layer('pattern'))
        base.update(texture('humanoid', 'pattern', png(gradient)))
        a = self.build(base)
        head, hat = a.entries[966, 5]
        self.assertGreater(a.parts[hat][3], a.parts[head][3])
        self.assertAlmostEqual(a.parts[head][1]-a.parts[head][16], .12, places=5)
        self.assertEqual(a.parts[hat][15:18], a.parts[head][15:18])
        def color(x, y):
            return ((x*4 >> 3) << 11) | (y*2 << 5) | 3
        expected = ((0, 8), (23, 8), (16, 0), (8, 0), (31, 8), (8, 8))
        self.assertEqual(a.texels(head)[::64], [color(x, y) for x, y in expected])
        self.assertEqual(a.texels(head)[320:328], [color(x, 8) for x in range(8, 16)])
        self.assertEqual(a.texels(hat)[320:328], [color(x, 8) for x in range(40, 48)])
        for slot in (4, 2):
            lhs, rhs = a.entries[967 if slot == 4 else 969, slot][-2:]
            self.assertGreater(a.parts[lhs][0], 0)
            self.assertAlmostEqual(a.parts[lhs][15], -a.parts[rhs][15])
            l, r = a.texels(lhs), a.texels(rhs)
            self.assertEqual(l[:64], r[64:128])
            self.assertEqual(l[64:128], r[:64])
            for p in range(128, 384, 8):
                self.assertEqual(l[p:p+8], r[p:p+8][::-1])
            self.assertLess(r[320], r[327])

    def test_dye_retains_fixed_overlay_alpha_black_and_cutouts(self):
        kind = 'humanoid'
        base = definition('leather', humanoid=[
            dict(texture='plain', dyeable={'color_when_undyed': -6265536}), dict(texture='trim')])
        base.update(texture(kind, 'plain', png(lambda x, y: CLEAR if (x, y) == (11, 8) else WHITE)))
        base.update(texture(kind, 'trim', png(lambda x, y: {
            (8, 8): BLUE, (9, 8): (0, 0, 255, 128), (12, 8): (0, 0, 0, 255)
        }.get((x, y), CLEAR))))
        a = self.build(base)
        part = a.entries[954, 5][0]
        normal = a.texels(part)
        self.assertEqual((normal[320], normal[322], normal[323], normal[324]),
                         (31, (20 << 11) | (25 << 5) | 8, 0, 1))
        self.assertEqual(a.texels(part, (255, 0, 0))[320:325], [31, 0x7810, 0xf800, 0, 1])
        self.assertEqual(a.texels(part, (0, 0, 0))[320:325], [31, 16, 1, 0, 1])
        self.assertGreater(self.stats['dye_texels'], 0)
        self.assertEqual(self.stats['wearable_dyeable'], 1)

    def test_dye_only_optional_layer_and_combined_chest(self):
        pack = definition('unit:combo', wings=layer('unit:dyed', dyeable={}),
                          humanoid=layer('unit:body'))
        pack.update(texture('wings', 'unit:dyed', png(WHITE)))
        pack.update(texture('humanoid', 'unit:body', png(
            lambda x, y: RED if 20 <= x < 28 and y >= 20 else CLEAR)))
        a = self.build({}, pack)
        layers = a.entries[tag('unit:combo'), 4]
        self.assertEqual(len(a.entries), 1)
        self.assertEqual({a.info[i][2] for i in layers}, {1, 6, 7})
        for i in layers:
            if a.info[i][2] == 1:
                self.assertIn(0xf800, a.texels(i, (0, 0, 255)))
            else:
                self.assertEqual(set(a.texels(i)), {0})
                self.assertEqual(set(a.texels(i, (0, 0, 255))), {31})
        self.assertEqual(self.stats['dye_only'], 1)

    def test_definition_and_image_fallback_stay_local_to_one_layer(self):
        jar = definition('iron', humanoid=layer('outer'), humanoid_leggings=layer('inner'))
        jar.update(texture('humanoid', 'outer', png(WHITE)))
        jar.update(texture('humanoid_leggings', 'inner', png(RED)))
        pack = definition('iron', humanoid=layer('absent'), humanoid_leggings=layer('better'))
        pack.update(texture('humanoid', 'outer', png(BLUE)))
        pack.update(texture('humanoid_leggings', 'better', png(WHITE)))
        a = self.build(jar, pack)
        self.assertEqual(set(a.texels(a.entries[966, 5][0])), {31})
        self.assertEqual(set(a.texels(a.entries[968, 3][0])), {0xffff})
        self.assertEqual(self.audit['warnings'], {'unresolved_layer': 1, 'layer_fallback': 1})
        self.assertEqual(self.stats['missing_layers'], 0)
        bad = {'assets/minecraft/equipment/iron.json': b'invalid json'}
        bad.update(texture('humanoid', 'outer', png(BLUE, 32, 32)))
        a = self.build(jar, bad)
        self.assertEqual(set(a.texels(a.entries[966, 5][0])), {0xffff})
        self.assertEqual(self.audit['warnings'], {'invalid_definition': 1, 'invalid_png': 1})
        # Intentional omission in a valid replacement definition wins.
        a = self.build(jar, definition('iron', humanoid=layer('outer')))
        self.assertNotIn((968, 3), a.entries)

    def test_bad_assets_non_actor_and_unreferenced_png(self):
        data = definition('saddle', horse_saddle=layer('underlay'))
        data.update(texture('horse_saddle', 'underlay', png(BLUE, 64, 64)))
        data.update(definition('unit:bad', humanoid=layer('unit:../not_valid')))
        data.update(definition('unit:empty', wings=layer('unit:blank')))
        data.update(texture('wings', 'unit:blank', png(CLEAR)))
        data.update(texture('wings', 'unit:not_mapped', png(RED)))
        data.update(definition('unit:broken', humanoid=[{'texture': 'x', 'dyeable': 'not_valid'}]))
        self.assertIsNone(self.build({}, data))
        self.assertEqual(self.stats['other_assets'], 1)
        self.assertEqual(self.stats['missing_assets'], 2)
        self.assertEqual(self.stats['empty_assets'], 1)
        self.assertEqual(self.stats['missing_layers'], 2)
        self.assertEqual(self.stats['server_png_unreferenced'], 1)
        self.assertNotIn('not_valid', json.dumps(self.audit))

    def test_unavailable_custom_trim_keeps_usable_base(self):
        pack = definition('unit:gear', humanoid=[{'texture': 'unit:absent'}, {'texture': 'unit:body'}])
        pack.update(texture('humanoid', 'unit:body', png(RED)))
        a = self.build({}, pack)
        self.assertEqual((self.stats['missing_layers'], self.stats['compiled_assets']), (1, 1))
        self.assertEqual(self.audit['warnings'], {'unresolved_layer': 1})
        self.assertEqual(set(a.texels(a.entries[tag('unit:gear'), 4][0])), {0xf800})

    def test_registry_binding_limits_and_no_overwrite(self):
        jar = definition('elytra', wings=layer('sheet'))
        jar.update(texture('wings', 'sheet', png(RED)))
        self.build(jar)
        with self.assertRaises(FileExistsError):
            gear.build([], self.items, self.out)
        self.assertEqual((self.out/'equipment.age1').read_bytes(), self.raw)
        with patch.object(gear, 'MAX_BYTES', len(self.raw)-1):
            with self.assertRaisesRegex(ValueError, 'size limit'):
                self.build(jar)
        self.assertFalse((self.out/'equipment.age1').exists())
        bad = registry()
        bad[954]['id'], bad[955]['id'] = 955, 954
        self.items.write_text(json.dumps(bad))
        with self.assertRaisesRegex(ValueError, '774'):
            self.build(jar)
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main()
