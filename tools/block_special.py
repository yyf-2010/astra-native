"""Static block-entity previews for the 1.21.11 block-model compiler.

Use special() only after resolving the blockstate, its parents and multipart
models. Use supplement() to add a book or bell body to an existing stand.
The allowlist excludes invisible states, moving contents and fluids.
Only state properties and the caller's PNGs are used. No block entity payload,
player profile, sign text, animation or executable from a pack is needed.
"""
from functools import lru_cache
import hashlib


_DYES = {
    "white": 0xF9FFFE, "orange": 0xF9801D, "magenta": 0xC74EBD, "light_blue": 0x3AB3DA,
    "yellow": 0xFED83D, "lime": 0x80C71F, "pink": 0xF38BAA, "gray": 0x474F52,
    "light_gray": 0x9D9D97, "cyan": 0x169C9C, "purple": 0x8932B8, "blue": 0x3C44AA,
    "brown": 0x835432, "green": 0x5E7C16, "red": 0xB02E26, "black": 0x1D1D21,
}
_WOODS = ("oak", "spruce", "birch", "jungle", "acacia", "dark_oak", "mangrove",
          "cherry", "pale_oak", "bamboo", "crimson", "warped")
_COPPER = ("", "exposed_", "weathered_", "oxidized_")
_HEADS = {
    "skeleton_skull": ("skeleton/skeleton", 32, "bone_block_side"),
    "wither_skeleton_skull": ("skeleton/wither_skeleton", 32, "blackstone"),
    "creeper_head": ("creeper/creeper", 32, "lime_wool"),
    "zombie_head": ("zombie/zombie", 64, "green_wool"),
    "player_head": ("player/wide/steve", 64, "terracotta"),
    "piglin_head": ("piglin/piglin", 64, "pink_terracotta"),
    "dragon_head": ("enderdragon/dragon", 256, "blackstone"),
}


def _read(load, path, size=(1, 1)):
    # Cache pixels, never a loader or a lookup by resource name alone. A
    # second compilation in the same process may select a different pack.
    try:
        image = load("minecraft:" + path)
        if image is None:
            return None
        w, h, rgba = image
        if (type(w) is not int or type(h) is not int or not 0 < w <= 4096 or not 0 < h <= 4096
                or not isinstance(rgba, (bytes, bytearray)) or len(rgba) != w*h*4):
            return None
        # A vertically stacked pack animation has no timing metadata in
        # this interface. Preserve the sheet aspect and freeze its first frame.
        height, remainder = divmod(w*size[1], size[0])
        if not remainder and 0 < height < h and h % height == 0:
            h = height
            rgba = rgba[:4*w*h]
        return w, h, bytes(rgba)
    except Exception:
        # The decoder belongs to the caller. A missing/bad override affects
        # only this sheet, and never aborts the block registry conversion.
        return None


@lru_cache(maxsize=256)
def _samples(origin, span, side, reference):
    """One-dimensional crop weights, in the original sheet's UV units."""
    unit = 16*reference
    # Keep pixel edges sharp on small sprites. For long strips (e.g. the
    # 40-pixel banner) and HD art, integrate coverage instead of skipping rows.
    if span <= 16 and side*span < 2*unit:
        return [(((32*origin + (2*x+1)*span)*side//(2*unit), 1),) for x in range(16)]
    weights = []
    for x in range(16):
        lo = (16*origin + x*span)*side
        hi = lo + span*side
        weights.append([(j, min(hi, (j+1)*unit)-max(lo, j*unit))
                        for j in range(lo//unit, (hi+unit-1)//unit)])
    return weights


@lru_cache(maxsize=128)
def _crop(image, size, u, v, width, height):
    w, h, rgba = image
    cols = _samples(u, width, w, size[0])
    rows = _samples(v, height, h, size[1])
    out = bytearray()
    for row in rows:
        for col in cols:
            if len(row) == len(col) == 1:
                i = 4*(row[0][0]*w + col[0][0])
                out.extend(rgba[i:i+4])
                continue
            r = g = b = alpha = area = 0
            for y, dy in row:
                for x, dx in col:
                    i = 4*(y*w+x)
                    area += dx*dy
                    a = rgba[i+3]*dx*dy
                    r += rgba[i]*a
                    g += rgba[i+1]*a
                    b += rgba[i+2]*a
                    alpha += a
            # Transparent texels cannot bleed RGB into the visible part.
            div = alpha or 1
            out.extend(((r+div//2)//div, (g+div//2)//div, (b+div//2)//div,
                        (alpha+area//2)//area))
    return bytes(out)


@lru_cache(maxsize=1024)
def _rotate(tile, turns, mirror=False):
    """Rotate a 16x16 face clockwise, optionally reflecting its input U."""
    if isinstance(tile, str) or (not turns and not mirror):
        return tile
    out = bytearray()
    for y in range(16):
        for x in range(16):
            i, j = ((x, y), (y, 15-x), (15-x, 15-y), (15-y, x))[turns]
            k = 4*(16*j + (15-i if mirror else i))
            out.extend(tile[k:k+4])
    return bytes(out)


@lru_cache(maxsize=256)
def _over(top, bottom):
    """Straight-alpha RGBA, including partially covered pack overlays."""
    if isinstance(top, str):
        return bottom
    if isinstance(bottom, str):
        return top
    out = bytearray()
    for i in range(0, len(top), 4):
        a = top[i+3]*255
        b = bottom[i+3]*(255-top[i+3])
        total = a+b
        for c in range(i, i+3):
            out.append((a*top[c]+b*bottom[c]+total//2)//max(total, 1))
        out.append((total+127)//255)
    return bytes(out)


@lru_cache(maxsize=128)
def _tint(tile, rgb):
    if isinstance(tile, str):
        return tile
    color = rgb.to_bytes(3, "big")
    out = bytearray(tile)
    for c, factor in enumerate(color):
        out[c::4] = bytes((value*factor+127)//255 for value in tile[c::4])
    return bytes(out)


class _Sheet:
    """An entity UV sheet, with a normal block texture for absent regions."""
    def __init__(self, load, path, fallback, size=(64, 64)):
        self.image = _read(load, "entity/" + path, size)
        # Legacy wide skins keep the head and hat in the top 32 rows.
        if path == "player/wide/steve" and self.image and self.image[0] == 2*self.image[1]:
            size = (64, 32)
        self.size = size
        self.fallback = "minecraft:block/" + fallback

    def tile(self, u, v, w, h):
        if self.image:
            # Avoid retaining large HD overrides in the shared crop cache.
            crop = _crop if len(self.image[2]) <= 256*256*4 else _crop.__wrapped__
            raw = crop(self.image, self.size, u, v, w, h)
            if any(raw[3::4]):
                return raw
        return self.fallback

    def cube(self, u, v, w, h, d):
        # Conventional entity box UV net. With a north-facing head, image
        # left points east. Entity Y increases downwards.
        return {
            "east": self.tile(u, v+d, d, h),
            "north": self.tile(u+d, v+d, w, h),
            "west": self.tile(u+d+w, v+d, d, h),
            "south": self.tile(u+2*d+w, v+d, w, h),
            "up": _rotate(self.tile(u+d, v, w, d), 2),
            "down": _rotate(self.tile(u+d+w, v, w, d), 0, True),
        }


# Signed axes: 1,2,3 = east, up, south. The second and third columns are
# increasing U,V in the standard block model, viewed from outside each face.
_FRAME = {
    "north": (-3, -1, -2), "east": (1, -3, -2),
    "south": (3, 1, -2), "west": (-1, 3, -2),
    "up": (2, 1, 3), "down": (-2, 1, -3),
}
_NORMAL = {frame[0]: name for name, frame in _FRAME.items()}
_CARDINAL = ("north", "east", "south", "west")
_YAW = ((1, 2, 3), (3, 2, -1), (-1, 2, -3), (-3, 2, 1))


def _axis(basis, axis):
    return basis[axis-1] if axis > 0 else -basis[-axis-1]


@lru_cache(maxsize=16)
def _face_map(basis):
    result = {}
    for name, (normal, u, _) in _FRAME.items():
        dest = _NORMAL[_axis(basis, normal)]
        _, du, dv = _FRAME[dest]
        result[name] = dest, (du, dv, -du, -dv).index(_axis(basis, u))
    return result


@lru_cache(maxsize=2048)
def _resource(tile):
    # Identical crops (e.g. waxed copper, waterlogged states, banner poles)
    # share a material even across models. Names never depend on object ids.
    return "astra:block_special/" + hashlib.blake2s(tile, digest_size=12).hexdigest()


class _Model:
    def __init__(self, facing="north", *, rotation=None, lid=False):
        self.elements = []
        self.textures = {}
        self.variables = {}
        self.angle = 0
        if rotation is not None:
            # 0 = south, 4 = west, 8 = north. Bake the cardinal turn, leaving
            # only a legal +/-22.5 or +/-45 local element rotation.
            if not isinstance(rotation, str) or len(rotation) > 2 or not 0 <= int(rotation) < 16:
                raise ValueError("invalid standing rotation")
            steps = (int(rotation)+8) % 16
            turns = (steps+1)//4
            self.angle = (turns*4-steps)*22.5
            self.basis = _YAW[turns % 4]
        elif lid and facing in ("up", "down"):
            self.basis = (1, 2, 3) if facing == "up" else (1, -2, -3)
        else:
            x, y, z = _YAW[_CARDINAL.index(facing)]
            self.basis = (x, -z, y) if lid else (x, y, z)

    def box(self, lo, hi, faces, tilt=None):
        low, high = [0]*3, [0]*3
        for a, b, axis in zip(lo, hi, self.basis):
            i = abs(axis)-1
            low[i], high[i] = (a, b) if axis > 0 else (16-b, 16-a)
        element = {"from": low, "to": high, "faces": {}}
        if self.angle:
            element["rotation"] = {"axis": "y", "origin": [8, 8, 8], "angle": self.angle}
        if tilt:
            axis, angle, pivot = tilt
            world = _axis(self.basis, axis)
            origin = [0]*3
            for value, a in zip(pivot, self.basis):
                origin[abs(a)-1] = value if a > 0 else 16-value
            element["rotation"] = {"axis": "xyz"[abs(world)-1], "origin": origin,
                                   "angle": angle if world > 0 else -angle}
        mapping = _face_map(self.basis)
        for side, tile in faces.items():
            dest, turns = mapping[side]
            tile = _rotate(tile, turns)
            if isinstance(tile, str):
                resource = tile
            else:
                resource = _resource(tile)
                self.textures[resource] = (16, 16, tile)
            key = self.variables.setdefault(resource, "astra:t" + str(len(self.variables)))
            face = {"uv": [0, 0, 16, 16], "texture": "#" + key}
            if lo == (0, 0, 0) and hi == (16, 16, 16) and "rotation" not in element:
                face["cullface"] = dest
            element["faces"][dest] = face
        self.elements.append(element)

    def result(self):
        return {"elements": self.elements,
                "textures": {v: k for k, v in self.variables.items()}}, self.textures


def _chest(p, load, material, fallback):
    half = p.get("type", "single")
    suffix = {"single": "", "left": "_left", "right": "_right"}[half]
    sheet = _Sheet(load, "chest/" + material + suffix, fallback)
    m = _Model(p.get("facing", "north"))
    # A north-facing left half joins its neighbour to the east. The seam
    # side of both the chest and its half latch is unpainted in the atlas.
    x0, x1, lock0, lock1 = {
        "single": (1, 15, 7, 9), "left": (1, 16, 15, 16), "right": (0, 15, 0, 1)
    }[half]
    seam = {"left": "east", "right": "west"}.get(half)

    def piece(w, h, d, v, omit):
        # Chests use a Y-up net with the clasp on +Z (the last side strip).
        # Reverse both coordinates for upright sides after turning to north.
        faces = {}
        for side, u, width in (("east", 0, d), ("south", d, w),
                               ("west", d+w, d), ("north", 2*d+w, w)):
            if side != seam and side != omit:
                faces[side] = _rotate(sheet.tile(u, v+d, width, h), 2)
        if omit != "up":
            faces["up"] = _rotate(sheet.tile(d+w, v, w, d), 0, True)
        if omit != "down":
            faces["down"] = _rotate(sheet.tile(d, v, w, d), 2)
        return faces

    # Split the one-pixel overlap at the lid to avoid coplanar faces.
    m.box((x0, 0, 1), (x1, 9, 15), piece(x1-x0, 9, 14, 19, "up"))
    m.box((x0, 9, 1), (x1, 14, 15), piece(x1-x0, 5, 14, 0, "down"))
    sheet.fallback = "minecraft:block/iron_block"
    m.box((lock0, 7, 0), (lock1, 11, 1), piece(lock1-lock0, 4, 1, 0, "south"))
    return m


def _bed(p, load, color):
    m = _Model(p.get("facing", "north"))
    sheet = _Sheet(load, "bed/" + color, color + "_wool")
    head = p.get("part", "foot") == "head"
    v = 6 if head else 28
    faces = {
        "up": sheet.tile(6, v, 16, 16),
        "down": _rotate(sheet.tile(28, v, 16, 16), 2),
        "west": _rotate(sheet.tile(0, v, 6, 16), 3),
        "east": _rotate(sheet.tile(22, v, 6, 16), 1),
    }
    if head:
        faces["north"] = _rotate(sheet.tile(6, 0, 16, 6), 2)
    else:
        faces["south"] = _rotate(sheet.tile(22, 22, 16, 6), 2, True)
    m.box((0, 3, 0), (16, 9, 16), faces)
    sheet.fallback = "minecraft:block/oak_planks"
    z = 0 if head else 13
    for x, offset in ((0, 0), (13, 6)):
        leg = sheet.cube(50, offset + (0 if head else 12), 3, 3, 3)
        del leg["up"]
        m.box((x, 0, z), (x+3, 3, z+3), leg)
    return m


def _mount(p, wall):
    if wall:
        return _Model(p.get("facing", "north"))
    return _Model(rotation=p.get("rotation", "0"))


def _sign(p, load, wood, wall, hanging):
    m = _mount(p, wall)
    path = ("signs/hanging/" if hanging else "signs/") + wood
    sheet = _Sheet(load, path, wood + "_planks", (64, 32))
    if not hanging:
        board = sheet.cube(0, 0, 24, 12, 2)
        if wall:
            m.box((0, 4.5, 14.5), (16, 12.5, 16), board)
        else:
            m.box((0, 8, 7.25), (16, 16, 8.75), board)
            post = sheet.cube(0, 14, 2, 14, 2)
            del post["up"]
            m.box((7.25, 0, 7.25), (8.75, 8, 8.75), post)
        return m
    m.box((1, 0, 7), (15, 10, 9), sheet.cube(0, 12, 14, 10, 2))
    if wall:
        m.box((0, 14, 6), (16, 16, 10), sheet.cube(0, 0, 16, 2, 4))
    # The attached chain is a cutout triangle. The normal chain has two
    # interlocking links in adjacent UV regions, with a gap in each layer.
    sheet.fallback = "minecraft:block/iron_chain"
    if not wall and p.get("attached") == "true":
        chain = sheet.tile(14, 6, 12, 6)
        m.box((2, 10, 7.75), (14, 16, 8.25),
              {"north": chain, "south": _rotate(chain, 0, True)})
    else:
        chain = _over(sheet.tile(0, 6, 3, 6), sheet.tile(6, 6, 3, 6))
        for x in (3, 13):
            m.box((x-1.5, 10, 7.5), (x+1.5, 14 if wall else 16, 8.5),
                  {side: chain for side in _CARDINAL})
    return m


def _banner(p, load, color, wall):
    m = _mount(p, wall)
    support = _Sheet(load, "banner_base", "oak_planks")
    fabric = _Sheet(load, "banner/base", color + "_wool")
    if not fabric.image:
        fabric.image = support.image
    # Static cloth at 2/3 scale. Standing banners extend into the block
    # above, wall banners drape below their anchor. Only the cloth is dyed.
    top, z = (15, 14.5) if wall else (28, 8)
    if not wall:
        m.box((7.25, 0, 7.25), (8.75, top-1.5, 8.75), support.cube(44, 0, 2, 42, 2))
    m.box((1.25, top-1.5, z-.75), (14.75, top, z+.75), support.cube(0, 42, 20, 2, 2))
    cloth = {side: _tint(tile, _DYES[color])
             for side, tile in fabric.cube(0, 0, 20, 40, 1).items()}
    m.box((1.25, top-26.75, z-1.5), (14.75, top, z-.75), cloth)
    return m


def _shulker(p, load, color):
    m = _Model(p.get("facing", "up"), lid=True)
    suffix = "_" + color if color else ""
    sheet = _Sheet(load, "shulker/shulker" + suffix,
                   (color + "_" if color else "") + "shulker_box")
    faces = {"up": _rotate(sheet.tile(16, 0, 16, 16), 2),
             "down": _rotate(sheet.tile(32, 28, 16, 16), 0, True)}
    # The 12-pixel lid and 8-pixel base interlock. Crop both at *one*
    # texel per block pixel before compositing their four overlapping rows.
    for i, side in enumerate(("east", "north", "west", "south")):
        lid = sheet.tile(i*16, 16, 16, 16)
        base = sheet.tile(i*16, 36, 16, 16)
        if isinstance(lid, bytes) and isinstance(base, bytes):
            faces[side] = lid[:512] + _over(lid[512:768], base[512:768]) + base[768:]
        else:
            faces[side] = sheet.fallback
    m.box((0, 0, 0), (16, 16, 16), faces)
    return m


def _head(p, load, name, wall):
    path, height, fallback = _HEADS[name]
    sheet = _Sheet(load, path, fallback, (256 if height == 256 else 64, height))
    m = _mount(p, wall)
    y, z = (4, 8) if wall else (0, 4)
    if name == "piglin_head":
        m.box((3, y, z), (13, y+8, z+8), sheet.cube(0, 0, 10, 8, 8))
        m.box((6, y, z-1), (10, y+4, z), sheet.cube(31, 1, 4, 4, 1))
        for x, v in ((5, 0), (10, 4)):
            m.box((x, y, z-1), (x+1, y+2, z), sheet.cube(2, v, 1, 2, 1))
        for x, u in ((0, 39), (13, 51)):
            ear = sheet.cube(u, 6, 1, 5, 4)
            m.box((x, y+2, z+2), (x+3, y+7, z+3),
                  {"north": ear["east"], "south": ear["west"],
                   "east": ear["north"], "west": ear["south"],
                   "up": _rotate(ear["up"], 1), "down": _rotate(ear["down"], 3)})
    elif name == "dragon_head":
        # A half-scale dragon head with its jaw at rest. The snout projects
        # past the block, just like a wall-mounted head's normal overhang.
        m.box((4, y, z), (12, y+8, z+8), sheet.cube(112, 30, 16, 16, 16))
        m.box((5, y+2, z-8), (11, y+4.5, z), sheet.cube(176, 44, 12, 5, 16))
        m.box((5, y, z-8), (11, y+2, z), sheet.cube(176, 65, 12, 4, 16))
        for x in (4.5, 10.5):
            m.box((x, y+8, z+4), (x+1, y+10, z+7), sheet.cube(0, 0, 2, 4, 6))
        for x in (5.5, 9.5):
            m.box((x, y+4.5, z-7.5), (x+1, y+5.5, z-5.5), sheet.cube(112, 0, 2, 2, 4))
    else:
        faces = sheet.cube(0, 0, 8, 8, 8)
        if name == "player_head":
            # No profile lookup. Preserve any painted hat on the pack's
            # default wide player skin without creating an extra shell.
            hat = sheet.cube(32, 0, 8, 8, 8)
            faces = {key: _over(hat[key], tile) for key, tile in faces.items()}
        m.box((4, y, z), (12, y+8, z+8), faces)
    return m


def _pot(p, load):
    # The four sherds are block entity data. Use the plain side in their absence.
    m = _Model(p.get("facing", "north"))
    base = _Sheet(load, "decorated_pot/decorated_pot_base", "terracotta", (32, 32))
    side = _Sheet(load, "decorated_pot/decorated_pot_side", "terracotta", (16, 16))
    faces = dict.fromkeys(_CARDINAL, side.tile(1, 0, 14, 16))
    faces.update(up=base.tile(0, 13, 14, 14), down=base.tile(14, 13, 14, 14))
    m.box((1, 0, 1), (15, 12, 15), faces)
    m.box((5, 12, 5), (11, 13, 11),
          {key: base.tile(i*6, 11, 6, 1) for i, key in enumerate(_CARDINAL)})
    rim = base.cube(0, 0, 8, 3, 8)
    m.box((4, 13, 4), (12, 16, 12), rim)
    return m


def _conduit(p, load):
    # The resting shell is the only shape determined by the blockstate.
    sheet = _Sheet(load, "conduit/base", "conduit", (32, 16))
    m = _Model()
    m.box((5, 5, 5), (11, 11, 11), sheet.cube(0, 0, 6, 6, 6))
    return m


def _portal(p, load, gateway):
    # A static approximation of the layered sky shader. The star map has
    # sparse highlights which disappear under ordinary full-sheet averaging.
    m = _Model()
    stars = _read(load, "entity/end_portal")
    sky = _read(load, "environment/end_sky")
    tile = "minecraft:block/obsidian"
    if stars or sky:
        raw = bytearray()
        for y in range(16):
            for x in range(16):
                rgb = [5, 9, 18]
                if sky:
                    w, h, image = sky
                    k = 4*((y*h//16)*w + x*w//16)
                    for c in range(3):
                        rgb[c] += image[k+c]*image[k+3]//(255*16)
                if stars:
                    w, h, image = stars
                    for dx, dy, tint in ((0, 0, (92, 226, 202)), (37, 71, (132, 81, 231)),
                                         (109, 153, (26, 172, 190))):
                        # Sample the same regions of an HD star map.
                        sx, sy = (2*(x+dx)+1)*w//512, (2*(y+dy)+1)*h//512
                        k = 4*(sy*w + sx)
                        for c in range(3):
                            rgb[c] += image[k+c]*image[k+3]*tint[c]//65025
                raw.extend(min(v, 255) for v in rgb)
                raw.append(255)
        tile = bytes(raw)
    if gateway:
        m.box((0, 0, 0), (16, 16, 16), dict.fromkeys(_FRAME, tile))
    else:
        m.box((0, 11.5, 0), (16, 12, 16), {"up": tile, "down": tile})
    m.elements[0]["shade"] = False
    return m


def _statue(p, load, stage, fallback):
    # Approximate rigid poses, with the same atlas regions across oxidation
    # stages. A statue has neither the live golem's glowing eyes nor held gear.
    m = _Model(p.get("facing", "north"))
    sheet = _Sheet(load, "copper_golem/" + stage + "copper_golem", fallback)
    pose = p.get("copper_golem_pose", "standing")
    sitting, running, star = pose == "sitting", pose == "running", pose == "star"
    hips = 4 if sitting else 5.5 if star else 5

    def point(x, y, z):
        return 8+x*.75, (y+hips)*.75, 8+z*.75

    def part(u, v, x, y, z, w, h, d, tilt=None):
        m.box(point(x, y, z), point(x+w, y+h, z+d), sheet.cube(u, v, w, h, d), tilt)

    part(0, 15, -4, 0, -3, 8, 6, 6)       # chest
    part(0, 0, -4, 6, -5, 8, 5, 10)      # head
    part(37, 8, -1, 4, -7, 2, 4, 2)      # nose
    part(56, 0, -1, 11, -1, 2, 3, 2)     # antenna
    part(37, 0, -2, 14, -2, 4, 4, 4)
    for sign in (-1, 1):
        shoulder = point(sign*5.5, 5, 0)
        hip = point(sign*2, 0, 0)
        arm = leg = None
        if sitting:
            arm = (1, 45, shoulder)
        elif running:
            arm, leg = (1, -sign*45, shoulder), (1, sign*45, hip)
        elif star:
            arm, leg = (3, sign*45, shoulder), (3, sign*22.5, hip)
        part(36 if sign > 0 else 50, 16, 4 if sign > 0 else -7, -4, -2, 3, 10, 4, arm)
        x, u = (0, 0) if sign > 0 else (-4, 16)
        if sitting:
            foot = sheet.cube(u, 27, 4, 5, 4)
            m.box(point(x, -4, -7), point(x+4, 0, -2),
                  {"north": _rotate(foot["down"], 2), "south": foot["up"],
                   "up": foot["north"], "down": _rotate(foot["south"], 2),
                   "west": _rotate(foot["west"], 1), "east": _rotate(foot["east"], 3)})
        else:
            part(u, 27, x, -5, -2, 4, 5, 4, leg)
    return m


def _registry():
    entries = {
        "chest": (_chest, "normal", "oak_planks"),
        "trapped_chest": (_chest, "trapped", "oak_planks"),
        "ender_chest": (_chest, "ender", "obsidian"),
        "shulker_box": (_shulker, ""),
        "decorated_pot": (_pot,),
        "conduit": (_conduit,),
        "end_portal": (_portal, False),
        "end_gateway": (_portal, True),
    }
    for stage in _COPPER:
        fallback = stage + "copper" if stage else "copper_block"
        material = "copper_" + stage[:-1] if stage else "copper"
        for wax in ("", "waxed_"):
            entries[wax + stage + "copper_chest"] = (_chest, material, fallback)
            entries[wax + stage + "copper_golem_statue"] = (_statue, stage, fallback)
    for color in _DYES:
        entries[color + "_bed"] = (_bed, color)
        entries[color + "_banner"] = (_banner, color, False)
        entries[color + "_wall_banner"] = (_banner, color, True)
        entries[color + "_shulker_box"] = (_shulker, color)
    for wood in _WOODS:
        for wall in (False, True):
            prefix = wood + ("_wall_" if wall else "_")
            entries[prefix + "sign"] = (_sign, wood, wall, False)
            entries[prefix + "hanging_sign"] = (_sign, wood, wall, True)
    for name in _HEADS:
        mob, suffix = name.rsplit("_", 1)
        entries[name] = (_head, name, False)
        entries[mob + "_wall_" + suffix] = (_head, name, True)
    return entries


_SPECIAL = _registry()


def special(name, properties, load_png):
    """Return (JSON block model, {resource: (16, 16, RGBA)}) or None.

    All state transforms are already in the model. Apply no blockstate
    rotation. Resolve any minecraft: fallback with the normal material path.
    Each call owns fresh dictionaries. Cached pixel data is immutable.
    """
    if not isinstance(name, str) or name not in _SPECIAL or not isinstance(properties, dict):
        return None
    build, *args = _SPECIAL[name]
    try:
        return build(properties, load_png, *args).result()
    except (KeyError, TypeError, ValueError):
        return None


def _book(p, load, lectern):
    """Open book from the shared 64x32 entity sheet, in final block space."""
    m = _Model(p.get("facing", "north") if lectern else "north")
    sheet = _Sheet(load, "enchanting_table_book", "brown_terracotta", (64, 32))
    # In the authored north-facing lectern the desk is at y=16, z=3..16,
    # pitched around the block centre. Keep two 1/16 units above it to
    # survive ABQ vertex quantization. The enchanting book floats above y=12.
    base, z = (16.125, 9.5) if lectern else (14.25, 8)
    desk = (1, -22.5, (8, 8, 8)) if lectern else None
    cover_top = base + .25
    paper_top = cover_top + .875

    def cover(x, inside, outside, tilt):
        width = 6
        # The two broad faces have different artwork. Wrap the leather
        # border around the narrow exposed edges, never sample sheet padding.
        m.box((x, base, z-5), (x+width, cover_top, z+5),
              {"up": _rotate(sheet.tile(inside, 0, width, 10), 2),
               "down": _rotate(sheet.tile(outside, 0, width, 10), 0, True),
               "north": sheet.tile(inside, 9, width, 1),
               "south": sheet.tile(inside, 0, width, 1),
               "west": _rotate(sheet.tile(inside+width-1, 0, 1, 10), 1),
               "east": _rotate(sheet.tile(inside, 0, 1, 10), 3)}, tilt)

    # The spine occupies two source pixels, compressed to a one-unit hinge.
    spine = sheet.tile(12, 0, 2, 10)
    m.box((7.5, base, z-5.0625), (8.5, base+.375, z+5.0625),
          {"up": _rotate(spine, 2), "down": sheet.tile(14, 0, 2, 10),
           "north": sheet.tile(12, 9, 2, 1), "south": sheet.tile(12, 0, 2, 1),
           "east": _rotate(spine, 3), "west": _rotate(spine, 1)}, desk)
    for sign in (-1, 1):
        hinge = 8 + sign*.5
        tilt = desk or (3, sign*22.5, (hinge, base, z))
        sheet.fallback = "minecraft:block/brown_terracotta"
        if sign < 0:
            cover(hinge-6, 6, 16, tilt)
        else:
            cover(hinge, 22, 0, tilt)

        # Both page stacks carry paper on the two wide faces and the
        # layered cut edges. In the atlas the stack's depth is one pixel.
        sheet.fallback = "minecraft:block/sandstone_top"
        u = 0 if sign < 0 else 12
        x = hinge-5 if sign < 0 else hinge
        m.box((x, cover_top, z-4), (x+5, paper_top, z+4),
              {"up": _rotate(sheet.tile(u+1, 11, 5, 8), 2),
               "down": sheet.tile(u+7, 11, 5, 8),
               "north": sheet.tile(u+6, 10, 5, 1),
               "south": sheet.tile(u+1, 10, 5, 1),
               "west": _rotate(sheet.tile(u+6, 11, 1, 8), 1),
               "east": _rotate(sheet.tile(u, 11, 1, 8), 3)}, tilt)
    if not lectern:
        # A single page caught mid-turn. Opposite windings let the reader
        # see the proper reverse artwork from behind without double drawing.
        # The hinge coincides with the raised page stack after quantization.
        x, y = 7.9375, base+1.0625
        m.box((x-5, y, z-4), (x, y+.0625, z+4),
              {"up": _rotate(sheet.tile(24, 10, 5, 8), 2),
               "down": sheet.tile(29, 10, 5, 8)}, (3, -45, (x, y, z)))
    return m


def _bell(p, load):
    # The four ordinary bell variants contain only a bar and optional posts.
    # The shell hangs at the same height for every attachment and power state.
    m = _Model(p.get("facing", "north"))
    sheet = _Sheet(load, "bell/bell_body", "gold_block", (32, 32))
    body = sheet.cube(0, 0, 6, 7, 6)
    del body["down"]
    m.box((5, 6, 5), (11, 13, 11), body)
    m.box((4, 4, 4), (12, 6, 12), sheet.cube(0, 13, 8, 2, 8))
    return m


def supplement(name, properties, load_png):
    """Return only the static addition to a rendered vanilla stand, or None.

    Same (model, images) contract as special(). Append as a separate model
    with zero external rotation. The caller owns any original or pack mesh.
    """
    if not isinstance(properties, dict):
        return None
    try:
        if name == "enchanting_table":
            return _book(properties, load_png, False).result()
        if name == "lectern" and properties.get("has_book") == "true":
            return _book(properties, load_png, True).result()
        if name == "bell":
            return _bell(properties, load_png).result()
    except (KeyError, TypeError, ValueError):
        return None
    return None
