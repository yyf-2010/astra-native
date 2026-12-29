"""Build a bounded optional animation companion for the private ABQ1 atlas."""
from collections import Counter
import json
import os
from pathlib import Path
import struct
import zipfile
import zlib

from controller import skin_assets as skin
from tools import block_cache as blocks
from tools.item_visuals import _pack_png

HEADER = struct.Struct('<4sHH6I')
TRACK = struct.Struct('<IIHHI')
FRAME = struct.Struct('<IHH')
MAX_TRACKS = 1024
MAX_SEQUENCE = 2048
MAX_TILES = 8192
MAX_STEPS = 65536
MAX_TOTAL = 8 << 20
FLUIDS = ('water_still', 'water_flow', 'lava_still', 'lava_flow')


def schedule(meta, count, *, recover=False):
    if not isinstance(meta, dict):
        meta = {}
    ticks = meta.get('frametime', 1)
    def positive(n):
        return (type(n) is int or (recover and type(n) is float)) and 1 <= n <= 65535
    if not positive(ticks):
        raise ValueError('animation duration')
    order = meta.get('frames', [])
    if not isinstance(order, list) or max(count, len(order)) > MAX_SEQUENCE:
        raise ValueError('animation length')
    elapsed = 0
    result = []
    for entry in order or range(count):
        index = entry.get('index') if isinstance(entry, dict) else entry
        duration = entry.get('time', ticks) if isinstance(entry, dict) else ticks
        if recover and type(index) is int and not 0 <= index < count:
            continue
        if type(index) is not int or not 0 <= index < count or not positive(duration):
            raise ValueError('invalid frame')
        elapsed += duration
        # Round the absolute end, not each duration. 2.5 ticks thus stays
        # five ticks per pair, without a cumulative timing error.
        result.append((index, int(elapsed + .5)))
    if not result or (len(order)>1 and len(result)<2):
        raise ValueError('empty animation')
    return result, meta.get('interpolate') is True


def _sprites(source, recipe):
    resource = recipe['resource']
    path = blocks._path('textures', blocks._id(resource), '.png')
    def decode(data, index):
        if source.archives[index][1]:
            data, _ = _pack_png(data)
        sheet = skin.png(data, max_side=16384)
        if len(sheet[2]) > 1 << 20:
            raise ValueError('animation size')
        return sheet
    image, rank, _ = source._read(path, decode)
    if image is None or tuple(recipe['sheet']) != image[:2]:
        raise ValueError('sheet mismatch')
    w, h, rgba = image
    _, _, fw, fh = recipe['rect']
    if fw < 1 or fh < 1 or w % fw or h % fh or w//fw * (h//fh) != recipe['frame_count']:
        raise ValueError('frame rect')
    root, _, _ = source.document(path+'.mcmeta', rank)
    meta = root.get('animation') if root and not recipe['inferred'] else {}
    sequence, interpolate = schedule(meta, recipe['frame_count'], recover=source.archives[rank][1])
    if sequence[0][0] != recipe['frame']:
        raise ValueError('first frame mismatch')
    cache = {}
    frames = []
    for index, end in sequence:
        if index not in cache:
            x, y = (index % (w//fw))*fw, (index // (w//fw))*fh
            pixels = b''.join(rgba[start:start+4*fw] for start in
                              (4*(w*row+x) for row in range(y,y+fh)))
            sampled = blocks._sample((fw, fh, pixels))
            tile, _ = blocks._encode(sampled, recipe['tint'])
            cache[index] = tile.pixels if tile else bytes(768)
        frames.append((cache[index], end))
    return frames, interpolate


def build(archives, out):
    """Tie every track to the verified atlas CRC, including four fluid slots."""
    out = Path(out)
    report = json.loads((out / 'blocks.audit.json').read_bytes())
    summary = report['summary']
    base_crc, base_count = summary['crc32'], summary['ntextures']
    entries = list(report.get('static_frames', []))
    return bake(archives, out, base_crc, base_count, entries)


def bake(archives, out, base_crc, base_count, entries, objects=False, *, compact=False):
    """Shared clock format; indices and CRCs stay local to their own atlas."""
    out = Path(out)
    source = blocks.Visuals(sorted(archives, key=lambda pair: not pair[1]), compact=compact)
    counts = Counter()
    tracks, steps, tiles = bytearray(), bytearray(), {}
    try:
        for i, name in enumerate(() if objects else FLUIDS):
            # Air/water boundaries and levels remain native. Only the colour
            # and frame timing of their visible faces come from the pack.
            image, frame, _ = source.image('minecraft:block/'+name, True)
            if image is None:
                continue
            if frame:
                recipe = dict(frame._asdict())
            else:
                recipe = dict(resource='minecraft:block/'+name, sheet=image[:2],
                              rect=(0, 0, *image[:2]), frame_count=1, frame=0, inferred=True)
            entries.append(dict(recipe, texture_id=base_count+i, tint=0x3f76e4 if i<2 else 0xffffff))
        for recipe in sorted(entries, key=lambda r: r['texture_id']):
            slot = recipe['texture_id']
            fluid = slot >= base_count
            if not fluid and recipe.get('inferred'):
                # A strip can contain a sprite sheet, embedded UV regions
                # or alternate variants. Do not cycle it without a clock.
                counts['no_schedule'] += 1
                continue
            try:
                frames, blend = _sprites(source, recipe)
            except (ValueError, OSError, RecursionError, zlib.error, zipfile.BadZipFile):
                counts['bad'] += 1
                continue
            if not fluid and len(frames) < 2:
                counts['still'] += 1
                continue
            if (counts['tracks'] >= MAX_TRACKS or len(steps)//FRAME.size+len(frames)>MAX_STEPS
                    or len(tiles.keys() | {f[0] for f in frames}) > MAX_TILES):
                counts['limited'] += 1
                continue
            tracks += TRACK.pack(slot, len(steps)//FRAME.size, len(frames), int(blend), frames[-1][1])
            for pixels, end in frames:
                steps += FRAME.pack(end, tiles.setdefault(pixels, len(tiles)), 0)
            counts['tracks'] += 1
            counts['fluid'] += int(fluid)
            counts['interpolated'] += int(blend)
    finally:
        source.close()
    if not tracks:
        return dict(counts, tracks=0)
    size = HEADER.size + len(tracks) + len(steps) + 768*len(tiles)
    if size > MAX_TOTAL:
        raise ValueError('motion companion too large')
    fields = (b'ABA1',774,16,base_crc,base_count,counts['tracks'],len(steps)//FRAME.size,len(tiles))
    checksum = zlib.crc32(steps, zlib.crc32(tracks, zlib.crc32(HEADER.pack(*fields,0)[:-4])))
    for tile in tiles:
        checksum = zlib.crc32(tile, checksum)
    path = out / ('objects.aba' if objects else 'blocks.aba')
    with os.fdopen(os.open(path,os.O_CREAT|os.O_WRONLY|os.O_EXCL,0o600),'wb') as f:
        f.write(HEADER.pack(*fields,checksum))
        f.write(tracks)
        f.write(steps)
        f.writelines(tiles)
    return dict(counts, frames=len(steps)//FRAME.size, tiles=len(tiles), bytes=size)
