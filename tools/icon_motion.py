"""Optional 16x16 animated GUI icons, indexed by the exact AIC1 record order.

Only the selected PNG's own animation metadata may start a clock. Model
references are temporary lookup keys. The private ABA1 contains only slot
indices, timing and pixels, and the returned statistics contain counts.
"""
from bisect import bisect_right
from collections import Counter, defaultdict
from functools import lru_cache
from heapq import merge
from itertools import islice
import json
import math
import os
from pathlib import Path
import re
import struct
import time
from typing import NamedTuple
import zlib

from controller import skin_assets
from tools import item_cache as items
from tools import item_visuals as visual
from tools.block_motion import (FRAME, HEADER, TRACK, MAX_SEQUENCE, MAX_STEPS,
                                MAX_TILES, MAX_TOTAL, MAX_TRACKS, schedule)


# Keep individual icon work bounded even for unrelated looping clocks.
MAX_ACTIVE = 16
MAX_PERIOD = 1 << 20
SHORT_STEPS = 384
MAX_RENDERS = 24576
MAX_SECONDS = 120
# A busy machine may be building meshes and other atlases concurrently.
# Only charge work consumed by this thread, not time waiting to be scheduled.
_cpu_time = getattr(time, 'thread_time', time.process_time)
METHODS = ('direct', 'layers', 'elements')
SKIPPED = ('special', 'composite', 'material', 'auxiliary', 'no_recipe', 'other')


class Limited(Exception):
    """Leave this slot on the existing HD icon."""

    def count(self, stats, n):
        stats['limited'] += n
        stats['limited_'+self.args[0]] += n


def _candidates(source, recipe):
    """Find schedules cheaply, without decoding every static icon again."""
    ref, _, method, original = recipe
    if method == 'direct':
        refs = {ref}
    else:
        model = source.model(ref, original)
        if not model['models']:
            raise ValueError('missing icon model')
        tex = model['textures']
        if method == 'layers':
            keys = ['#layer'+str(i) for i in range(16) if 'layer'+str(i) in tex]
        else:
            elements = model.get('elements')
            if not isinstance(elements, list) or not 0 < len(elements) <= 256:
                raise ValueError('invalid icon elements')
            keys = set()
            for el in elements:
                if not isinstance(el, dict) or not isinstance(el.get('faces'), dict):
                    continue
                for side in visual._CORNERS:
                    face = el['faces'].get(side)
                    if isinstance(face, dict) and isinstance(face.get('texture'), str):
                        key = face['texture']
                        keys.add('#'+key if key in tex else key)
        refs = {source._resolve(tex, key) for key in keys} - {None}
    if not refs:
        raise ValueError('missing icon material')
    candidates = []
    for key in sorted(refs):
        path = items.asset('textures', key, '.png')
        if any(path in members and path+'.mcmeta' in members
               for _, members, origin in source.archives if not original or origin == 'vanilla'):
            candidates.append(key)
    return candidates


class Sprite:
    """A validated, ordered clock plus a bounded decoded sheet."""
    def __init__(self, data, meta, plan, server):
        if not plan or plan.get('mode') != 'mcmeta':
            raise ValueError('invalid sprite layout')
        self.recovered = False
        if type(meta.get('interpolate', False)) is not bool:
            raise ValueError('invalid interpolation')
        try:
            order, self.blend = schedule(meta, plan['count'])
        except ValueError:
            # Accommodate fractional pack timing and sparse bad frame indices
            # only. A broken duration or another fractional value stays bad.
            ticks = meta.get('frametime', 1)
            frames = meta.get('frames', [])
            if (not server or (type(ticks) is not int and ticks != 2.5) or
                    not isinstance(frames, list) or any(
                        isinstance(f, dict) and 'time' in f and
                        (type(f['time']) is not int or not 1 <= f['time'] <= 65535)
                        for f in frames)):
                raise
            order, self.blend = schedule(meta, plan['count'], recover=True)
            self.recovered = True
        self.indices, self.ends = zip(*order)
        if self.indices[0] != plan['index']:
            raise ValueError('inconsistent first frame')
        self.period = self.ends[-1]
        self.server = server
        self.width, self.height = plan['width'], plan['height']
        if server:
            data, _ = visual._pack_png(data)
        self.stride, height, self.raw = skin_assets.png(data, max_side=16384)
        self.cols = self.stride//self.width
        if self.cols*(height//self.height) != plan['count']:
            raise ValueError('inconsistent sprite layout')

    def at(self, tick):
        tick %= self.period
        pos = bisect_right(self.ends, tick)
        i = self.indices[pos]
        if self.blend:
            start = self.ends[pos-1] if pos else 0
            f = 32*(tick-start)//(self.ends[pos]-start)
            j = self.indices[(pos+1) % len(self.indices)]
            if f and i != j:
                return i, j, f
        return i, i, 0

    def crop(self, index):
        x = index % self.cols * self.width
        y = index // self.cols * self.height
        start = 4*(y*self.stride+x)
        if self.width == self.stride:
            return self.raw[start:start+4*self.width*self.height]
        return b''.join(self.raw[p:p+4*self.width] for p in
                        range(start, start+4*self.height*self.stride, 4*self.stride))

    def image(self, state):
        i, j, frac = state
        raw = self.crop(i)
        if frac:
            raw = bytes((a*(32-frac)+b*frac+16) >> 5 for a, b in zip(raw, self.crop(j)))
        return self.width, self.height, raw


def _sprite(source, ref, original):
    """Use the same archive fallback and first-frame decoder as item_cache."""
    path = items.asset('textures', ref, '.png')
    for archive, members, origin in source.archives:
        if path not in members or (original and origin == 'server'):
            continue
        server = origin == 'server'
        metadata = path+'.mcmeta'
        invalid = False
        animation = None
        if metadata in members:
            try:
                animation = items._json(archive, metadata).get('animation')
            except items._ERRORS:
                invalid = True
        try:
            data = items._read(archive, path)
            sprite = not ref.split(':', 1)[1].startswith(('entity/', 'colormap/'))
            _, plan = visual.frame(data, animation, sprite=sprite, pack=server)
        except items._ERRORS:
            continue
        if invalid or (animation is not None and not isinstance(animation, dict)):
            raise ValueError('invalid animation metadata')
        # A static override must not inherit a lower archive's .mcmeta.
        if animation is None:
            return None
        if plan and plan['count'] > MAX_SEQUENCE:
            raise Limited('sequence')
        if isinstance(animation.get('frames'), list) and len(animation['frames']) > MAX_SEQUENCE:
            raise Limited('sequence')
        width, height = struct.unpack_from('>II', data, 16)
        if width*height > 262144:
            raise Limited('sheet')
        result = Sprite(data, animation, plan, server)
        return result if len(set(result.indices)) > 1 else None
    raise ValueError('missing animation sheet')


def _changes(sprite, limit):
    for offset in range(0, limit, sprite.period):
        start = 0
        for i, end in enumerate(sprite.ends):
            if sprite.blend and sprite.indices[i] != sprite.indices[(i+1) % len(sprite.indices)]:
                duration = end-start
                for k in range(1, min(32, duration)):
                    yield offset+start+(k if duration < 32 else (k*duration+31)//32)
            yield offset+end
            start = end


def _cuts(sprites, limit):
    previous = 0
    for tick in merge(*(_changes(s, limit) for s in sprites)):
        if tick > limit:
            break
        if tick != previous:
            yield tick
            previous = tick


def _timeline(sprites):
    """Yield exact end-exclusive step boundaries and the ABA1 blend mode.

    A single blend bit applies to the entire icon. For mismatched clocks,
    sample at every discrete 1/32 change of an interpolating input, keeping
    hard cuts on the other layers. Never enumerate all ticks of a long hold.
    """
    first = sprites[0]
    if all(s.ends == first.ends and s.blend == first.blend for s in sprites):
        return first.ends, first.blend, '', None
    period = 1
    for s in sprites:
        period = math.lcm(period, s.period)
        if period > MAX_PERIOD:
            break
    limit = min(period, MAX_PERIOD)
    n = SHORT_STEPS if period > MAX_PERIOD else MAX_SEQUENCE+1
    ends = list(islice(_cuts(sprites, limit), n))
    if period <= MAX_PERIOD and len(ends) <= MAX_SEQUENCE:
        return ends, False, '', None

    # Several independent idle timers can have a joint period of months.
    # Let every clock finish a full cycle, then restart at a shared first
    # pose. Minimize the change to the lengths of their opening holds.
    reason = 'period' if period > MAX_PERIOD else 'sequence'
    longest = max(s.period for s in sprites)
    choices = []
    for i, tick in enumerate(ends[:min(SHORT_STEPS, MAX_SEQUENCE)]):
        if tick >= longest and all(s.at(tick) == s.at(0) for s in sprites):
            drift = sum((tick % s.period)/s.period for s in sprites)
            choices.append((drift, i+1))
    if choices:
        return ends[:min(choices)[1]], False, reason, None
    # Without a joint rest pose, retain one complete clock instead of
    # forcing a discontinuity into all layers or dropping the entire icon.
    lead = max(range(len(sprites)), key=lambda i: len(set(sprites[i].indices)))
    return sprites[lead].ends, sprites[lead].blend, reason, lead


def _render(source, recipe, selected):
    """Redraw the selected GUI leaf only. A blank animation frame is valid."""
    ref, tints, method, original = recipe

    def color(i):
        if type(i) is int and 0 <= i < len(tints):
            return tuple(tints[i].to_bytes(3, 'big'))
        return visual.WHITE

    if method == 'direct':
        return visual.flat(selected[ref], color(0))

    model = source.model(ref, original)
    textures = model['textures']
    image = items.Materials(source, textures, original, selected=selected)

    if method == 'elements':
        def material(face):
            key = face['texture']
            pixels = image('#'+key if key in textures else key)
            return (pixels, color(face.get('tintindex'))) if pixels else None

        adjustments = set() if 'server' in model['models'].values() else None
        return visual.geometry(model['elements'], model.get('gui'), model.get('gui_light'),
                               material, adjustments)

    layers = []
    for index in range(16):
        key = 'layer'+str(index)
        if key in textures:
            pixels = image('#'+key)
            if pixels:
                layers.append(visual.flat(pixels, color(index)))
    rgba = visual.composite(layers)
    if rgba and any(rgba[3::4]):
        return visual.transform_layer(rgba, model.get('gui'))
    return rgba


class Curve(NamedTuple):
    frames: list
    blend: bool
    active: int
    server: bool
    recovered: bool
    sampled: bool
    approximation: str
    primary_only: bool


class Baker:
    def __init__(self, source):
        self.source = source
        self.sprite = lru_cache(maxsize=2 if source.compact else 8)(
            lambda key, original: _sprite(source, key, original))
        self.deadline = _cpu_time()+MAX_SECONDS
        self.recovered = set()
        self.draws = 0

    def check(self):
        if _cpu_time() >= self.deadline:
            raise Limited('cpu')

    def animate(self, recipe, candidates):
        active = {}
        retained = 0
        for key in candidates:
            self.check()
            sprite = self.sprite(key, recipe[3])
            if sprite:
                if sprite.recovered:
                    self.recovered.add(key)
                if len(active) >= MAX_ACTIVE:
                    raise Limited('layers')
                retained += len(sprite.raw)
                if self.source.compact and retained > 4 << 20:
                    raise Limited('sheets')
                active[key] = sprite
        if not active:
            return None
        sprites = tuple(active.values())
        ends, blend, approximation, lead = _timeline(sprites)
        frames = []
        cache = {}
        start = 0
        for end in ends:
            self.check()
            state = tuple(s.at(start if lead is None or i == lead else 0)
                          for i, s in enumerate(sprites))
            if state not in cache:
                if self.draws >= MAX_RENDERS:
                    raise Limited('renders')
                self.draws += 1
                current = {key: s.image(pos) for (key, s), pos in zip(active.items(), state)}
                rgba = _render(self.source, recipe, current)
                if not rgba or len(rgba) != 1024:
                    raise ValueError('icon render')
                # Match the HD icon's binary cutout and reserved black word,
                # preserving the straight alpha plane for ABA1 interpolation.
                cache[state] = items.tiles(rgba)[1] + bytes(rgba[3::4])
            frames.append((cache[state], end))
            start = end
        if len(set(cache.values())) < 2:
            return None  # Hidden face, covered layer or identical projected frames.
        server = any(s.server for s in sprites)
        if recipe[2] != 'direct':
            server |= 'server' in self.source.model(recipe[0], recipe[3])['models'].values()
        sampled = lead is None and not blend and any(s.blend for s in sprites)
        return Curve(frames, blend, len(active), server, any(s.recovered for s in sprites),
                     sampled, approximation, lead is not None)


class Atlas:
    def __init__(self):
        self.tiles = {}
        self.tracks = {}
        self.steps = 0

    def add(self, slot, result, stats, method, alias=None):
        frames = result.frames
        n = len(frames) if alias is None else len(self.tracks[alias][0])//FRAME.size
        if len(self.tracks) >= MAX_TRACKS:
            raise Limited('tracks')
        if self.steps+n > MAX_STEPS:
            raise Limited('steps')
        new = {tile for tile, _ in frames if tile not in self.tiles} if alias is None else ()
        total = len(self.tiles)+len(new)
        size = (HEADER.size + TRACK.size*(len(self.tracks)+1) +
                FRAME.size*(self.steps+n) + 768*total)
        if total > MAX_TILES:
            raise Limited('tiles')
        if size > MAX_TOTAL:
            raise Limited('bytes')
        # Insert in playback order, independent of Python hash randomization.
        if alias is None:
            steps = b''.join(FRAME.pack(end, self.tiles.setdefault(tile, len(self.tiles)), 0)
                             for tile, end in frames)
            self.tracks[slot] = steps, result.blend, frames[-1][1]
        else:
            self.tracks[slot] = self.tracks[alias]
        self.steps += n
        stats['interpolated'] += result.blend
        stats['multi' if result.active > 1 else 'single'] += 1
        stats['server_tracks'] += result.server
        stats['recovered'] += result.recovered
        stats['sampled_mixed'] += result.sampled
        if result.approximation:
            stats['approximate'] += 1
            stats['approximate_'+result.approximation] += 1
            stats['primary_only' if result.primary_only else 'shortened_cycle'] += 1
        stats[method] += 1

    def write(self, out, base_crc, count):
        if not self.tracks:
            return 0
        tracks = bytearray()
        steps = bytearray()
        for slot in sorted(self.tracks):
            raw, blend, period = self.tracks[slot]
            tracks.extend(TRACK.pack(slot, len(steps)//FRAME.size, len(raw)//FRAME.size,
                                     int(blend), period))
            steps.extend(raw)
        fields = (b'ABA1', 774, 16, base_crc, count, len(self.tracks), self.steps, len(self.tiles))
        crc = zlib.crc32(HEADER.pack(*fields, 0)[:-4])
        for chunk in (tracks, steps, *self.tiles):
            crc = zlib.crc32(chunk, crc)
        out.mkdir(mode=0o700, parents=True, exist_ok=True)
        path = out/'icons.aba'
        fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        try:
            with os.fdopen(fd, 'wb') as stream:
                stream.write(HEADER.pack(*fields, crc))
                stream.write(tracks)
                stream.write(steps)
                stream.writelines(self.tiles)
                return stream.tell()
        except BaseException:
            path.unlink(missing_ok=True)
            raise


def _missing_methods(out, recipes, base_crc):
    """The original caller passes None for every non-leaf method.

    Classify these placeholders only from this staging area's CRC-matched
    numeric index and its already redacted audit. This affects counts only.
    An isolated caller without either companion still gets a valid ABA1.
    """
    methods = {}
    if not any(row is None for row in recipes):
        return methods
    try:
        table = out/'icons.ai1'
        if table.stat().st_size != 12+len(recipes)*items.ENTRY.size:
            return methods
        data = table.read_bytes()
        identity = b'AIC1', 774, len(recipes), base_crc
        if (struct.unpack_from('<4sHHI', data) != identity or
                zlib.crc32(memoryview(data)[12:]) != base_crc):
            return methods
        pending = defaultdict(list)
        positions = Counter()
        for slot, (key, _, _, kind, _) in enumerate(items.ENTRY.iter_unpack(memoryview(data)[12:])):
            if recipes[slot] is None:
                if kind == 0 and 1505 <= key < 1505+len(items.CRAFTING):
                    methods[slot] = 'auxiliary'
                else:
                    pending[key].append((slot, kind, positions[key]))
            if kind:
                positions[key] += 1
        audit = out/'items.audit.json'
        if not pending or audit.stat().st_size > 8 << 20:
            return methods
        report = json.loads(audit.read_bytes())
        if (report.get('protocol') != 774 or
                report.get('summary', {}).get('records') != len(recipes)):
            return methods
        for group in ('items', 'item_models'):
            for ref, row in report.get(group, {}).items():
                if group == 'items':
                    keys = row.get('id'), items.hash_key('minecraft:'+ref)
                else:
                    keys = (int(ref[1:], 16) if re.fullmatch(r'@[0-9a-f]{16}', ref)
                            else items.hash_key(ref),)
                for key in keys:
                    if key not in pending:
                        continue
                    variants = [p for p in row.get('variants', ()) if p.get('present')]
                    for slot, kind, pos in pending[key]:
                        part = variants[pos] if kind else row
                        if kind and not part.get('resolved'):
                            part = row
                        methods[slot] = part.get('method')
    except items._ERRORS + (IndexError, AttributeError, TypeError):
        pass
    return methods


def _groups(recipes, stats, methods):
    groups = defaultdict(list)
    for slot, recipe in enumerate(recipes):
        if recipe is None:
            recipe = '', (), methods.get(slot, 'no_recipe'), False
        if not isinstance(recipe, (tuple, list)) or len(recipe) != 4:
            stats['bad'] += 1
            continue
        ref, tints, method, original = recipe
        if method not in METHODS:
            stats['unimplemented'] += 1
            stats['unimplemented_'+(method if method in SKIPPED else 'other')] += 1
            continue
        if (not items.resource(ref) or type(original) is not bool or
                not isinstance(tints, (tuple, list)) or len(tints) > 16 or
                any(type(c) is not int or not 0 <= c <= 0xffffff for c in tints)):
            stats['bad'] += 1
            continue
        groups[items.resource(ref), tuple(tints), method, original].append(slot)
    return groups


def _compile(baker, groups, atlas, stats):
    jobs = []
    for recipe, slots in groups.items():
        try:
            baker.check()
            refs = _candidates(baker.source, recipe)
            if baker.source.compact and len(refs) > 64:
                raise Limited('materials')
            if refs:
                # Re-resolve on demand so many uses of the same large model
                # cannot multiply the candidate list by the number of slots.
                jobs.append((len(refs), recipe, slots, None if baker.source.compact else refs))
            else:
                stats['still'] += len(slots)
        except Limited as exc:
            exc.count(stats, len(slots))
        except items._ERRORS:
            stats['bad'] += len(slots)

    # Budget each unique variant once before duplicating its index curve for
    # aliases. Numeric and model-tag slots still get independent ABA1 tracks.
    jobs.sort(key=lambda job: (job[0], job[1][2] == 'elements', job[2][0]))
    aliases = []
    for _, recipe, slots, refs in jobs:
        try:
            if len(atlas.tracks) >= MAX_TRACKS:
                raise Limited('tracks')
            if refs is None:
                refs = _candidates(baker.source, recipe)
            result = baker.animate(recipe, refs)
            if result is None:
                stats['still'] += len(slots)
                continue
            atlas.add(slots[0], result, stats, recipe[2])
            if len(slots) > 1:
                # Reuse the packed track. Holding every rendered frame until
                # the alias pass can far exceed the deduplicated atlas size.
                aliases.append((slots, result._replace(frames=[]), recipe[2]))
        except Limited as exc:
            exc.count(stats, len(slots))
        except items._ERRORS:
            stats['bad'] += len(slots)
    for slots, result, method in aliases:
        for slot in slots[1:]:
            try:
                atlas.add(slot, result, stats, method, alias=slots[0])
            except Limited as exc:
                exc.count(stats, 1)


def build(archives, out, recipes, base_crc, *, compact=False):
    """Write optional icons.aba with one zero-based slot per ordered AIC1 row.

    Each recipe is (leaf_model_id, RGB_tints, method, vanilla_only) or None.
    For direct icons the first field is a texture ID. No inference from a tall
    PNG, an item name, or a lower pack's unrelated animation metadata.

    limited_* counts why a slot could not be animated. unimplemented_* counts
    unsupported methods. approximate_* marks shortened loops or primary-only
    fallbacks. sampled_mixed uses the preview's discrete 1/32 mix levels.
    """
    if type(base_crc) is not int or not 0 <= base_crc <= 0xffffffff or len(recipes) > 65535:
        raise ValueError('invalid base icon atlas identity')
    stats = Counter(dict.fromkeys(('bad', 'limited', 'still', 'unimplemented', 'interpolated',
                                   'multi', 'single', 'server_tracks', 'recovered', 'sampled_mixed',
                                   'approximate', 'approximate_sequence', 'approximate_period',
                                   'shortened_cycle', 'primary_only', *METHODS), 0))
    for reason in SKIPPED:
        stats['unimplemented_'+reason] = 0
    groups = _groups(recipes, stats, {} if compact else _missing_methods(Path(out), recipes, base_crc))
    source = items.Sources(archives, compact=compact)
    baker = Baker(source)
    atlas = Atlas()
    try:
        _compile(baker, groups, atlas, stats)
    finally:
        baker.sprite.cache_clear()
        source.close()
    size = atlas.write(Path(out), base_crc, len(recipes))
    return dict(stats, slots=len(recipes), tracks=len(atlas.tracks), frames=atlas.steps,
                tiles=len(atlas.tiles), bytes=size, fallback=stats['bad']+stats['limited'],
                unique_recipes=len(groups), renders=baker.draws, recovered_sheets=len(baker.recovered))
