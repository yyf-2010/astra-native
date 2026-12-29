"""Bounded, offline preview of one Java block/item model (models/, never items/).

The caller owns path filtering, parent/child resolution and archive quotas.
Pass UTF-8 bytes after integrity checks. A ValueError rejects only this model.
No file access, pack-global state, external decoders or retained model cache.

Allow up to 16,384 elements within 3 MiB. Bound each element to 16 KiB
and 256 raw structural units, all metadata values together to 128 KiB and
8,192 units. At most 16 nested containers and 512 distinct texture slots.
Models outside this ordinary geometry subset must fall back in the caller.
"""

import heapq
import json
import math
import re
import struct

__all__ = ("preview_model",)

_INPUT = 3 << 20
_JSON_BYTES = 256 << 10
_JSON_UNITS = 16384
_TARGET_BYTES = 80 << 10
_TARGET_COUNT = 128
_MAX_DEPTH = 16
_MAX_ELEMENTS = 16384
_ELEMENT_BYTES = 16 << 10
_ELEMENT_UNITS = 256
_META_BYTES = 128 << 10
_META_UNITS = 8192
_MAX_TEXTURES = 512
_SIDES = ("west", "down", "north", "east", "up", "south")
_RESOURCE = re.compile(r"(?:[a-z0-9_.-]+:)?[a-z0-9_./-]+")
_SPACE = re.compile(rb"[ \t\r\n]*")
_MARK = re.compile(rb'\\.|["{}\[\]]')
_SCALAR = re.compile(rb'[^ \t\r\n,}\]]{1,64}')


def _require(ok):
    if not ok:
        raise ValueError("invalid model")


def _units(data, start=0, end=None):
    return sum(data.count(ch, start, end) for ch in (b",", b"[", b"{"))


def _pairs(pairs):
    result = dict(pairs)
    _require(len(result) == len(pairs))
    return result


def _integer(token):
    _require(len(token) <= 64)
    return int(token)


def _float(token):
    _require(len(token) <= 64)
    value = float(token)
    _require(math.isfinite(value))
    return value


def _constant(token):
    raise ValueError("non-finite number")


_DECODER = json.JSONDecoder(object_pairs_hook=_pairs, parse_constant=_constant,
                            parse_int=_integer, parse_float=_float)
_BAD_CHAR = re.compile("[\x00\ud800-\udfff]")


def _check_strings(obj):
    # UTF-8 validation does not catch NUL or lone surrogates written as \uXXXX.
    if isinstance(obj, str):
        _require(not _BAD_CHAR.search(obj))
    elif isinstance(obj, list):
        for value in obj:
            _check_strings(value)
    elif isinstance(obj, dict):
        for key, value in obj.items():
            _check_strings(key)
            _check_strings(value)


def _decode(data, start, end):
    raw = data[start:end]
    obj = _DECODER.decode(raw.decode("utf-8"))
    if b"\\u" in raw:
        _check_strings(obj)
    return obj


def _end(data, start, limit, depth):
    """Find a bounded fragment *before* decoding. The decoder checks grammar."""
    stop = min(len(data), start + limit)
    _require(start < stop)
    first = data[start]
    if first not in b'"{[':
        match = _SCALAR.match(data, start, stop)
        _require(match)
        return match.end()
    quoted = False
    level = depth
    for match in _MARK.finditer(data, start, stop):
        c = data[match.start()]
        if c == 92:  # Backslash + next byte. An escape outside a string is invalid.
            _require(quoted)
        elif c == 34:
            quoted = not quoted
            if not quoted and first == 34:
                return match.end()
        elif not quoted:
            if c in b"{[":
                level += 1
                _require(level <= _MAX_DEPTH)
            else:
                level -= 1
                if level == depth:
                    return match.end()
    raise ValueError("unterminated or oversized value")


def _skip(data, pos):
    return _SPACE.match(data, pos).end()


def _parse(data):
    # Parse exactly the outer object and its elements array here. Every key,
    # metadata value and element (including discarded ones) goes through JSON.
    fields = {}
    samples = _Samples()
    pos = _skip(data, 0)
    _require(data.startswith(b"{", pos))
    remaining, units = _META_BYTES, _META_UNITS
    seen = set()
    while True:
        pos = _skip(data, pos + 1)
        _require(len(seen) < 64 and data.startswith(b'"', pos))
        end = _end(data, pos, 1024, 1)
        key = _decode(data, pos, end)
        _require(key not in seen and key != "model")
        seen.add(key)
        pos = _skip(data, end)
        _require(data.startswith(b":", pos))
        pos = _skip(data, pos + 1)
        if key == "elements":
            _require(data.startswith(b"[", pos))
            while True:
                pos = _skip(data, pos + 1)
                _require(len(samples) < _MAX_ELEMENTS and data.startswith(b"{", pos))
                end = _end(data, pos, _ELEMENT_BYTES, 2)
                _require(_units(data, pos, end) <= _ELEMENT_UNITS)
                samples.add(pos, end, _decode(data, pos, end))
                pos = _skip(data, end)
                if data.startswith(b"]", pos):
                    pos += 1
                    break
                _require(data.startswith(b",", pos))
        else:
            end = _end(data, pos, remaining, 1)
            remaining -= end - pos
            units -= _units(data, pos, end)
            _require(units >= 0)
            fields[key] = _decode(data, pos, end)
            pos = end
        pos = _skip(data, pos)
        if data.startswith(b"}", pos):
            _require(_skip(data, pos + 1) == len(data))
            break
        _require(data.startswith(b",", pos))
    return fields, samples


def _resource(value):
    _require(isinstance(value, str) and 0 < len(value) <= 240 and
             _RESOURCE.fullmatch(value) and
             all(p not in ("", ".", "..") for p in value.replace(":", "/").split("/")))


def _variable(key):
    _require(isinstance(key, str) and 0 < len(key) <= 240 and
             not key.startswith("#") and key.isprintable() and key.strip())


def _texture(value):
    _require(isinstance(value, str) and len(value) <= 240)
    if value.startswith("#"):
        _variable(value[1:])
    else:
        _resource(value)


def _numeric(value, bound):
    return type(value) in (float, int) and -bound <= value <= bound


def _vector(value, length=3, bound=4096):
    _require(isinstance(value, list) and len(value) == length and
             all(_numeric(c, bound) for c in value))
    return value


def _metadata(fields):
    if "parent" in fields:
        _resource(fields["parent"])
    _require(type(fields.get("ambientocclusion", True)) is bool)
    _require(fields.get("gui_light", "side") in ("front", "side"))
    display = fields.get("display", {})
    _require(isinstance(display, dict))
    for transform in display.values():
        _require(isinstance(transform, dict))
        for key in ("rotation", "translation", "scale"):
            if key in transform:
                _vector(transform[key], bound=1e9)
    textures = fields.get("textures", {})
    _require(isinstance(textures, dict) and len(textures) <= _MAX_TEXTURES)
    for key, value in textures.items():
        _variable(key)
        _texture(value)
    # A missing local name may be supplied by a parent or a child. Reject
    # locally provable cycles and chains too long for item_cache._resolve.
    for key in textures:
        value = "#" + key
        for _ in range(23):
            if not value.startswith("#") or value[1:] not in textures:
                break
            value = textures[value[1:]]
        _require(not value.startswith("#") or value[1:] not in textures)
    overrides = fields.get("overrides", [])
    _require(isinstance(overrides, list))
    for override in overrides:
        _require(isinstance(override, dict))
        _resource(override.get("model"))
        predicate = override.get("predicate")
        _require(isinstance(predicate, dict))
        for name, value in predicate.items():
            _resource(name)
            _require(_numeric(value, 3.403e38))


def _bounds(element):
    low = _vector(element.get("from"))
    high = _vector(element.get("to"))
    center = [(a + b) * .5 for a, b in zip(low, high)]
    half = [abs(a - b) * .5 for a, b in zip(low, high)]
    if "rotation" in element:
        rot = element["rotation"]
        _require(isinstance(rot, dict) and rot.get("axis") in ("x", "y", "z"))
        angle = rot.get("angle")
        _require(_numeric(angle, 360) and type(rot.get("rescale", False)) is bool)
        origin = _vector(rot["origin"]) if "origin" in rot else (8, 8, 8)
        axis = "xyz".index(rot["axis"])
        a, b = (axis + 1) % 3, (axis + 2) % 3
        angle = math.radians(angle)
        c, s = math.cos(angle), math.sin(angle)
        if rot.get("rescale"):
            _require(abs(c) >= 1e-6)
            c, s = c / abs(c), s / abs(c)
        x, y = center[a] - origin[a], center[b] - origin[b]
        center[a], center[b] = origin[a] + c*x - s*y, origin[b] + s*x + c*y
        u, v = half[a], half[b]
        half[a], half[b] = abs(c)*u + abs(s)*v, abs(s)*u + abs(c)*v
    # Reserve headroom for signed 16-bit block vertices and quarter turns.
    _require(all(abs(m - 8) + d <= 2039 for m, d in zip(center, half)))
    return tuple(m - d for m, d in zip(center, half)) + tuple(
        m + d for m, d in zip(center, half))


def _face(side, face):
    _require(side in _SIDES and isinstance(face, dict))
    _texture(face.get("texture"))
    if "uv" in face:
        _vector(face["uv"], 4, 2047)
    _require(face.get("cullface", side) in _SIDES)
    turn = face.get("rotation", 0)
    _require(_numeric(turn, 270) and turn in (0, 90, 180, 270))
    tint = face.get("tintindex", -1)
    _require(type(tint) is int and -1 <= tint <= 0x7fffffff)
    _require(type(face.get("double_sided", False)) is bool)
    return face["texture"]


# Just offsets, rotated bounds and a size score. Even at the count ceiling
# this is 1 MiB of records, independent of how many faces the elements have.
_RECORD = struct.Struct("<II7d")


class _Samples:
    def __init__(self):
        self.records = bytearray()
        self.materials = {}
        self.lo = [math.inf] * 3
        self.hi = [-math.inf] * 3
        self.largest = (-1, 0)

    def __len__(self):
        return len(self.records) // _RECORD.size

    def add(self, start, end, element):
        _require(isinstance(element, dict))
        bounds = _bounds(element)
        _require(type(element.get("shade", True)) is bool)
        light = element.get("light_emission", 0)
        _require(type(light) is int and 0 <= light <= 15)
        faces = element.get("faces")
        _require(isinstance(faces, dict) and 1 <= len(faces) <= 6)
        x, y, z = [abs(b - a) for a, b in zip(element["from"], element["to"])]
        areas = (y*z, z*x, x*y)
        volume = x*y*z
        # Projected area also gives zero-thickness crossed sprites a chance.
        score = max(areas) + volume ** (2/3)
        index = len(self)
        visible = False
        for side, face in faces.items():
            key = _face(side, face)
            visible |= areas[_SIDES.index(side) % 3] > 0
            if key not in self.materials or score > self.materials[key][0]:
                self.materials[key] = (score, index)
                _require(len(self.materials) <= _MAX_TEXTURES)
        _require(visible)
        if volume > self.largest[0]:
            self.largest = (volume, index)
        for axis in range(3):
            self.lo[axis] = min(self.lo[axis], bounds[axis])
            self.hi[axis] = max(self.hi[axis], bounds[axis+3])
        self.records.extend(_RECORD.pack(start, end, *bounds, score))

    def _point(self, row):
        return tuple(((row[i+2] + row[i+5]) * .5 - self.lo[i]) /
                     max(self.hi[i] - self.lo[i], 1e-12) for i in range(3))

    def order(self):
        """Keep support planes and large details, then cover all six views."""
        # For each projected cell retain the outermost element on either
        # side, breaking ties by size and then source order. Aspect-adapted
        # grids give a rod up to 128 longitudinal bins and a sheet a full
        # plane of samples. Opposite directions share the same grid.
        spans = [max(high - low, 1e-12) for low, high in zip(self.lo, self.hi)]
        grids = []
        for axis in range(3):
            a, b = (axis + 1) % 3, (axis + 2) % 3
            width = round(math.sqrt(_TARGET_COUNT * spans[a] / spans[b]))
            width = min(_TARGET_COUNT, max(1, width))
            grids.append((a, b, width, _TARGET_COUNT // width))
        grids *= 2
        views = {}
        extremes = [(-math.inf,)] * 6
        large = []
        for i, row in enumerate(_RECORD.iter_unpack(self.records)):
            score = row[-1]
            point = self._point(row)
            for side, (a, b, w, h) in enumerate(grids):
                key = (side, min(w-1, int(point[a] * w)), min(h-1, int(point[b] * h)))
                rank = (row[side+2] * (-1 if side < 3 else 1), score, -i)
                if rank > extremes[side]:
                    extremes[side] = rank
                if key not in views or rank > views[key]:
                    views[key] = rank
            heapq.heappush(large, (score, -i))
            if len(large) > 12:
                heapq.heappop(large)

        # Keep the source order only at emission. Fixed tie breaks here keep
        # the preview reproducible independently of Python's string hash seed.
        large.sort(reverse=True)
        anchors = [self.largest[1], -large[0][1]]
        anchors.extend(-entry[-1] for entry in extremes)
        anchors.extend(-neg for size, neg in large if size > large[-1][0])
        materials = sorted(self.materials.values(), key=lambda pair: (-pair[0], pair[1]))
        anchors.extend(i for _, i in materials[:24])
        chosen = dict.fromkeys(anchors)
        yield from chosen

        # Greedy farthest centers on the outside shell. At most 768 points,
        # regardless of input size. Normalization keeps narrow models spread.
        pool = {}
        for _, size, neg in views.values():
            i = -neg
            if i not in chosen:
                pool[i] = [self._point(_RECORD.unpack_from(self.records, i * _RECORD.size)),
                           math.inf, 1 + math.sqrt(size / large[0][0])]
        recent = list(chosen)
        while pool and len(chosen) < _TARGET_COUNT:
            for last in recent:
                x, y, z = self._point(_RECORD.unpack_from(self.records, last * _RECORD.size))
                for entry in pool.values():
                    a, b, c = entry[0]
                    d = (x-a)**2 + (y-b)**2 + (z-c)**2
                    if d < entry[1]:
                        entry[1] = d
            best = max(pool, key=lambda i: (pool[i][1] * pool[i][2], -i))
            del pool[best]
            chosen[best] = None
            yield best
            recent = [best]

        # A line or a stack of coplanar elements may fill very few cells.
        # Visit the remaining material champions and stratified source ranges.
        for _, i in materials[24:]:
            if i not in chosen:
                chosen[i] = None
                yield i
        bins = 1
        while bins < len(self) * 2:
            for k in range(1, 2*bins, 2):
                i = k * len(self) // (2*bins)
                if i not in chosen:
                    chosen[i] = None
                    yield i
            bins *= 2

    def encode(self, data, fields):
        # Editor group indices refer to the original array and cannot survive
        # filtering. Keep display transforms, bindings and runtime extensions.
        fields.pop("groups", None)
        prefix = _compact(fields)[:-1] + (b"," if fields else b"") + b'"elements":['
        available = min(_JSON_BYTES, max(_TARGET_BYTES, len(prefix) + _ELEMENT_BYTES + 2))
        remaining = available - len(prefix) - 2
        units = _JSON_UNITS - _units(prefix)
        kept = []
        # Cap replacement attempts even if nearly all remaining parts are
        # too big. The generator's chosen-index set also stays bounded.
        for attempt, i in enumerate(self.order()):
            if attempt == 2 * _TARGET_COUNT:
                break
            start, end = struct.unpack_from("<II", self.records, i * _RECORD.size)
            part = _compact(_decode(data, start, end))
            cost = len(part) + bool(kept)
            count = _units(part) + bool(kept)
            if cost <= remaining and count <= units:
                kept.append((i, part))
                remaining -= cost
                units -= count
            if len(kept) == _TARGET_COUNT or remaining < 32 or units < 8:
                break
        _require(kept)
        result = prefix + b",".join(part for _, part in sorted(kept)) + b"]}"
        _require(len(result) <= _JSON_BYTES and _units(result) <= _JSON_UNITS)
        return result


def _compact(value):
    return json.dumps(value, ensure_ascii=False, allow_nan=False,
                      separators=(",", ":")).encode("utf-8")


def preview_model(data: bytes) -> bytes:
    """Validate one model, returning the input verbatim or a bounded subset.

    Only explicit element arrays can be reduced. A small parent-only model is
    passed through. The caller must still check inherited resources and budgets.
    """
    try:
        _require(type(data) is bytes and 0 < len(data) <= _INPUT and b"\0" not in data)
        fields, samples = _parse(data)
        _metadata(fields)
        if (len(samples) <= 256 and len(data) <= _JSON_BYTES and
                _units(data) <= _JSON_UNITS):
            _require(samples or "parent" in fields)
            return data
        _require(samples)
        return samples.encode(data, fields)
    except (ValueError, OverflowError, RecursionError, MemoryError):
        pass
    # Do not retain the decoder's input, error context or asset-specific text.
    raise ValueError("invalid or over-budget model")
