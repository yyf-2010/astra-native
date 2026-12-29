"""Offline, synthetic protocol-774 pack stacks. No user resources required."""
from contextlib import closing
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import warnings
import zipfile
import zlib

from test_block_cache import fixture, model, normal
from test_equipment_cache import registry
from test_item_visuals import BLUE, CLEAR, GREEN, RED, leaf, number, option, png
from tools import item_cache, pack_compile as worker


ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT/'build/packworker28'
BASE = 'assets/minecraft/'
SPRITE = 'assets/demo/textures/item/swatch.png'
MODEL = 'assets/demo/models/item/swatch.json'
MENU = 'assets/demo/items/menu.json'


def archive(path, entries, *, stored=False):
    with zipfile.ZipFile(path, 'w', compression=zipfile.ZIP_STORED if stored else zipfile.ZIP_DEFLATED) as z:
        for key, value in entries.items():
            z.writestr(key, value if isinstance(value, bytes) else json.dumps(value))
    return path


def icons(folder):
    raw = (folder/'icons.ai1').read_bytes()
    magic, version, count, crc = struct.unpack_from('<4sHHI', raw)
    assert (magic, version, len(raw), crc) == (b'AIC1', 774, 12+count*152, zlib.crc32(raw[12:]))
    detail = (folder/'icons.hd1').read_bytes()
    assert struct.unpack_from('<4sHHII', detail) == (b'AHD1', 774, count, crc, zlib.crc32(detail[16:]))
    slots = {}
    for i, (key, tag, threshold, kind, tile) in enumerate(struct.iter_unpack('<QQfI128s', raw[12:])):
        j, = struct.unpack_from('<H', detail, 16+i*2)
        offset = 16+count*2+j*512
        assert offset+512 <= len(detail)
        slots[key, kind, tag, threshold] = (i, struct.unpack_from('<H', tile)[0],
                                           struct.unpack_from('<H', detail, offset)[0])
    assert len(slots) == count
    return slots, crc


def tracks(path, checksum, slots):
    data = path.read_bytes()
    h = struct.unpack_from('<4sHH6I', data)
    assert h[:5] == (b'ABA1', 774, 16, checksum, slots)
    assert h[-1] == zlib.crc32(data[32:], zlib.crc32(data[:28]))
    assert len(data) == 32+16*h[5]+8*h[6]+768*h[7]
    return {row[0] for row in struct.iter_unpack('<IIHHI', data[32:32+16*h[5]])}


class CompilerTests(unittest.TestCase):
    def setUp(self):
        WORK.mkdir(mode=0o700, parents=True, exist_ok=True)
        tmp = tempfile.TemporaryDirectory(dir=WORK)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.base = self.root/'base'
        self.base.mkdir(mode=0o700)
        self.output = self.directory('out')
        (self.base/'items.json').write_text(json.dumps(registry()))
        (self.base/'blocks.json').write_text(json.dumps({'minecraft:stone': {'states': [{'id': 1}]}}))
        (self.base/'registries.json').write_text(json.dumps({
            'minecraft:villager_type': {'entries': {'minecraft:plains': {'protocol_id': 0}}},
            'minecraft:villager_profession': {'entries': {'minecraft:none': {'protocol_id': 0}}}}))
        self.vanilla = {BASE+'items/compass.json': {'model': leaf('demo:item/base')},
                        'assets/demo/models/item/base.json': {'textures': {'layer0': 'demo:item/base'}},
                        'assets/demo/textures/item/base.png': png(16, 16, RED)}
        archive(self.base/'vanilla.zip', self.vanilla)

    def directory(self, name):
        out = self.root/name
        out.mkdir(mode=0o700)
        return out

    def cli(self, *packs, success=True):
        cmd = [sys.executable, '-B', str(ROOT/'tools/pack_compile.py'),
               '--base', str(self.base), '--output', str(self.output)]
        for path in packs:
            cmd.extend(('--pack', str(path)))
        proc = subprocess.run(cmd, cwd=self.root, capture_output=True, timeout=30)
        self.assertEqual(proc.returncode, 0 if success else 1, proc.stderr)
        self.assertNotIn(str(self.root).encode(), proc.stdout+proc.stderr)
        self.assertNotIn(b'demo:', proc.stdout+proc.stderr)
        if not success:
            self.assertEqual(list(self.output.iterdir()), [])
            self.assertFalse(proc.stdout)
            return json.loads(proc.stderr)['error']
        self.assertFalse(proc.stderr)
        result = json.loads(proc.stdout)
        self.assertEqual(sorted(result['files']), sorted(p.name for p in self.output.iterdir()))
        for path in self.output.iterdir():
            self.assertIn(path.name, worker.OUTPUTS)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        return result

    def test_stack_priority_menu_cmd_transparency_and_invalid_interval(self):
        swatch, default = leaf('demo:item/swatch'), leaf('demo:item/base')
        old = archive(self.root/'old.pack', {
            SPRITE: png(16, 16, BLUE), MODEL: {'textures': {'layer0': 'demo:item/swatch'}},
            BASE+'items/slime_ball.json': {'model': number([(5, swatch), (8, leaf('demo:missing'))],
                                                           default)},
            MENU: {'model': option(['alpha', 'beta'], swatch, default)},
            'assets/demo/items/empty.json': {'model': leaf('demo:item/clear')},
            'assets/demo/models/item/clear.json': {'textures': {'layer0': 'demo:item/clear'}},
            'assets/demo/textures/item/clear.png': png(16, 16, CLEAR)})
        new = archive(self.root/'new.pack', {SPRITE: png(16, 16, GREEN)}, stored=True)
        report = self.cli(old, new)
        self.assertEqual(report['files'], ['icons.ai1', 'icons.hd1'])
        self.assertEqual(report['items']['missing_variants'], 1)
        self.assertEqual(report['items']['transparent_models'], 1)
        rows, _ = icons(self.output)
        tag = item_cache.hash_key
        for key in (1030, tag('minecraft:slime_ball')):
            self.assertEqual(rows[key, 0, 0, 0][1:], (0xf800,)*2)
            self.assertEqual(rows[key, 1, 0, 5][1:], (0x07e0,)*2)
            self.assertEqual(rows[key, 1, 0, 8][1:], (0xf800,)*2)
        for value in ('alpha', 'beta'):
            self.assertEqual(rows[tag('demo:menu'), 2, tag(value), 0][1:], (0x07e0,)*2)
        self.assertEqual(rows[tag('demo:empty'), 0, 0, 0][1:], (0, 0))
        self.output = self.directory('reversed')
        self.cli(new, old)
        self.assertEqual(icons(self.output)[0][1030, 1, 0, 5][1:], (0x001f,)*2)

    def test_animated_mesh_slots_and_no_cross_archive_timing(self):
        texture = 'assets/demo/textures/block/panel.png'
        old = archive(self.root/'old.pack', {
            MENU: {'model': leaf('demo:block/panel')},
            'assets/demo/models/block/panel.json': model('demo:block/panel'),
            texture: png(16, 32, GREEN*256+BLUE*256),
            texture+'.mcmeta': {'animation': {'frametime': 3}}})
        orphan = archive(self.root/'orphan.pack', {texture+'.mcmeta': {'animation': {'frames': [1]}}})
        report = self.cli(old, orphan)
        self.assertEqual(set(report['files']), set(worker.OUTPUTS[:5]))
        rows, checksum = icons(self.output)
        slots = tracks(self.output/'icons.aba', checksum, len(rows))
        for name in ('demo:menu', 'demo:block/panel'):
            self.assertIn(rows[item_cache.hash_key(name), 0, 0, 0][0], slots)
        data = (self.output/'objects.abq').read_bytes()
        magic, protocol, stride, base, n, poses, crc = struct.unpack_from('<4sHH4I', data)
        self.assertEqual((magic, protocol, base, n, crc),
                         (b'AOB1', 774, checksum, len(rows), zlib.crc32(data[24:])))
        offset = 24+n*4+stride*poses
        inner = struct.unpack_from('<4sHH7I', data, offset)
        self.assertEqual(inner[0], b'ABQ1')
        self.assertEqual(inner[-1], zlib.crc32(data[offset+36:]))
        self.assertTrue(tracks(self.output/'objects.aba', inner[-1], inner[-3]))
        expected = {n: (self.output/n).read_bytes() for n in report['files']}
        self.output = self.directory('fallback')
        broken = archive(self.root/'broken.pack', {texture: b'invalid png',
                         texture+'.mcmeta': {'animation': {'frames': [1]}}})
        self.cli(old, broken)
        for name, data in expected.items():
            self.assertTrue((self.output/name).read_bytes() == data, name)
        self.output = self.directory('still')
        newer = archive(self.root/'still.pack', {texture: png(16, 16, RED)})
        self.assertFalse(any(n.endswith('.aba') for n in self.cli(old, newer)['files']))

    def test_invalid_visual_falls_through_to_older_pack(self):
        old = archive(self.root/'old.pack', {MENU: {'model': leaf('demo:item/swatch')},
                     MODEL: {'textures': {'layer0': 'demo:item/swatch'}}, SPRITE: png(16, 16, GREEN)})
        new = archive(self.root/'new.pack', {MENU: b'{', MODEL: b'[]', SPRITE: b'bad image'})
        result = self.cli(old, new)
        self.assertGreaterEqual(result['items']['invalid_visuals'], 3)
        rows, _ = icons(self.output)
        self.assertEqual(rows[item_cache.hash_key('demo:menu'), 0, 0, 0][1:], (0x07e0,)*2)

    def test_large_model_reused_and_independent_assets_not_dropped(self):
        from test_model_lod import _grid
        large = _grid().replace(b'"#base"', b'"demo:item/swatch"')
        self.assertGreater(len(large), worker.MAX_FILE)
        pack = archive(self.root/'large.pack', {
            MENU: {'model': leaf('demo:item/swatch')}, MODEL: large,
            SPRITE: png(16, 16, GREEN)})
        with closing(worker.Archive(pack, worker.Budget())) as ar:
            doc = ar.read(MODEL)
            self.assertLessEqual(len(json.loads(doc)['elements']), 128)
            self.assertEqual(doc, ar.read(MODEL))
            self.assertEqual(ar.budget.reduced, 1)
            self.assertLess(ar.budget.model_cache, len(doc))
            self.assertLess(ar.budget.work, 2*len(large))
        result = self.cli(pack)
        self.assertEqual((result['reduced'],result['skipped']), (1,0))
        slots, _ = icons(self.output)
        self.assertIn((item_cache.hash_key('demo:menu'),0,0,0), slots)

    def test_model_limits_only_disable_the_unavailable_override(self):
        older = archive(self.root/'old.pack', {MENU: {'model': leaf('demo:item/swatch')},
                        MODEL: {'textures': {'layer0':'demo:item/swatch'}}, SPRITE: png(16,16,GREEN)})
        bad = archive(self.root/'bad-model.pack', {MODEL:b'['*17000+b']'*17000})
        result = self.cli(older,bad)
        self.assertEqual((result['reduced'],result['skipped']), (0,1))
        rows, _ = icons(self.output)
        self.assertEqual(rows[item_cache.hash_key('demo:menu'),0,0,0][1:],(0x07e0,)*2)
        with patch.object(worker,'MAX_MODEL',10), closing(worker.Archive(older,worker.Budget())) as ar:
            with self.assertRaises(ValueError):
                ar.read(MODEL)
            self.assertEqual(ar.budget.work,0)
            self.assertEqual(ar.budget.skipped,1)
            self.assertEqual(ar.read(SPRITE),png(16,16,GREEN))

    def test_model_reduction_never_masks_corruption_or_archive_budget(self):
        from test_model_lod import _grid
        data = _grid(310)
        pack = archive(self.root/'stored.pack', {MODEL:data}, stored=True)
        with patch.object(worker,'MAX_MODEL_CACHE',1), closing(worker.Archive(pack,worker.Budget())) as ar:
            with self.assertRaises(ValueError):
                ar.read(MODEL)
            self.assertEqual(ar.budget.skipped,1)
        damaged = bytearray(pack.read_bytes())
        damaged[damaged.index(data)+90] ^= 1
        pack.write_bytes(damaged)
        with closing(worker.Archive(pack,worker.Budget())) as ar:
            with self.assertRaisesRegex(worker.Rejected,'invalid_crc'):
                ar.read(MODEL)
            self.assertEqual(ar.budget.error,'invalid_crc')

    def test_optional_families_are_independent_and_no_audit_is_returned(self):
        gear = 'assets/demo/textures/entity/equipment/humanoid/hat.png'
        definition = 'assets/demo/equipment/hat.json'
        pack = archive(self.root/'gear.pack', {gear: png(64, 32, GREEN),
            definition: {'layers': {'humanoid': [{'texture': 'demo:hat'}]}}})
        report = self.cli(pack)
        self.assertEqual(report['files'], ['equipment.age1'])
        self.assertEqual(report['equipment']['server_assets'], 1)
        self.output = self.directory('world')
        stone = BASE+'textures/block/stone.png'
        cow = BASE+'textures/entity/cow/temperate_cow.png'
        self.vanilla.update(fixture('stone', normal('stone'), {'stone': model('block/stone')}))
        self.vanilla.update({stone: png(16, 16, RED), cow: png(64, 64, RED)})
        archive(self.base/'vanilla.zip', self.vanilla)
        pack = archive(self.root/'world.pack', {cow: png(64, 64, BLUE),
            stone: png(16, 32, GREEN*256+BLUE*256), stone+'.mcmeta': {'animation': {}}})
        report = self.cli(pack)
        self.assertEqual(report['blocks']['server_states'], 1)
        self.assertEqual(report['variants']['entries'], 1)
        self.assertEqual((self.output/'variants.amv1').read_bytes()[:4], b'AMV1')
        self.assertTrue(tracks(self.output/'blocks.aba', report['blocks']['crc32'],
                               report['blocks']['ntextures']))
        self.assertNotIn('equipment.age1', report['files'])

    def test_nonvisual_entries_never_inflated_or_executed(self):
        pack = archive(self.root/'ignored.pack', {
            'assets/demo/sounds/example.ogg': bytes(worker.MAX_FILE+1),
            'assets/demo/lang/en_us.json': b'invalid',
            'assets/demo/font/default.json': b'invalid',
            'pack.mcmeta': b'invalid', 'anything.py': b'raise SystemExit(5)',
            'assets/demo/textures/item/orphan.png.mcmeta': b'{}'})
        report = self.cli(pack)
        self.assertEqual(report['reads'], 0)
        self.assertEqual(report['files'], [])

    def test_multiple_layers_share_the_limits_and_reject_excess_sheet_memory(self):
        pack = archive(self.root/'image.pack', {SPRITE: png(16, 16, RED)})
        budget = worker.Budget()
        with patch.object(worker, 'MAX_VISUALS', 1), closing(worker.Archive(pack, budget)):
            with self.assertRaises(worker.Rejected):
                worker.Archive(pack, budget)
        with self.assertRaises(worker.Rejected):
            worker.build(self.base, self.output, [pack] * (worker.MAX_PACKS+1))
        # A large first sheet also forces every smaller layer to expand.
        gear = archive(self.root/'layers.pack', {
            'assets/demo/equipment/hat.json': {'layers': {'humanoid':
                [{'texture': 'demo:wide'}] + [{'texture': 'demo:small'}]*8}},
            'assets/demo/textures/entity/equipment/humanoid/wide.png': png(512, 256, BLUE),
            'assets/demo/textures/entity/equipment/humanoid/small.png': png(64, 32, GREEN)})
        self.assertEqual(self.cli(gear, success=False), 'compile_failed')

    def test_optional_decoder_cannot_hide_a_zip_error(self):
        pack = archive(self.root/'bad.pack', {MENU: b'{}'}, stored=True)
        data = bytearray(pack.read_bytes())
        data[30+len(MENU)] ^= 1
        pack.write_bytes(data)

        def tolerant_renderer(archives, base, stage, result):
            with self.assertRaises(worker.Rejected):
                archives[0][0].read(MENU)
            (stage/'icons.ai1').write_bytes(b'partial')

        with patch.object(worker, '_compile', tolerant_renderer), self.assertRaises(worker.Rejected):
            worker.build(self.base, self.output, [pack])
        self.assertEqual(list(self.output.iterdir()), [])

    def test_private_directory_and_no_partial_files_after_error(self):
        pack = archive(self.root/'input.pack', {MENU: {'model': leaf('demo:item/base')}})
        self.output.chmod(0o755)
        with self.assertRaises(worker.Rejected):
            worker.build(self.base, self.output, [pack])
        self.output.chmod(0o700)
        link = self.root/'link'
        link.symlink_to(self.output)
        with self.assertRaises(worker.Rejected):
            worker.build(self.base, link, [pack])
        sentinel = self.output/'existing'
        sentinel.write_bytes(b'unchanged')
        with self.assertRaises(worker.Rejected):
            worker.build(self.base, self.output, [pack])
        self.assertEqual(sentinel.read_bytes(), b'unchanged')
        self.output = self.directory('failure')
        with patch.object(worker.icon_motion, 'build', side_effect=MemoryError):
            with self.assertRaises(MemoryError):
                worker.build(self.base, self.output, [pack])
        self.assertEqual(list(self.output.iterdir()), [])
        real_link = os.link
        def fail_second(src, dst):
            if dst.name == 'icons.hd1':
                raise OSError('fake disk failure')
            return real_link(src, dst)
        with patch.object(worker.os, 'link', side_effect=fail_second):
            with self.assertRaises(OSError):
                worker.build(self.base, self.output, [pack])
        self.assertEqual(list(self.output.iterdir()), [])

    def test_two_layers_share_bank_capacity_without_truncating_late_keys(self):
        # Both sets fit the per-definition budget, together they cross 8192.
        labels = [str(n) for n in range(4300)]
        default = leaf('demo:item/base')
        packs = [archive(self.root/(tag+'.pack'), {'assets/demo/items/'+tag+'.json':
                         {'model': option(labels, default, default)}}) for tag in ('sky','tower')]
        result = self.cli(*packs)
        rows, _ = icons(self.output)
        self.assertGreaterEqual(len(rows), 8602)
        self.assertEqual(len(rows), result['items']['records'])
        for name in ('demo:sky', 'demo:tower'):
            for label in ('0','4299'):
                key = (item_cache.hash_key(name), 2, item_cache.hash_key(label), 0)
                self.assertEqual(rows[key][1:], (0xf800,)*2)
        self.assertEqual(item_cache.LIMIT, 16384)

    def test_selector_and_table_overflow_are_explicit_and_never_truncated(self):
        labels = [str(n) for n in range(8193)]
        default = leaf('demo:item/base')
        pack = archive(self.root/'options.pack', {MENU: {'model': option(labels, default, default)}})
        self.assertEqual(self.cli(pack, success=False), 'selector_limit_8192')
        pack = archive(self.root/'capacity.pack', {'assets/demo/textures/block/panel.png': png(16, 16, RED)})
        with patch.object(item_cache, 'LIMIT', 2), self.assertRaises(item_cache.IconLimit):
            worker.build(self.base, self.output, [pack])
        self.assertEqual(list(self.output.iterdir()), [])

    def test_archive_limits_names_links_duplicates_and_metadata(self):
        bad = zipfile.ZipInfo(SPRITE)
        bad.external_attr = (stat.S_IFLNK | 0o600) << 16
        inputs = [[(path, b'')] for path in (bad, '../escape', '/etc/file',
                   'assets/demo/textures/../escape.png', 'assets\\demo\\items\\bad.json')]
        inputs.extend([[(MENU, b'{}'), (MENU, b'{}')], [(SPRITE, bytes(worker.MAX_FILE+1))]])
        for i, entries in enumerate(inputs):
            pack = self.root/('bad%d.pack' % i)
            with warnings.catch_warnings(), zipfile.ZipFile(pack, 'w', zipfile.ZIP_DEFLATED) as z:
                warnings.simplefilter('ignore', UserWarning)
                for key, data in entries:
                    z.writestr(key, data)
            with self.subTest(case=i), self.assertRaises(worker.Rejected):
                worker.build(self.base, self.output, [pack])
            self.assertEqual(list(self.output.iterdir()), [])
        pack = archive(self.root/'two.pack', {SPRITE: b'a', MENU: b'{}'})
        for key, limit in (('MAX_ENTRIES', 1), ('MAX_VISUALS', 1), ('MAX_EXPANDED', 2)):
            with patch.object(worker, key, limit), self.assertRaises(worker.Rejected):
                worker.Archive(pack, worker.Budget())
        with patch.object(worker, 'MAX_READ', 1), self.assertRaises(worker.Rejected):
            worker.build(self.base, self.output, [pack])
        self.assertEqual(list(self.output.iterdir()), [])

    def test_bounded_zip32_and_untrusted_sizes(self):
        pack = self.root/'sparse.pack'
        # Large opaque nonvisual prefix. The central offsets still refer to
        # the correct local records, without a large in-memory fixture.
        with pack.open('wb') as stream:
            stream.seek(65 << 20)
            archive(stream, {MENU: b'{}'})
        with closing(worker.Archive(pack, worker.Budget())) as src:
            self.assertEqual(src.read(MENU), b'{}')
        with pack.open('r+b') as stream:
            stream.truncate((128 << 20)+1)
        self.assertEqual(self.cli(pack, success=False), 'archive_size')
        pack = archive(self.root/'huge.pack', {MENU: b'['*16385+b']'*16385})
        self.assertEqual(self.cli(pack, success=False), 'json_budget')
        pack = archive(self.root/'broken.pack', {MENU: b'x'*100000})
        raw = bytearray(pack.read_bytes())
        central = raw.index(b'PK\x01\x02')
        struct.pack_into('<I', raw, 22, 10)
        struct.pack_into('<I', raw, central+24, 10)
        pack.write_bytes(raw)
        self.assertEqual(self.cli(pack, success=False), 'invalid_deflate')
        pack = archive(self.root/'wrong.pack', {MENU: b'{}'}, stored=True)
        raw = bytearray(pack.read_bytes())
        raw[30+len(MENU)] ^= 1
        pack.write_bytes(raw)
        self.assertEqual(self.cli(pack, success=False), 'invalid_crc')
        raw[30] ^= 1
        pack.write_bytes(raw)
        self.assertEqual(self.cli(pack, success=False), 'invalid_local_entry')


if __name__ == '__main__':
    unittest.main()
