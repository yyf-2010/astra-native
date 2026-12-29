"""Small offline renderer for item-cache sprites. Only visual data is interpreted.

Coordinates in model JSON are in sixteenths, with +Y up and +Z facing the
viewer. The rasterizer is orthographic, so each quad needs just three corners.
Nothing in this module needs the native client, a display or external libraries.
"""
import math
import struct
import zlib

from controller import skin_assets as skin

WHITE = (255, 255, 255)
SIDE = 32  # 2x supersampling of the 16px atlas


def number(value):
    return type(value) in (float, int) and -1e9 <= value <= 1e9


def vector(value, default):
    if isinstance(value, (tuple, list)) and len(value) == len(default) and all(map(number, value)):
        return tuple(value)
    return default


def rgb(value, default=WHITE):
    """Both packed ARGB (often signed) and normalized RGB vectors are used."""
    if type(value) is int and -(1 << 31) <= value < (1 << 32):
        return value >> 16 & 255, value >> 8 & 255, value & 255
    if isinstance(value, (tuple, list)) and len(value) == 3 and all(map(number, value)):
        if all(0 <= x <= 1 for x in value):
            return tuple(round(x * 255) for x in value)
    return default


def tint(spec, image):
    if not isinstance(spec, dict):
        return WHITE
    kind = spec.get('type')
    if kind in ('grass', 'minecraft:grass'):
        source = image('minecraft:colormap/grass')
        temperature, rain = spec.get('temperature'), spec.get('downfall')
        if source and number(temperature) and number(rain):
            w, h, pixels = source
            temperature = max(0, min(1, temperature))
            rain = max(0, min(1, rain)) * temperature
            index = 4 * (int((1-rain)*(h-1))*w + int((1-temperature)*(w-1)))
            return tuple(pixels[index:index+3])
        return (124, 189, 107)
    return rgb(spec.get('value', spec.get('default')))


def _chunk(tag, data):
    return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag+data))


def _previous_row(line, prev, channels):
    """Carry the predictor across a skipped frame without retaining its pixels."""
    mode = line[0]
    row = bytearray(line[1:])
    if mode == 0:
        return row
    if mode > 4:
        raise ValueError('invalid strip filter')
    for i, v in enumerate(row):
        a = row[i-channels] if i >= channels else 0
        b = prev[i]
        if mode == 1:
            predictor = a
        elif mode == 2:
            predictor = b
        elif mode == 3:
            predictor = (a+b)//2
        else:
            c = prev[i-channels] if i >= channels else 0
            x, y, z = abs(b-c), abs(a-c), abs(a+b-2*c)
            predictor = a if x <= y and x <= z else b if y <= z else c
        row[i] = (v+predictor) & 255
    return row


def _strip_frame(png, w, h, top, height):
    """Reframe a tall animation without raising the shared decoder's pixel cap.

    PNG filters only refer to previous rows. Validate the original chunks,
    rebase the first selected row and delegate pixel conversion to skin.png.
    """
    bits, mode, compression, filters, interlace = png[24:29]
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}.get(mode)
    if (not channels or bits not in (1, 2, 4, 8) or compression or filters or interlace or
            w > 512 or h > 16384 or w*h > 2097152 or w*height > 262144):
        raise ValueError('unsupported item strip')
    offset = 8
    palette = bytearray()
    compressed = bytearray()
    while offset + 12 <= len(png):
        count, tag = struct.unpack_from('>I4s', png, offset)
        end = offset + count + 8
        if (end+4 > len(png) or
                zlib.crc32(png[offset+4:end]) != struct.unpack_from('>I', png, end)[0]):
            raise ValueError('bad strip chunk')
        if offset == 8:
            if tag != b'IHDR' or count != 13:
                raise ValueError('bad strip header')
        elif tag == b'IDAT':
            compressed.extend(png[offset+8:end])
        elif tag in (b'PLTE', b'tRNS'):
            palette.extend(png[offset:end+4])
        elif tag == b'IEND' and count == 0 and end+4 == len(png):
            break
        elif not tag[0] & 32:
            raise ValueError('bad strip format')
        offset = end+4
    else:
        raise ValueError('incomplete strip')
    stride = (w*bits*channels+7)//8 + 1
    decoder = zlib.decompressobj()
    if top:
        prev = bytes(stride-1)
        skipped = 0
        while skipped < top:
            count = min(top-skipped, 65536//stride)
            chunk = decoder.decompress(compressed, count*stride)
            if len(chunk) != count*stride:
                raise ValueError('short strip')
            compressed = decoder.unconsumed_tail
            for pos in range(0, len(chunk), stride):
                prev = _previous_row(chunk[pos:pos+stride], prev, channels)
            skipped += count
    rows = decoder.decompress(compressed, stride*height)
    if len(rows) != stride*height:
        raise ValueError('short frame')
    if top:
        rows = b'\0'+_previous_row(rows[:stride], prev, channels)+rows[stride:]
    # Verify the remainder with bounded scratch space. Do not retain later frames.
    length = top*stride+len(rows)
    while decoder.unconsumed_tail and length <= h*stride:
        length += len(decoder.decompress(decoder.unconsumed_tail, 65536))
    if length != h*stride or not decoder.eof or decoder.unused_data:
        raise ValueError('bad strip length')
    return (png[:8] + _chunk(b'IHDR', struct.pack('>II', w, height) + png[24:29]) +
            palette + _chunk(b'IDAT', zlib.compress(rows, 1)) + _chunk(b'IEND', b''))


def _pack_png(png):
    """Two exporter quirks found in ZIP-verified local textures.

    Discard bytes *after* a complete IEND. Rebuild CRCs only when every
    field is absent (zero), never a single bad checksum in a normal PNG.
    The shared decoder still verifies layout, dimensions and the zlib stream.
    """
    if png[-8:] == b'IEND\xaeB\x60\x82':
        return png, None
    offset = 8
    absent = True
    parts = []
    while offset+12 <= len(png) and len(parts) < 1024:
        size, tag = struct.unpack_from('>I4s', png, offset)
        end = offset+8+size
        if end+4 > len(png):
            break
        absent &= png[end:end+4] == b'\0'*4
        parts.append((tag, offset+8, end))
        offset = end+4
        if tag == b'IEND' and not size:
            if absent:
                return png[:8]+b''.join(_chunk(t, png[a:b]) for t, a, b in parts), 'zero_crcs'
            if offset < len(png):
                return png[:offset], 'after_iend'
            break
    return png, None


def frame(png, animation=None, sprite=True, pack=False):
    """Return one static sprite and the decision for the private audit."""
    if len(png) < 33 or len(png) > (1 << 20) or png[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('invalid icon PNG')
    png, normalization = _pack_png(png) if pack else (png, None)
    w, h = struct.unpack_from('>II', png, 16)
    if not w or not h:
        raise ValueError('empty PNG')
    fw, fh, index, mode = w, h, 0, None
    if isinstance(animation, dict):
        if 'width' in animation or 'height' in animation:
            fw, fh = animation.get('width', w), animation.get('height', h)
        else:
            fw = fh = min(w, h)
        if type(fw) is int and type(fh) is int and fw > 0 and fh > 0 and not (w % fw or h % fh):
            mode = 'mcmeta'
            frames = animation.get('frames')
            if isinstance(frames, list) and frames:
                for candidate in frames:
                    if isinstance(candidate, dict):
                        duration = candidate.get('time', 1)
                        if type(duration) is not int or duration <= 0:
                            continue
                        candidate = candidate.get('index')
                    if type(candidate) is int and 0 <= candidate < (w//fw)*(h//fh):
                        index = candidate
                        break
                else:
                    mode = 'invalid_frame'
        else:
            fw, fh, mode = w, h, 'invalid_size'
    if mode in (None, 'invalid_size') and sprite and h > w and h % w == 0:
        fh, mode = w, mode or 'strip'
    cols = w//fw
    x, y = (index % cols)*fw, (index//cols)*fh
    if w*h > 262144 or h > 1024:
        png = _strip_frame(png, w, h, y, fh)
        y = 0
    width, height, raw = skin.png(png)
    if (width, height) != (fw, fh):
        raw = b''.join(raw[(row*w+x)*4:(row*w+x+fw)*4] for row in range(y, y+fh))
    decision = (dict(index=index, width=fw, height=fh, count=cols*(h//fh), mode=mode)
                if mode or normalization else None)
    if normalization:
        decision['normalization'] = normalization
    return (fw, fh, raw), decision


def flat(image, color=WHITE):
    """Alpha-weighted first-frame resize, keeping 16x16 inputs pixel exact."""
    w, h, raw = image
    if w == h == 16:
        tile = raw
    else:
        tile = bytearray()
        for y in range(16):
            y0, y1 = y*h//16, (y+1)*h//16
            y1 = max(y0+1, y1)
            for x in range(16):
                x0, x1 = x*w//16, (x+1)*w//16
                x1 = max(x0+1, x1)
                total = red = green = blue = 0
                for j in range(y0, y1):
                    for pos in range(4*(j*w+x0), 4*(j*w+x1), 4):
                        a = raw[pos+3]
                        total += a
                        red += a*raw[pos]
                        green += a*raw[pos+1]
                        blue += a*raw[pos+2]
                div = max(1, total)
                tile.extend((red//div, green//div, blue//div, total//((x1-x0)*(y1-y0))))
    if color != WHITE:
        tile = bytearray(tile)
        for channel, factor in enumerate(color):
            tile[channel::4] = bytes((v*factor+127)//255 for v in tile[channel::4])
    return bytes(tile)


def _over(front, back):
    if front[3] == 255 or not back[3]:
        return front
    if not front[3]:
        return back
    a = front[3]*255
    b = back[3]*(255-front[3])
    return ((front[0]*a+back[0]*b)//(a+b), (front[1]*a+back[1]*b)//(a+b),
            (front[2]*a+back[2]*b)//(a+b), (a+b+127)//255)


def composite(layers):
    if not layers:
        return None
    if len(layers) == 1:
        return layers[0]
    result = bytearray(layers[0])
    for layer in layers[1:]:
        for p in range(0, len(result), 4):
            if layer[p+3]:
                result[p:p+4] = bytes(_over(layer[p:p+4], result[p:p+4]))
    return bytes(result)


def palette(image, before, after):
    """Resolve a virtual armor-trim texture using the pack's color tables."""
    if not image or not before or not after or before[:2] != after[:2]:
        return None
    if len(before[2]) > 4096:
        return None
    colors = {before[2][p:p+3]: after[2][p:p+4] for p in range(0, len(before[2]), 4)
              if before[2][p+3]}
    w, h, raw = image
    out = bytearray(raw)
    for p in range(0, len(raw), 4):
        if raw[p+3]:
            color = colors.get(raw[p:p+3])
            if color:
                out[p:p+3] = color[:3]
                out[p+3] = (raw[p+3]*color[3]+127)//255
    return w, h, bytes(out)


def _rotation(angles):
    """Matrix for the GUI's X * Y * Z rotation."""
    x, y, z = map(math.radians, angles)
    a, b, c = math.cos(x), math.cos(y), math.cos(z)
    u, v, w = math.sin(x), math.sin(y), math.sin(z)
    return (b*c, -b*w, v,
            u*v*c+a*w, a*c-u*v*w, -u*b,
            u*w-a*v*c, u*c+a*v*w, a*b)


def _rotate(m, x, y, z):
    return (m[0]*x+m[1]*y+m[2]*z, m[3]*x+m[4]*y+m[5]*z, m[6]*x+m[7]*y+m[8]*z)


def _corners(element, low, high, transform):
    matrix, (sx, sy, sz), (dx, dy, dz) = transform
    rotation = element.get('rotation')
    local = None
    if isinstance(rotation, dict):
        angle, axis = rotation.get('angle'), rotation.get('axis')
        if number(angle) and angle and axis in ('x', 'y', 'z'):
            local = _rotation(tuple(angle if axis == name else 0 for name in 'xyz'))
            ox, oy, oz = vector(rotation.get('origin'), (8, 8, 8))
            factor = 1
            if rotation.get('rescale'):
                factor = 1 / max(0.125, abs(math.cos(math.radians(angle))))
            fx, fy, fz = (1 if axis == name else factor for name in 'xyz')
    points = []
    for z in (low[2], high[2]):
        for y in (low[1], high[1]):
            for x in (low[0], high[0]):
                if local:
                    a, b, c = _rotate(local, (x-ox)*fx, (y-oy)*fy, (z-oz)*fz)
                    a, b, c = a+ox, b+oy, c+oz
                else:
                    a, b, c = x, y, z
                a, b, c = _rotate(matrix, (a-8)*sx, (b-8)*sy, (c-8)*sz)
                points.append(((a+dx+8)*SIDE/16, (8-b-dy)*SIDE/16, c+dz))
    return points


# Top left, top right and bottom left (outside each face).
_CORNERS = {'south': (6, 7, 4), 'north': (3, 2, 1), 'up': (2, 3, 6),
            'down': (4, 5, 0), 'west': (2, 6, 0), 'east': (7, 3, 5)}
_LIGHT = {'up': 1.0, 'down': .65, 'north': .87, 'south': .90, 'east': .73, 'west': .76}


def _uv(side, low, high):
    x, y, z = low
    X, Y, Z = high
    if side == 'up':
        return x, z, X, Z
    if side == 'down':
        return x, 16-Z, X, 16-z
    if side == 'north':
        return 16-X, 16-Y, 16-x, 16-y
    if side == 'south':
        return x, 16-Y, X, 16-y
    if side == 'east':
        return 16-Z, 16-Y, 16-z, 16-y
    return z, 16-Y, Z, 16-y


def _raster(quads, material):
    count = SIDE * SIDE
    depth = [-math.inf] * count
    colors = bytearray(4*count)
    translucent = {}
    budget = 512 * 1024
    for pos, (a, b, c, uv, face, light) in enumerate(quads):
        ax, ay, az = a
        bx, by, bz = b[0]-ax, b[1]-ay, b[2]-az
        cx, cy, cz = c[0]-ax, c[1]-ay, c[2]-az
        det = bx*cy-by*cx
        if det <= 1e-7:
            continue
        x0 = max(0, math.floor(ax + min(0, bx) + min(0, cx)))
        x1 = min(SIDE, math.ceil(ax + max(0, bx) + max(0, cx)))
        y0 = max(0, math.floor(ay + min(0, by) + min(0, cy)))
        y1 = min(SIDE, math.ceil(ay + max(0, by) + max(0, cy)))
        if x1 <= x0 or y1 <= y0:
            continue
        budget -= (x1-x0)*(y1-y0)
        if budget < 0:
            return None
        layer = material(face)
        if not layer:
            continue
        (w, h, data), (tr, tg, tb) = layer
        r, g, blue = (tr * light / 255, tg * light / 255, tb * light / 255)
        u0, v0, u1, v1 = uv
        u0, v0, du, dv = u0*w/16, v0*h/16, (u1-u0)*w/16, (v1-v0)*h/16
        turn = face.get('rotation', 0)
        for y in range(y0, y1):
            dy = y+.5-ay
            for x in range(x0, x1):
                dx = x+.5-ax
                u = (dx*cy-dy*cx)/det
                if u < 0 or u >= 1:
                    continue
                v = (dy*bx-dx*by)/det
                if v < 0 or v >= 1:
                    continue
                index = y*SIDE+x
                # Stable ordering for grass overlays and coplanar layers.
                z = az+bz*u+cz*v+pos*1e-8
                if z < depth[index]:
                    continue
                if turn == 90:
                    u, v = v, 1-u
                elif turn == 180:
                    u, v = 1-u, 1-v
                elif turn == 270:
                    u, v = 1-v, u
                tx = min(w-1, max(0, int(u0+u*du)))
                ty = min(h-1, max(0, int(v0+v*dv)))
                p = (ty*w+tx)*4
                alpha = data[p+3]
                if not alpha:
                    continue
                pixel = (int(data[p]*r+.5), int(data[p+1]*g+.5), int(data[p+2]*blue+.5), alpha)
                if alpha != 255:
                    stack = translucent.setdefault(index, [])
                    if len(stack) < 16:
                        stack.append((z, pixel))
                else:
                    depth[index] = z
                    colors[4*index:4*index+4] = bytes(pixel)
    for index, stack in translucent.items():
        p = 4*index
        color = colors[p:p+4]
        for z, pixel in sorted(stack):
            if z >= depth[index]:
                color = _over(pixel, color)
        colors[p:p+4] = bytes(color)
    return flat((SIDE, SIDE, colors))


def _frame_quads(quads, adjustments):
    # Some server meshes are authored around a world origin several model
    # heights below the GUI. Fit only clipped/tiny projections; preserve the
    # supplied rotation, relative scale, depth and all UVs.
    left = top = math.inf
    right = bottom = -math.inf
    for a, b, c, *_ in quads:
        x, y = b[0]+c[0]-a[0], b[1]+c[1]-a[1]
        left, right = min(left, a[0], b[0], c[0], x), max(right, a[0], b[0], c[0], x)
        top, bottom = min(top, a[1], b[1], c[1], y), max(bottom, a[1], b[1], c[1], y)
    size = max(right-left, bottom-top)
    if size < 1e-6 or (min(left, top, SIDE-right, SIDE-bottom) >= -1.5 and size >= SIDE*.48):
        return quads
    adjustments.add('fit_gui')
    cx, cy, zoom = (left+right)/2, (top+bottom)/2, (SIDE-2)/size

    def point(v):
        return ((v[0]-cx)*zoom+SIDE/2, (v[1]-cy)*zoom+SIDE/2, v[2])
    return [(point(a), point(b), point(c), uv, face, light)
            for a, b, c, uv, face, light in quads]


def geometry(elements, gui, light, material, adjustments=None):
    """Render inherited elements, UV rotations and the GUI display transform."""
    if not isinstance(elements, list) or not 0 < len(elements) <= 256:
        return None
    gui = gui if isinstance(gui, dict) else {}
    transform = (_rotation(vector(gui.get('rotation'), (0, 0, 0))),
                 vector(gui.get('scale'), (1, 1, 1)), vector(gui.get('translation'), (0, 0, 0)))
    quads = []
    for element in elements:
        if not isinstance(element, dict) or not isinstance(element.get('faces'), dict):
            continue
        low, high = vector(element.get('from'), (0, 0, 0)), vector(element.get('to'), (16, 16, 16))
        points = _corners(element, low, high, transform)
        diffuse = light != 'front' and element.get('shade', True) and not element.get('light_emission')
        for side, (a, b, c) in _CORNERS.items():
            face = element['faces'].get(side)
            if not isinstance(face, dict) or not isinstance(face.get('texture'), str):
                continue
            uv = vector(face.get('uv'), _uv(side, low, high))
            quads.append((points[a], points[b], points[c], uv, face, _LIGHT[side] if diffuse else 1))
    if adjustments is not None and quads:
        quads = _frame_quads(quads, adjustments)
    return _raster(quads, material) if quads else None


def transform_layer(pixels, gui):
    """Apply an explicit display.gui transformation to a generated item."""
    if not gui:
        return pixels
    face = {'texture': 'sprite', 'uv': (0, 0, 16, 16)}
    plane = {'from': (0, 0, 8), 'to': (16, 16, 8), 'faces': {'south': face, 'north': face}}
    result = geometry([plane], gui, 'front', lambda _: ((16, 16, pixels), WHITE))
    return result if result and any(result[3::4]) else pixels


# Entity-backed special items don't define their mesh in a block model.
# Use the corresponding faces on the local entity atlases. Dimensions below
# are logical UV sizes, independent of the pack's actual texture resolution.
_BANNER_COLORS = {
    'white': 0xf9fffe, 'orange': 0xf9801d, 'magenta': 0xc74ebd, 'light_blue': 0x3ab3da,
    'yellow': 0xfed83d, 'lime': 0x80c71f, 'pink': 0xf38baa, 'gray': 0x474f52,
    'light_gray': 0x9d9d97, 'cyan': 0x169c9c, 'purple': 0x8932b8, 'blue': 0x3c44aa,
    'brown': 0x835432, 'green': 0x5e7c16, 'red': 0xb02e26, 'black': 0x1d1d21,
}
_HEADS = {
    'skeleton': ('skeleton/skeleton', 32), 'wither_skeleton': ('skeleton/wither_skeleton', 32),
    'zombie': ('zombie/zombie', 64), 'creeper': ('creeper/creeper', 32),
    'player': ('player/wide/steve', 64), 'piglin': ('piglin/piglin', 64),
    'dragon': ('enderdragon/dragon', 256),
}


def special(spec, image):
    if not isinstance(spec, dict) or not isinstance(spec.get('type'), str):
        return None
    kind = spec['type'].split(':')[-1]
    elements = []
    angles, scale = (27, -34, 0), .625
    source = spec.get('texture', '')
    if not isinstance(source, str):
        return None
    namespace, _, texture = source.rpartition(':')
    namespace = namespace or 'minecraft'
    atlas = (64, 64)

    def box(low, high, front, top=None, side=None, color=WHITE):
        u, v = 16/atlas[0], 16/atlas[1]
        faces = {}
        for name, rect in (('south', front), ('north', front), ('up', top or front),
                           ('west', side or front), ('east', side or front)):
            x, y, X, Y = rect
            faces[name] = dict(texture=tex, color=color, uv=(x*u, y*v, X*u, Y*v))
        elements.append({'from': low, 'to': high, 'faces': faces})

    def cube(low, high, x, y, width, height, depth):
        # Unwrap the front, top and right of an entity ModelPart cuboid.
        a, b = x+depth, y+depth
        box(low, high, (a, b, a+width, b+height), (a, y, a+width, b),
            (x, b, a, b+height))

    if kind in ('head', 'player_head'):
        head = 'player' if kind == 'player_head' else spec.get('kind')
        if not isinstance(head, str) or head not in _HEADS:
            return None
        path, height = _HEADS[head]
        tex = source or 'minecraft:entity/'+path
        atlas = (256 if head == 'dragon' else 64, height)
        angles, scale = (22, -30, 0), 1.22
        if head == 'piglin':
            scale = 1
            cube((3, 4, 4), (13, 12, 12), 0, 0, 10, 8, 8)
            cube((6, 4.5, 12), (10, 7.5, 13), 31, 1, 4, 3, 1)
            for x, u in ((1, 39), (13, 51)):
                cube((x, 6, 7), (x+2, 11, 8), u, 6, 4, 5, 1)
        elif head == 'dragon':
            angles, scale = (18, -38, 0), .47
            cube((0, 0, -4), (16, 16, 12), 112, 30, 16, 16, 16)
            cube((2, 3, 12), (14, 8, 26), 176, 44, 12, 5, 16)
            cube((2, 0, 12), (14, 3, 26), 176, 65, 12, 4, 16)
            for x in (2, 12):
                cube((x, 16, -2), (x+2, 20, 4), 0, 0, 2, 4, 6)
        else:
            cube((4, 4, 4), (12, 12, 12), 0, 0, 8, 8, 8)
            if head == 'player':
                cube((3.75, 3.75, 3.75), (12.25, 12.25, 12.25), 32, 0, 8, 8, 8)
    elif kind == 'banner':
        color = spec.get('color')
        if not isinstance(color, str) or color not in _BANNER_COLORS:
            return None
        angles, scale = (10, -22, -5), .51
        tex = 'minecraft:entity/banner_base'
        box((7, -6, 7), (9, 22, 9), (46, 2, 48, 42))
        box((-1, 20, 7), (17, 22, 9), (2, 44, 22, 46))
        tex = 'minecraft:entity/banner/base'
        box((0, -1, 9), (16, 20, 9.5), (1, 1, 21, 41), color=rgb(_BANNER_COLORS[color]))
    elif kind == 'bed':
        angles, scale = (31, -40, 0), .46
        tex = namespace+':entity/bed/'+texture
        box((0, 6, -8), (16, 12, 8), (6, 0, 22, 6), (6, 6, 22, 22), (28, 6, 22, 22))
        box((0, 6, 8), (16, 12, 24), (22, 22, 38, 28), (6, 28, 22, 44), (28, 28, 22, 44))
        for x in (0, 13):
            for z in (-8, 21):
                cube((x, 2, z), (x+3, 6, z+3), 50, 0, 3, 3, 3)
    elif kind == 'chest':
        tex = namespace+':entity/chest/'+texture
        box((1, 1, 1), (15, 11, 15), (42, 43, 56, 33), (14, 19, 28, 33), (28, 43, 42, 33))
        box((1, 10, 1), (15, 15, 15), (42, 19, 56, 14), (28, 14, 42, 0), (28, 19, 42, 14))
        box((7, 8, 15), (9, 12, 16), (1, 1, 3, 5))
    elif kind == 'shulker_box':
        tex = namespace+':entity/shulker/'+texture
        cube((0, 0, 0), (16, 8, 16), 0, 28, 16, 8, 16)
        cube((0, 4, 0), (16, 16, 16), 0, 0, 16, 12, 16)
    elif kind == 'shield':
        angles, scale = (16, -26, -5), .64
        tex = 'minecraft:entity/shield_base_nopattern'
        cube((2, -3, 8), (14, 19, 9), 0, 0, 12, 22, 1)
        cube((7, 5, 2), (9, 11, 8), 26, 0, 2, 6, 6)
    elif kind == 'trident':
        atlas, angles, scale = (32, 32), (0, 0, -40), .55
        tex = 'minecraft:entity/trident'
        box((7, -9, 7), (9, 17, 9), (1, 8, 2, 32))
        box((3, 17, 7), (13, 19, 9), (5, 1, 10, 3))
        for x in (3, 7, 11):
            box((x, 19, 7), (x+2, 25 if x == 7 else 24, 9), (5, 4, 6, 8))
    elif kind == 'conduit':
        tex = 'minecraft:entity/conduit/base'
        atlas, scale = (32, 16), 1.5
        cube((5, 5, 5), (11, 11, 11), 0, 0, 6, 6, 6)
    elif kind == 'decorated_pot':
        tex = 'minecraft:entity/decorated_pot/decorated_pot_side'
        atlas = (16, 16)
        box((1, 0, 1), (15, 13, 15), (1, 0, 15, 16))
        tex = 'minecraft:entity/decorated_pot/decorated_pot_base'
        atlas = (32, 32)
        box((4, 13, 4), (12, 16, 12), (8, 8, 16, 11), (8, 0, 16, 8))
    elif kind == 'copper_golem_statue':
        tex = source
        angles, scale = (18, -32, 0), .58
        cube((4, 1, 5), (12, 7, 11), 0, 15, 8, 6, 6)
        cube((4, 7, 3), (12, 12, 13), 0, 0, 8, 5, 10)
        cube((7, 7, 13), (9, 10, 15), 56, 0, 2, 3, 2)
        cube((7, 12, 7), (9, 15, 9), 37, 8, 2, 3, 2)
        cube((6, 15, 6), (10, 17, 10), 37, 0, 4, 4, 4)
        for x, u in ((4, 0), (8, 16)):
            cube((x, -3, 6), (x+4, 1, 10), u, 27, 4, 5, 4)
        for x, u in ((1, 36), (12, 50)):
            cube((x, 0, 6), (x+3, 7, 10), u, 16, 3, 9, 4)
    else:
        return None

    def material(face):
        ref = face['texture']
        ns, _, name = ref.rpartition(':')
        if name.startswith('textures/') and name.endswith('.png'):
            ref = (ns or 'minecraft')+':'+name[9:-4]
        pixels = image(ref)
        if pixels:
            return pixels, face['color']
        return None
    return geometry(elements, {'rotation': angles, 'scale': (scale,)*3}, 'side', material)
