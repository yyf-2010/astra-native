#!/usr/bin/env python3
"""Offline protocol-774 overlay compiler. Pass packs oldest first.

The caller supplies trusted local visual data, verified ZIPs, and an empty
0700 directory. Use the result only on exit 0. A missing family inherits the
installed baseline. No audit, names, pack text or source files are published.
"""
import argparse
from contextlib import ExitStack, closing
import gc
import json
import os
from pathlib import Path
import resource
import stat
import struct
import sys
import tempfile
import zlib

if __name__ == '__main__':
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools import asset_cache, block_cache, block_motion, equipment_cache
from tools import icon_motion, item_cache, item_meshes, mob_variants, model_lod


MAX_PACK = 128 << 20
MAX_PACKS = 32
MAX_ENTRIES = 40000
MAX_VISUALS = 40000
MAX_EXPANDED = 256 << 20
MAX_READ = 1 << 30
MAX_FILE = asset_cache.MAX_FILE
MAX_MODEL = 3 << 20
MAX_MODEL_CACHE = 2 << 20
MAX_COMPLEX_MODELS = 192
END = struct.Struct('<4s4H2IH')
CENTRAL = struct.Struct('<4s6H3I5H2I')
LOCAL = struct.Struct('<4s5H3I2H')
MEMBER = struct.Struct('<4I2H')


class Rejected(Exception):
    """Archive/stack failure. Must not be swallowed as a bad individual PNG."""


class Budget:
    """Charge all packs together, including repeated reads after cache eviction."""
    def __init__(self):
        self.entries = self.visuals = self.expanded = self.names = 0
        self.reads = self.work = 0
        self.reduced = self.skipped = self.model_cache = 0
        self.error = None


def _exact(stream, count):
    data = stream.read(count)
    if len(data) != count:
        raise Rejected('short_zip')
    return data


class Archive:
    """The members/read interface used by Assets, for stored/deflated ZIP32.

    Read central records one at a time. ZipFile otherwise allocates every
    ZipInfo, comment, extra field and the entire directory before any limits
    can be applied. Only ASCII allowlisted keys and packed offsets survive.
    """
    def __init__(self, path, budget):
        self.budget = budget
        self.members = {}
        self.previews = {}
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        self.stream = os.fdopen(fd, 'rb')
        try:
            st = os.fstat(fd)
            if not stat.S_ISREG(st.st_mode) or not END.size <= st.st_size <= MAX_PACK:
                raise Rejected('archive_size')
            self._index(st.st_size)
        except BaseException:
            self.close()
            raise

    def close(self):
        self.stream.close()
        self.members.clear()
        self.previews.clear()

    def _index(self, size):
        stream = self.stream
        start = max(0, size - END.size - 65535)
        stream.seek(start)
        tail = _exact(stream, size-start)
        pos = tail.rfind(b'PK\x05\x06')
        if pos < 0 or pos+END.size > len(tail):
            raise Rejected('invalid_zip')
        _, disk, first, count, total, length, offset, comment = END.unpack_from(tail, pos)
        if (disk or first or count != total or pos+END.size+comment != len(tail)
                or offset+length != start+pos or length < total*CENTRAL.size):
            raise Rejected('invalid_directory')
        self.end = offset
        budget = self.budget
        budget.entries += total
        if total > MAX_ENTRIES or budget.entries > 3*MAX_ENTRIES:
            raise Rejected('entry_limit')
        stream.seek(offset)
        for _ in range(total):
            (magic, _, _, flags, method, _, _, crc, packed, raw, n, extra, note,
             disk, _, mode, local) = CENTRAL.unpack(_exact(stream, CENTRAL.size))
            if (magic != b'PK\x01\x02' or disk or not n or n > 4096 or
                    stream.tell()+n+extra+note > offset+length):
                raise Rejected('invalid_entry')
            name = _exact(stream, n)
            if extra or note:
                stream.seek(extra+note, os.SEEK_CUR)
            if (b'\0' in name or b'\\' in name or name.startswith(b'/') or
                    any(p in (b'', b'.', b'..') for p in name.removesuffix(b'/').split(b'/'))):
                raise Rejected('unsafe_name')
            if not name.startswith(b'assets/') or not name.isascii() or name.endswith(b'/'):
                continue
            path = name.decode('ascii')
            if not asset_cache.SAFE.fullmatch(path):
                continue
            # Only model geometry has a bounded, element-at-a-time decoder.
            # Textures, item selectors and block states retain their limits.
            model = path.split('/', 3)[2] == 'models'
            if (n > 240 or name.count(b'/') > 24 or flags & ~0x80e or method not in (0, 8)
                    or stat.S_IFMT(mode >> 16) not in (0, stat.S_IFREG)
                    or path in self.members or (not model and (raw > MAX_FILE or packed > MAX_FILE+65536))
                    or (model and packed > raw+65536)
                    or (method == 0 and packed != raw) or local+LOCAL.size+n+packed > offset):
                raise Rejected('invalid_visual')
            budget.visuals += 1
            budget.names += n
            budget.expanded += raw
            if (budget.visuals > MAX_VISUALS or budget.names > 6 << 20
                    or budget.expanded > MAX_EXPANDED):
                raise Rejected('visual_limit')
            self.members[path] = MEMBER.pack(local, packed, raw, crc, flags, method)
            if model and raw > MAX_MODEL:
                # Charge the source size against the whole stack, but never
                # inflate an unsupported model. Its parent or lower layer may
                # still supply a usable asset.
                self.previews[path] = None
                budget.skipped += 1
        if stream.tell() != offset+length:
            raise Rejected('invalid_directory_length')
        # A timing file must travel with its own PNG, even for block models.
        for path in list(self.members):
            if path.endswith('.mcmeta') and path[:-7] not in self.members:
                del self.members[path]

    def read(self, path):
        # Some optional renderers catch all decoder exceptions and render a
        # fallback. Never let that mask a broken ZIP or a stack-wide limit.
        if self.budget.error:
            raise Rejected(self.budget.error)
        try:
            return self._read(path)
        except Rejected as exc:
            self.budget.error = str(exc)
            raise
        except (OSError, MemoryError):
            self.budget.error = 'archive_read_failed'
            raise

    def _read(self, path):
        local, packed, raw, crc, flags, method = MEMBER.unpack(self.members[path])
        budget = self.budget
        budget.reads += 1
        if path in self.previews:
            cached = self.previews[path]
            if cached is None:
                raise ValueError('unavailable_model')
            budget.work += len(cached)
            if budget.reads > 300000 or budget.work > MAX_READ:
                raise Rejected('read_budget')
            return zlib.decompress(cached)
        budget.work += packed + raw
        if budget.reads > 300000 or budget.work > MAX_READ:
            raise Rejected('read_budget')
        stream = self.stream
        stream.seek(local)
        magic, _, fl, how, _, _, check, clen, size, n, extra = LOCAL.unpack(_exact(stream, LOCAL.size))
        if (magic != b'PK\x03\x04' or fl != flags or how != method or n != len(path)
                or (not flags & 8 and (check, clen, size) != (crc, packed, raw))
                or stream.tell()+n+extra+packed > self.end or _exact(stream, n) != path.encode('ascii')):
            raise Rejected('invalid_local_entry')
        if extra:
            stream.seek(extra, os.SEEK_CUR)
        data = _exact(stream, packed)
        if method:
            decoder = zlib.decompressobj(-15)
            try:
                data = decoder.decompress(data, raw+1)
            except zlib.error:
                raise Rejected('invalid_deflate') from None
            if not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
                raise Rejected('invalid_deflate')
        if len(data) != raw or zlib.crc32(data) != crc:
            raise Rejected('invalid_crc')
        if not path.endswith('.png'):
            # Bound Python object amplification (including many tiny arrays)
            # before json.loads. Disallow alternate encodings bypassing counts.
            over = (len(data) > 256 << 10 or
                    data.count(b'{')+data.count(b'[')+data.count(b',') > 16384)
            if b'\0' in data:
                raise Rejected('json_budget')
            if path.split('/', 3)[2] == 'models' and (over or data.count(b'"from"') > 256):
                # Model references repeat across GUI, held objects and animation.
                # Cache the compact result only, never the untrusted source.
                try:
                    if budget.reduced + budget.skipped >= MAX_COMPLEX_MODELS:
                        raise ValueError('model_count')
                    data = model_lod.preview_model(data)
                    packed_preview = zlib.compress(data, 1)
                    if budget.model_cache + len(packed_preview) > MAX_MODEL_CACHE:
                        raise ValueError('model_cache')
                except ValueError:
                    self.previews[path] = None
                    budget.skipped += 1
                    raise ValueError('unavailable_model') from None
                self.previews[path] = packed_preview
                budget.model_cache += len(packed_preview)
                budget.reduced += 1
            elif over:
                raise Rejected('json_budget')
        return data


def _families(packs, vanilla):
    """Match registry-bound families separately from custom item aliases."""
    needs = set()
    for pack in packs:
        for path in pack.members:
            _, namespace, key = path.split('/', 2)
            if key.startswith(('equipment/', 'textures/entity/equipment/')):
                needs.add('equipment')
            elif path == 'assets/minecraft/textures/environment/end_sky.png':
                needs.add('blocks')  # block_special samples the portal sky
            elif key.startswith('blockstates/'):
                if namespace == 'minecraft':
                    needs.add('blocks')
            elif key.startswith(('items/', 'models/', 'textures/')):
                if key.startswith(('textures/gui/', 'textures/font/', 'textures/particle/',
                                   'textures/environment/', 'textures/mob_effect/')):
                    continue
                needs.add('items')
                # New block/ names also serve as item IDs. Only vanilla
                # replacements or a state definition can affect world blocks.
                if namespace == 'minecraft' and path in vanilla.members:
                    if key.startswith(('models/block/', 'textures/block/', 'textures/colormap/',
                                       'textures/entity/')):
                        needs.add('blocks')
                    if key.startswith('textures/entity/') and not key.startswith('textures/entity/player/'):
                        needs.add('variants')
    return needs


def _peak():
    rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return rss//1024 if sys.platform == 'darwin' else rss


def _compile(archives, base, stage, result, *, baseline=False):
    vanilla = archives[-1][0]
    needs = _families([vanilla] if baseline else [a for a, custom in archives if custom], vanilla)
    peaks = result['peak_kib'] = {'index': _peak()}
    if 'items' in needs:
        meshes = item_meshes.MeshBuilder(archives, compact=True)
        result['items'] = item_cache.build(archives, base/'items.json', stage, meshes, compact=True)
        if not result['items']['records']:
            raise Rejected('no_icons')
        result['objects'] = meshes.summary
        peaks['items'] = _peak()
        gc.collect()
        result['icon_motion'] = icon_motion.build(archives, stage, meshes.selections,
                                                  meshes.base_crc, compact=True)
        del meshes
        peaks['icon_motion'] = _peak()
        gc.collect()
    if 'equipment' in needs:
        result['equipment'] = equipment_cache.build(archives, base/'items.json', stage, compact=True)
        peaks['equipment'] = _peak()
        gc.collect()
    if 'blocks' in needs:
        entries = []
        blocks = block_cache.build(archives, base/'blocks.json', stage, motion_entries=entries)
        result['blocks'] = blocks
        result['motion'] = block_motion.bake(archives, stage, blocks['crc32'], blocks['ntextures'],
                                             entries, compact=True)
        del entries
        peaks['blocks'] = _peak()
        gc.collect()
    if 'variants' in needs:
        result['variants'] = mob_variants.build(archives, base/'registries.json', stage, compact=True)
        peaks['variants'] = _peak()


OUTPUTS = ('icons.ai1', 'icons.hd1', 'objects.abq', 'icons.aba', 'objects.aba',
           'equipment.age1', 'blocks.abq', 'blocks.aba', 'variants.amv1')


def build(base, output, packs):
    base, output = Path(base), Path(output)
    if not 1 <= len(packs) <= MAX_PACKS:
        raise Rejected('pack_count')
    if not stat.S_ISDIR(base.lstat().st_mode):
        raise Rejected('invalid_base')
    st = output.lstat()
    if (not stat.S_ISDIR(st.st_mode) or stat.S_IMODE(st.st_mode) != 0o700
            or st.st_uid != os.geteuid() or any(output.iterdir())):
        raise Rejected('private_empty_output_required')
    for name, maximum in (('items.json', 1 << 20), ('blocks.json', 32 << 20),
                          ('registries.json', 2 << 20)):
        st = (base/name).lstat()
        if not stat.S_ISREG(st.st_mode) or not 0 < st.st_size <= maximum:
            raise Rejected('invalid_registry')

    budget = Budget()
    result = dict(protocol=774, packs=len(packs))
    # No user paths are derived from archive contents. Keep all scratch
    # files on the caller's private filesystem and return only known binaries.
    with tempfile.TemporaryDirectory(dir=output, prefix='.compile-') as work:
        stage = Path(work)
        with ExitStack() as stack:
            def open_archive(path):
                return stack.enter_context(closing(Archive(path, budget)))
            archives = [(open_archive(path), True) for path in reversed(packs)]
            archives.append((open_archive(base/'vanilla.zip'), False))
            _compile(archives, base, stage, result)
            if budget.error:
                raise Rejected(budget.error)
        names = [name for name in OUTPUTS if (stage/name).is_file()]
        created = []
        try:
            for name in names:
                path = stage/name
                path.chmod(0o600)
                os.link(path, output/name)
                created.append(name)
        except BaseException:
            for name in created:
                (output/name).unlink()
            raise
        result.update(files=names, visuals=budget.visuals, reads=budget.reads,
                      reduced=budget.reduced, skipped=budget.skipped,
                      read_bytes=budget.work, peak_rss_kib=_peak())
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--pack', required=True, type=Path, action='append')
    args = parser.parse_args()
    os.umask(0o077)
    try:
        if sys.platform.startswith('linux'):
            # Leave room for code, stack and reclaimable file cache in the
            # 104 MiB cgroup. Never raise a tighter limit set by the caller.
            soft, hard = resource.getrlimit(resource.RLIMIT_DATA)
            if soft == resource.RLIM_INFINITY or soft > 72 << 20:
                resource.setrlimit(resource.RLIMIT_DATA, (72 << 20, hard))
        result = build(args.base, args.output, args.pack)
    except item_cache.SelectorLimit:
        error = 'selector_limit_%d' % item_cache.SELECTOR_LIMIT
    except item_cache.IconLimit:
        error = 'icon_limit_%d' % item_cache.LIMIT
    except Rejected as exc:
        error = str(exc)
    except MemoryError:
        error = 'memory_limit'
    except Exception:
        # Errors from decoders and filesystem APIs can contain private data.
        error = 'compile_failed'
    else:
        print(json.dumps(result, sort_keys=True, separators=(',', ':')))
        return 0
    print(json.dumps(dict(error=error)), file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
