"""Compile private 1.21.11 preview materials from allowlisted local PNGs.

build() writes AMV1 face banks for P4 solids. build_layers() also uses the
trusted in-memory ALB1 geometry to write AVL1. Both formats are little-endian
with a 32-byte header, sorted 16-byte records and 16-byte-aligned payload.
CRC32 covers the header except the checksum itself, then the entire payload.
AVL1 flag 1 inserts an array of uint16 part indices between the records and
the part pool. Dynamic registry IDs are resolved by name at runtime.
"""
from collections import Counter
from functools import lru_cache
import json
import os
from pathlib import Path
import stat
import struct
import zipfile
import zlib

from controller import skin_assets as skin
from tools.asset_cache import Sources

PROTOCOL = 774
HEADER = struct.Struct('<4sHH6I')
ENTRY = struct.Struct('<6HI')
LAYER_ENTRY = struct.Struct('<4HII')
PART = struct.Struct('<384H')
BANK_BYTES = 4 * PART.size
MAX_ENTRIES = 4096
MAX_LAYER_ENTRIES = 8192
FILENAME = 'variants.amv1'
AUDIT = 'variants.audit.json'
LAYER_FILE = 'variants.avl1'
LAYER_AUDIT = 'variants.layers.audit.json'
LAYER_PART_BYTES = 844
MAX_LAYER_PARTS = 49152
MAX_ORDER_WORDS = MAX_LAYER_PARTS
LAYER_IDS = {'axolotl': 7, 'bee': 11, 'cat': 21, 'chicken': 26, 'copper_golem': 28,
             'cow': 30, 'creeper': 32, 'fox': 54, 'frog': 55,
             'ghast': 57, 'happy_ghast': 58, 'horse': 66, 'iron_golem': 70,
             'llama': 78, 'mooshroom': 86, 'nautilus': 88, 'painting': 93,
             'panda': 96, 'parrot': 98, 'pig': 100, 'pufferfish': 107, 'rabbit': 108,
             'sheep': 111, 'shulker': 112, 'snow_golem': 121, 'strider': 129,
             'trader_llama': 134, 'tropical_fish': 136, 'vex': 138, 'villager': 139,
             'wither': 145, 'wolf': 148, 'zombie_nautilus': 152, 'zombie_villager': 153}
POOLED = (21,66,111,136,139,148,153)
# Additional layer names for the optional, trusted local model bridge.
EXTRA_LAYERS = ('cat#collar', 'cold_chicken', 'cold_cow', 'warm_cow', 'cold_pig',
                'creeper#armor', 'llama#decor', 'sheep#wool', 'tropical_fish_large', 'nautilus_baby',
                'zombie_nautilus_coral', 'happy_ghast_baby',
                'pufferfish_medium', 'pufferfish_big')

# Numeric entity IDs and P4 model indices, not texture indices. Several
# entities deliberately use the same solids with different UVs and skins.
ENTITIES = {
    'bee': (11, 22), 'cat': (21, 5), 'cave_spider': (22, 13),
    'chicken': (26, 3), 'copper_golem': (28, 18), 'cow': (30, 0),
    'creeper': (32, 16),
    'drowned': (38, 9), 'enderman': (41, 17), 'fox': (54, 6),
    'ghast': (57, 25), 'happy_ghast': (58, 25), 'glow_squid': (61, 24),
    'horse': (66, 4), 'husk': (67, 9), 'iron_golem': (70, 18), 'ocelot': (91, 5),
    'pig': (100, 1), 'rabbit': (108, 7), 'salmon': (110, 15), 'sheep': (111, 2),
    'spider': (124, 13), 'stray': (128, 10), 'villager': (139, 11),
    'wither_skeleton': (146, 10), 'wolf': (148, 8), 'zombie_villager': (153, 11),
}
CATS = ('all_black', 'black', 'british_shorthair', 'calico', 'jellie', 'persian',
        'ragdoll', 'red', 'siamese', 'tabby', 'white')
WOLVES = ('ashen', 'black', 'chestnut', 'pale', 'rusty', 'snowy', 'spotted', 'striped', 'woods')
CLIMATES = ('cold', 'temperate', 'warm')
# Dimensions in blocks, from the local 1.21.11 painting_variant definitions.
# A replacement PNG may change resolution, but never the entity dimensions.
PAINTINGS = {key: size for size, names in (
    ((1,1), 'alban aztec aztec2 bomb kebab meditative plant wasteland'),
    ((1,2), 'graham prairie_ride wanderer'),
    ((2,1), 'courbet creebet pool sea sunset'),
    ((2,2), 'baroque bust earth fire humble match skull_and_roses stage void water wind wither'),
    ((3,3), 'bouquet cavebird cotan dennis endboss fern owlemons sunflowers tides'),
    ((3,4), 'backyard pond'),
    ((4,2), 'changing fighters finding lowmist passage'),
    ((4,3), 'donkey_kong skeleton'),
    ((4,4), 'burning_skull orb pigscene pointer unpacked'),
) for key in names.split()}
DYNAMIC = {'cat': CATS, 'wolf': WOLVES, 'chicken': CLIMATES, 'cow': CLIMATES,
           'pig': CLIMATES, 'frog': CLIMATES, 'zombie_nautilus': ('temperate','warm'),
           'painting': tuple(sorted(PAINTINGS))}
LEVELS = ('stone', 'iron', 'gold', 'emerald', 'diamond')
HORSE_COATS = ('white', 'creamy', 'chestnut', 'brown', 'black', 'gray', 'darkbrown')
HORSE_MARKS = ('white', 'whitefield', 'whitedots', 'blackdots')
LLAMA_COATS = ('creamy', 'white', 'brown', 'gray')
RABBIT_COATS = ('brown', 'white', 'black', 'white_splotched', 'gold', 'salt', 'caerbannog')
BEE_STATES = ((0,''), (8,'_nectar'), (256,'_angry'), (264,'_angry_nectar'))
CRACKS = ('', 'low', 'medium', 'high')
OXIDATION = ('', 'exposed_', 'weathered_', 'oxidized_')
TYPES = ('desert', 'jungle', 'plains', 'savanna', 'snow', 'swamp', 'taiga')
PROFESSIONS = ('none', 'armorer', 'butcher', 'cartographer', 'cleric', 'farmer', 'fisherman',
               'fletcher', 'leatherworker', 'librarian', 'mason', 'nitwit', 'shepherd',
               'toolsmith', 'weaponsmith')
# Full and partial hat rules from the local 1.21.11 visual metadata. Server
# archives never get to supply arbitrary .mcmeta or registry documents.
FULL_HATS = {'farmer', 'fisherman', 'fletcher', 'librarian', 'shepherd'}
DYES = (0xf9fffe, 0xf9801d, 0xc74ebd, 0x3ab3da, 0xfed83d, 0x80c71f, 0xf38baa, 0x474f52,
        0x9d9d97, 0x169c9c, 0x8932b8, 0x3c44aa, 0x835432, 0x5e7c16, 0xb02e26, 0x1d1d21)

# P4 local cuboids: (u, v, width, height, depth) for torso, face, legs,
# accessory. Longitudinal bodies have the same rotations as mob_skins.py.
COW = ((18,4,12,18,10), (0,0,8,8,6), (0,16,4,12,4), None)
PIG = ((28,8,10,16,8), (0,0,8,8,8), (0,16,4,6,4), (16,16,4,3,1))
SHEEP = ((28,8,8,16,6), (0,0,6,6,8), (0,16,4,12,4), None)
CHICKEN = ((0,9,6,8,6), (0,0,4,6,3), None, (24,13,1,4,6))
# The horse's body is already longitudinal. Swapping height and depth
# samples 44 transparent texels on every coat, visible as black on P4.
HORSE = ((0,32,10,10,22), (0,13,6,5,7), (48,21,4,11,4), None)
CAT = ((20,0,4,16,6), (0,0,5,4,5), (8,13,2,6,2), (0,15,2,8,2))
FOX = ((24,15,6,11,6), (1,5,8,6,6), (4,24,2,6,2), (30,0,4,9,5))
RABBIT = ((0,0,6,5,6), (32,0,5,4,5), (8,16,2,5,3), (52,0,3,3,2))
WOLF = ((18,14,6,9,6), (0,0,6,6,4), (0,18,2,8,2), (9,18,2,8,2))
ZOMBIE = ((16,16,8,12,4), (0,0,8,8,8), (0,16,4,12,4), (40,16,4,12,4))
CREEPER = (ZOMBIE[0], ZOMBIE[1], (0,16,4,6,4), None)
SKELETON = (ZOMBIE[0], ZOMBIE[1], (0,16,2,12,2), (40,16,2,12,2))
VILLAGER = ((16,20,8,12,6), (0,0,8,10,8), (0,22,4,12,4), (44,22,4,8,4))
ROBE = (0,38,8,20,6)
HAT = (32,0,8,10,8)
SPIDER = ((0,12,10,8,12), (32,4,8,8,8), (18,0,16,2,2), None)
ENDERMAN = ((32,16,8,12,4), ZOMBIE[1], (0,16,2,14,2), (40,16,2,14,2))
IRON = ((0,40,18,12,11), (0,0,8,10,8), (37,0,6,16,5), (60,21,4,19,6))
COPPER = ((0,15,8,6,6), (0,0,8,5,10), (0,27,4,5,4), (36,16,6,10,4))
SQUID = ((0,0,12,16,12), None, (48,0,2,14,2), None)
GHAST = ((0,0,32,32,32), None, (0,0,4,28,4), None)
GHAST_BABY = ((0,0,16,16,16), None, (0,0,2,14,2), None)
BEE = ((0,0,7,7,10), (0,0,7,7,10), None, None)
EMPTY = ((0,0,0,0),) * 384


def _registry(path):
    data = path if isinstance(path, dict) else json.loads(Path(path).read_bytes())
    if not isinstance(data, dict):
        raise ValueError("bad variant registry")

    def lookup(key, names):
        section = data.get('minecraft:'+key)
        entries = section.get('entries') if isinstance(section,dict) else None
        if not isinstance(entries, dict):
            raise ValueError("missing "+key+" registry")
        result = {}
        for name in names:
            config = entries.get('minecraft:'+name)
            if config is None:
                continue
            index = config.get('protocol_id') if isinstance(config, dict) else None
            if type(index) is not int or not 0 <= index < len(names) or index in result:
                raise ValueError("invalid or duplicate "+key+" id")
            result[index] = name
        if not result:
            raise ValueError("empty "+key+" registry")
        return dict(sorted(result.items()))

    if 'minecraft:entity_type' in data:
        section = data['minecraft:entity_type']
        ids = section.get('entries') if isinstance(section,dict) else None
        if not isinstance(ids,dict):
            raise ValueError("invalid entity type registry")
        expected = {name: pair[0] for name,pair in ENTITIES.items()}
        expected.update(LAYER_IDS)
        for name, entity in expected.items():
            key = 'minecraft:'+name
            if key in ids and (not isinstance(ids[key],dict) or
                               type(ids[key].get('protocol_id')) is not int or
                               ids[key]['protocol_id'] != entity):
                raise ValueError("entity IDs differ from the P4 774 layout")
    return lookup('villager_type', TYPES), lookup('villager_profession', PROFESSIONS)


class _Images:
    """Priority is per PNG. A bad override must not hide a valid lower layer."""
    def __init__(self, archives):
        self.sources = []
        for item in archives:
            archive, custom = item if isinstance(item, tuple) else (item, False)
            self.sources.append((archive, Sources([(archive, custom)])))
        self.hits = [0]*len(self.sources)
        self.rejected = [0]*len(self.sources)
        self.rejected_names = set()
        self.overrides = set()
        self.missing = []
        self.resolved = {}
        self.raws = {}
        self.cache = {}

    def raw(self, name, size, mask=False):
        if name in self.raws:
            return self.raws[name]
        path = 'assets/minecraft/textures/entity/'+name+'.png'
        for i, (archive, source) in enumerate(self.sources):
            if path not in archive.members:
                continue
            result = source.entity([name], size)
            # Empty masks can intentionally remove a detail. A blank base
            # has no drawable surface and becomes solid black in a P4 bank.
            if not result or (not mask and max(result[2][3::4],default=0)<128):
                self.rejected[i] += 1
                self.rejected_names.add('entity/'+name)
                continue
            w, h, rgba, data = result
            original = struct.unpack_from('>II', data, 16)
            self.resolved[name] = {'source': i, 'size': original, 'scale': original[0]//w}
            self.hits[i] += 1
            if path in source.overrides:
                self.overrides.add(path)
            self.raws[name] = w,h,rgba,None
            return self.raws[name]
        self.missing.append(name)
        self.raws[name] = None
        return None

    def read(self, name, size=(64,64), mask=False):
        if name not in self.cache:
            raw = self.raw(name,size,mask)
            # Raw bytes are already cached. Hold only a few expanded Python
            # pixel tuples at once, even for a complete villager/animal bank.
            if len(self.cache) >= 4:
                self.cache.clear()
            self.cache[name] = (raw[0],raw[1],tuple(struct.iter_unpack('4B',raw[2]))) if raw else None
        return self.cache[name]


@lru_cache(maxsize=16)
def _address_image(w, h):
    # Feed texel offsets encoded as RGB565 to the actual P4 sampler. Its
    # output gives the exact same rotations, mirrored faces and sample points
    # for all four RGBA channels without quantizing before compositing.
    if not 0 < w*h <= 65536:
        raise ValueError("invalid atlas dimensions")
    return bytes(c for i in range(w*h) for c in ((i>>8)&248, (i>>3)&252, (i<<3)&248))


@lru_cache(maxsize=192)
def _indices(w, h, box, rotate):
    u, v, x, y, z = box
    if min(u,v) < 0 or min(x,y,z) <= 0 or u+2*(x+z) > w or v+y+z > h:
        raise ValueError("mob UV exceeds texture")
    return PART.unpack(skin.tiles(_address_image(w,h), box, rotate, w))


def _part(image, box, rotate=False):
    if image is None or box is None:
        return EMPTY
    w, h, pixels = image
    panel = tuple(pixels[i] for i in _indices(w,h,box,rotate))
    return panel if any(p[3] for p in panel) else EMPTY


def _layout(image, boxes, rotate=False):
    return tuple(_part(image, box, rotate and i==0) for i,box in enumerate(boxes))


def _blend(dst, src):
    a = src[3]
    if not a:
        return dst
    if a == 255 or not dst[3]:
        return src
    bottom = (255-a)*dst[3]
    top = 255*a
    both = bottom+top
    return tuple((src[i]*top+dst[i]*bottom+both//2)//both for i in range(3))+((both+127)//255,)


def _over(dst, src):
    if src is EMPTY:
        return dst
    if dst is EMPTY:
        return src
    return tuple(_blend(d,s) for d,s in zip(dst,src))


def _layers(dst, src):
    if not src:
        return dst
    return tuple(_over(d,s) for d,s in zip(dst,src))


def _tint(part, rgb):
    if part is EMPTY:
        return part
    red, green, blue = rgb>>16, (rgb>>8)&255, rgb&255
    return tuple(((r*red+127)//255, (g*green+127)//255, (b*blue+127)//255, a)
                 for r,g,b,a in part)


def _pack(parts):
    if len(parts) != 4:
        raise ValueError("expected four mob parts")
    return b''.join(bytes(PART.size) if part is EMPTY else PART.pack(*(
        ((r>>3)<<11 | (g>>2)<<5 | b>>3) if a else 0 for r,g,b,a in part
    )) for part in parts)


def _villager_layer(image, zombie, hide_hat=False):
    if image is None:
        return None
    # The P4 villager has no separate outer garment or hat solids. Project
    # their authored cuboids onto the corresponding inner faces, not onto
    # the same atlas coordinates. In particular the badge is at y=54..57.
    layout = VILLAGER if not zombie else VILLAGER[:3]+((44,22,4,12,4),)
    body, head, legs, arms = _layout(image, layout)
    body = _over(body, _part(image, ROBE))
    if not hide_hat:
        head = _over(head, _part(image, HAT))
    # The native model has no protruding nose. Preserve its two authored
    # columns below the eyes instead of sampling an unrelated head pixel.
    nose = _part(image, (24,0,2,4,2))
    if nose is not EMPTY:
        face = list(head)
        for row in range(3):
            for col in range(2):
                i = 5*64+(5+row)*8+3+col
                face[i] = _blend(face[i], nose[5*64+(row*3+1)*8+col*4+2])
        head = tuple(face)
    return body, head, legs, arms


def _hide_type_hat(zombie, biome, job):
    return job in FULL_HATS or (job=='butcher' and not zombie and biome in ('desert','snow'))


def _villagers(images, put, types, jobs):
    for name in ('villager', 'zombie_villager'):
        zombie = name == 'zombie_villager'
        def layer(path, hide_hat=False):
            return _villager_layer(images.read(name+'/'+path,mask=path!=name), zombie, hide_hat)

        base = layer(name)
        if not base:
            continue
        levels = {i: layer('profession_level/'+badge) for i,badge in enumerate(LEVELS,1)}
        roles = {job: layer('profession/'+job) for job in jobs.values() if job != 'none'}
        for biome_id, biome in types.items():
            with_hat = _layers(base, layer('type/'+biome))
            bare = _layers(base, layer('type/'+biome, True))
            for job_id, job in jobs.items():
                conflict = _hide_type_hat(zombie,biome,job)
                dressed = _layers(bare if conflict and roles.get(job) else with_hat, roles.get(job))
                plain = _pack(dressed)
                for level in range(6):
                    # Unknown level, unemployed and nitwit villagers have no badge.
                    badge = levels.get(level) if job not in ('none','nitwit') else None
                    bank = _pack(_layers(dressed,badge)) if badge else plain
                    put(name, bank, biome=biome_id, job=job_id, level=level)


def _join(front, back, length):
    """Fit two longitudinal cuboids onto the single native torso."""
    pixels = []
    for side in range(6):
        for y in range(8):
            for x in range(8):
                if side >= 4:
                    source = front if side==5 else back
                    pos = y*8+x
                else:
                    z = 7-x if side < 2 else y
                    if z < length:
                        source, z = front, (2*z+1)*4//length
                    else:
                        source, z = back, (2*(z-length)+1)*4//(8-length)
                    pos = y*8+7-z if side < 2 else z*8+x
                pixels.append(source[side*64+pos])
    return tuple(pixels)


def _collar(image, wolf):
    # Both collars are only one texel deep in the source. Regular torso
    # minification would skip the cat's entire stripe. Preserve it as one
    # row around the neck of the native torso, retaining its authored mask.
    stripe = _part(image, (21,0,8,1,7) if wolf else (20,0,4,1,6), True)
    if stripe is EMPTY:
        return EMPTY
    result = list(EMPTY)
    for side in range(4):
        for p in range(8):
            i = side*64+(8*p+7 if side<2 else p)
            result[i] = stripe[i]
    return tuple(result)


def _pets(images, put):
    for name, names in (('cat', CATS), ('wolf', WOLVES)):
        wolf = name=='wolf'
        collar = _collar(images.read(name+'/'+name+'_collar', (64,32),mask=True), wolf)
        dyed = [_tint(collar, rgb) for rgb in DYES]
        for i, coat in enumerate(names, 1):
            path = ('wolf/wolf'+('' if coat=='pale' else '_'+coat)) if wolf else 'cat/'+coat

            def model(suffix):
                image = images.read(path+suffix, (64,32))
                if not image:
                    return None
                parts = _layout(image, WOLF if wolf else CAT, True)
                if wolf:
                    # Include the separate mane on the front of the torso.
                    front = _part(image, (21,0,8,6,7), True)
                    if front is not EMPTY:
                        parts = (_join(front, parts[0], 3),)+parts[1:]
                return parts

            wild = model('')
            if wild:
                put(name, _pack(wild), i)
            if wolf:
                angry = model('_angry')
                if angry:
                    put(name, _pack(angry), i|0x200)
            tame = model('_tame') if wolf else wild
            if tame:
                for color, band in enumerate(dyed):
                    parts = (_over(tame[0], band),)+tame[1:]
                    put(name, _pack(parts), i|0x4100|(color<<10))


def _wool_tint(i):
    # 1.21.11 wool is darker than the corresponding item dye.
    return 0xe6e6e6 if not i else sum((((DYES[i]>>s)&255)*3//4)<<s for s in (16,8,0))


def _sheep(images, put):
    image = images.read('sheep/sheep', (64,32))
    if not image:
        return
    base = _layout(image, SHEEP, True)
    under = _layout(images.read('sheep/sheep_wool_undercoat', (64,32),mask=True), SHEEP, True)
    fleece = images.read('sheep/sheep_wool', (64,32),mask=True)
    wool = _layout(fleece, (SHEEP[0], (0,0,6,6,6), (0,16,4,6,4), None), True)
    # The short wool mesh covers the sides of the head and upper legs.
    # Keep the longer native nose, eyes and bare lower legs visible.
    head = wool[1][:5*64]+EMPTY[5*64:]
    legs = tuple(wool[2][side*64+(y*2+1)*8+x] if side!=2 and y<4 else (0,0,0,0)
                 for side in range(6) for y in range(8) for x in range(8))
    outer = (wool[0], head, legs, EMPTY)
    for i in range(16):
        tint = _wool_tint(i)
        shorn = _layers(base, tuple(_tint(part,tint) for part in under))
        put('sheep', _pack(shorn), 16+i)
        full = _layers(shorn, tuple(_tint(part,tint) for part in outer))
        put('sheep', _pack(full), i)


def _animals(images, put):
    _pets(images, put)
    _sheep(images, put)
    for name, layout in (('cow', COW), ('pig', PIG), ('chicken', CHICKEN)):
        for i, climate in enumerate(CLIMATES, 1):
            image = images.read(name+'/'+climate+'_'+name, (64,32 if name=='chicken' else 64))
            if image:
                parts = _layout(image, layout, True)
                if climate=='cold' and name in ('pig', 'cow'):
                    coat = (20,32,12,18,10) if name=='cow' else (28,32,10,16,8)
                    parts = (_over(parts[0], _part(image, coat, True)),)+parts[1:]
                put(name, _pack(parts), i)

    markings = [None]
    for pattern in HORSE_MARKS:
        image = images.read('horse/horse_markings_'+pattern,mask=True)
        markings.append(_layout(image, HORSE) if image else None)
    for i, coat in enumerate(HORSE_COATS):
        image = images.read('horse/horse_'+coat)
        if image:
            parts = _layout(image, HORSE)
            for j, marks in enumerate(markings):
                put('horse', _pack(_layers(parts,marks)), i|(j<<8))

    for i, coat in enumerate(RABBIT_COATS):
        image = images.read('rabbit/'+coat, (64,32))
        if image:
            put('rabbit', _pack(_layout(image,RABBIT,True)), 99 if i==6 else i)
    for i, coat in enumerate(('fox', 'snow_fox')):
        for asleep in (False, True):
            image = images.read('fox/'+coat+('_sleep' if asleep else ''), (48,32))
            if image:
                put('fox', _pack(_layout(image,FOX,True)), i|(0x100 if asleep else 0))
    for i, suffix in BEE_STATES:
        image = images.read('bee/bee'+suffix)
        if image:
            put('bee', _pack(_layout(image,BEE)), i)


def _salmon(image):
    front = _part(image, (0,0,3,5,8))
    back = _part(image, (0,13,3,5,8))
    head = _part(image, (22,0,2,4,3))
    # The authored tail is a plane. Clamp to its nontransparent span for
    # each row because a P4 fin is a solid piece, not an alpha-cut plane.
    w, _, pixels = image
    fin = []
    for y in range(8):
        row = (16+(2*y+1)*5//16)*w+26
        visible = [x for x in range(6) if pixels[row+x][3]]
        for x in range(8):
            col = (2*x+1)*6//16
            if visible:
                col = min(visible, key=lambda n: abs(n-col))
            fin.append(pixels[row+col])
    return _join(front,back,4), head, EMPTY, tuple(fin)*6


def _aliases(images, put):
    # Preserve P4 solids while separating entities that previously shared
    # a material. Layers with a different UV layout get their own sampler.
    def add(name, path, size, boxes, rotate=False, overlay=None, overlay_boxes=None, variant=0):
        image = images.read(path, size)
        if not image:
            return
        parts = _layout(image, boxes, rotate)
        if overlay:
            detail = images.read(overlay, size,mask=True)
            if detail:
                parts = _layers(parts, _layout(detail, overlay_boxes or boxes, rotate))
        put(name, _pack(parts), variant)

    small = (64,32)
    creeper = images.read('creeper/creeper', small)
    armor = images.read('creeper/creeper_armor', small,mask=True)
    if creeper and armor:
        # Bake a static additive pass. The native four-part UV path has
        # no animated texture matrix or translucent second shell.
        base, glow = _layout(creeper,CREEPER), _layout(armor,CREEPER)
        def charged(p, q):
            if not q[3]:
                return p
            return tuple(min(255,p[k]+q[k]*q[3]//510) for k in range(3))+(p[3],)
        parts = [tuple(charged(p,q) for p,q in zip(a,b)) for a,b in zip(base,glow)]
        put('creeper', _pack(parts), 1)
    add('ocelot', 'cat/ocelot', small, CAT, True)
    add('glow_squid', 'squid/glow_squid', small, SQUID)
    add('husk', 'zombie/husk', (64,64), ZOMBIE)
    add('drowned', 'zombie/drowned', (64,64), ZOMBIE, overlay='zombie/drowned_outer_layer')
    add('wither_skeleton', 'skeleton/wither_skeleton', small, SKELETON)
    add('stray', 'skeleton/stray', small, SKELETON,
        overlay='skeleton/stray_overlay', overlay_boxes=ZOMBIE)
    add('enderman', 'enderman/enderman', small, ENDERMAN, overlay='enderman/enderman_eyes')
    for name in ('spider','cave_spider'):
        add(name, 'spider/'+name, small, SPIDER, overlay='spider_eyes')
    for i, prefix in enumerate(OXIDATION):
        path = 'copper_golem/'+prefix+'copper_golem'
        add('copper_golem', path, (64,64), COPPER, overlay=path+'_eyes', variant=i)
    for i, severity in enumerate(CRACKS):
        cracks = 'iron_golem/iron_golem_crackiness_'+severity if severity else None
        add('iron_golem', 'iron_golem/iron_golem', (128,128), IRON, overlay=cracks, variant=i)
    add('ghast', 'ghast/ghast', (128,64), GHAST)
    add('ghast', 'ghast/ghast_shooting', (128,64), GHAST, variant=1)
    add('happy_ghast', 'ghast/happy_ghast', (128,128), GHAST)
    add('happy_ghast', 'ghast/happy_ghast_baby', (64,64), GHAST_BABY, variant=1)
    salmon = images.read('fish/salmon', (32,32))
    if salmon:
        put('salmon', _pack(_salmon(salmon)))


def _encode(states):
    if len(states)>MAX_ENTRIES:
        raise ValueError("too many mob variants")
    records = bytearray()
    pixels = []
    counts, unique = Counter(), Counter()
    last, banks = None, {}
    for key, data in sorted(states.items()):
        entity = key[0]
        if entity != last:
            # Never reuse a bank from another entity, even for identical
            # placeholder pixels. A material belongs to a specific UV model.
            banks.clear()
            last = entity
        if data not in banks:
            banks[data] = len(pixels)
            pixels.append(data)
            unique[entity] += 1
        counts[entity] += 1
        records.extend(ENTRY.pack(*key, banks[data]))
    header = HEADER.pack(b'AMV1', PROTOCOL, ENTRY.size, len(states), sum(unique.values()),
                         BANK_BYTES, 0, 0, 0)
    crc = zlib.crc32(records, zlib.crc32(header[:-4]))
    for bank in pixels:
        crc = zlib.crc32(bank, crc)
    # The states already own these banks. Pass references to the private
    # writer instead of allocating a second atlas for a single write.
    return (header[:-4], struct.pack('<I',crc), records, *pixels), counts, unique, crc


def _publish(out, files):
    out = Path(out)
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    root = os.open(out, os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW)
    created = []
    try:
        st = os.fstat(root)
        if st.st_uid!=os.geteuid() or stat.S_IMODE(st.st_mode)&0o077:
            raise ValueError("private output directory required")
        for name, data in files:
            fd = os.open(name, os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW, 0o600, dir_fd=root)
            created.append(name)
            with os.fdopen(fd, 'wb') as f:
                if isinstance(data, tuple):
                    f.writelines(data)
                else:
                    f.write(data)
    except BaseException:
        for name in created:
            os.unlink(name, dir_fd=root)
        raise
    finally:
        os.close(root)


def _villager_audit(types, jobs, get):
    """Record collapses caused by missing/replaced details without rejecting
    a pack that deliberately uses the same material for multiple roles.
    """
    result = {}
    for name in ('villager','zombie_villager'):
        distinct, badges, fixed = {}, [], []
        for biome_id, biome in types.items():
            states = {job:[get(name,biome_id,index,level) for level in range(6)]
                      for index,job in jobs.items()}
            distinct[biome] = [len({row[k] for row in states.values() if row[k] is not None})
                               for k in range(6)]
            for job, row in states.items():
                count = len({v for v in row if v is not None})
                if job in ('none','nitwit'):
                    if count>1:
                        fixed.append([biome,job])
                elif count<6:
                    badges.append([biome,job,count])
        result[name] = {'distinct_professions_by_level': distinct,
                        'expected_professions': len(jobs),
                        'incomplete_badge_sets': badges, 'unexpected_badges': fixed}
    return result


def _custom_keys(paths):
    root = 'assets/minecraft/textures/'
    return sorted(p[len(root):-4] for p in paths if p.startswith(root) and p.endswith('.png'))


def build(archives, registry, out, *, compact=False):
    """Create only new private files. Archives are ordered highest priority first."""
    types, jobs = _registry(registry)
    images = _Images(archives)
    states = {}

    def put(name, data, variant=0, *, biome=0, job=0, level=0):
        key = (*ENTITIES[name], biome, job, level, variant)
        if key in states or len(data)!=BANK_BYTES:
            raise ValueError("duplicate or malformed mob variant")
        states[key] = data

    _villagers(images, put, types, jobs)
    _animals(images, put)
    _aliases(images, put)
    images.cache.clear()
    images.raws.clear()
    sections, counts, unique, checksum = _encode(states)

    def front(name, biome, job, level):
        bank = states.get((*ENTITIES[name],biome,job,level,0))
        if bank is not None:
            return bank[640:768]+bank[1408:1536]  # +Z torso and head, two RGB565 8x8 tiles

    summary = {
        'format': 'AMV1', 'protocol': PROTOCOL, 'entries': len(states),
        'banks': sum(unique.values()), 'bytes': sum(map(len, sections)) if states else 0,
        'entities': len(counts), 'textures': sum(images.hits), 'missing': len(images.missing),
        'rejected': sum(images.rejected),
    }
    files = [(FILENAME,sections)] if states else []
    if compact:
        summary['server_textures'] = len(images.overrides)
        _publish(out, files)
        return summary
    audit = {
        **summary, 'file': FILENAME if states else None,
        'crc32': f'{checksum:08x}' if states else None,
        'by_entity': {name: {'id': i, 'species': animal, 'entries': counts[i], 'banks': unique[i]}
                      for name,(i,animal) in ENTITIES.items()},
        'sources': [{'used': used, 'rejected': rejected}
                    for used,rejected in zip(images.hits,images.rejected)],
        'textures_used': images.resolved,
        'pack_textures': _custom_keys(images.overrides),
        'rejected_textures': sorted(images.rejected_names),
        'missing_textures': sorted(images.missing),
        'villager_type': types, 'villager_profession': jobs,
        'villager_level': dict(enumerate(LEVELS,1)),
        'villager_front_materials': _villager_audit(types,jobs,front),
        'dynamic_names': {name: dict(enumerate(values,1)) for name,values in DYNAMIC.items()},
        'dynamic_id_source': 'Resolve synchronized resource names at runtime. Zero uses the existing skin.',
    }
    files.append((AUDIT,(json.dumps(audit, indent=2, sort_keys=True)+'\n').encode('ascii')))
    _publish(out, files)
    return summary


def _mesh_uv(boxes, name, w, h, alpha):
    """Resolve the bridge's oriented geometry once to nonzero texel offsets."""
    from tools import model_layers as models

    addresses = _address_image(w,h+1)[3:3+w*h*3]
    index = bytearray(w*h*4)
    for i in range(3):
        index[i::4] = addresses[i::3]
    index[3::4] = alpha
    parts = models.parts_from(boxes,(w,h,bytes(index),None))
    baked = models.pack_parts(parts, name)
    prefix = models.PART.size-PART.size
    return [(baked[pos:pos+prefix], PART.unpack_from(baked,pos+prefix))
            for pos in range(0,len(baked),models.PART.size)]


def _fish_banks(boxes, base, mask):
    """Bake one shape/pattern's 16x16 dye pairs without rerunning geometry."""
    w, h, raw, _ = base
    if (w,h) != (32,32) or mask[:2] != (w,h):
        raise ValueError("invalid tropical fish atlas")
    marked = mask[2]
    # Store addressed texels (plus one, since ALY1 reserves zero) with
    # the coverage of the union. This uses the bridge's actual UVs, including
    # fin planes, and reuses their geometry for the whole palette.
    alpha = bytes(_blend((0,0,0,a),(0,0,0,b))[3] for a,b in zip(raw[3::4],marked[3::4]))
    shape = _mesh_uv(boxes,'tropical_fish',w,h,alpha)
    used = sorted({i for _,face in shape for i in face if i})
    if not used:
        return
    def sample(data):
        return tuple(tuple(data[(i-1)*4:i*4]) for i in used)
    body = sample(raw)
    pattern = sample(marked)
    colors = [_tint(body,rgb) for rgb in DYES]
    overlays = [_tint(pattern,rgb) for rgb in DYES]
    lut = [0]*(1+w*h)
    for j, top in enumerate(overlays):
        for i, bottom in enumerate(colors):
            for k, b, t in zip(used,bottom,top):
                r,g,blue,_ = _blend(b,t)
                lut[k] = max(1,(r>>3)<<11 | (g>>2)<<5 | blue>>3)
            yield (i<<4)|(j<<8), b''.join(
                header+PART.pack(*(lut[n] for n in face)) for header,face in shape)


def _villager_meshes(name, boxes, read, types, jobs):
    """Keep the separate robe, hat, brim, nose and limbs of the Java model."""
    zombie = name=='zombie_villager'
    # Include transparent regions while determining the shape. Hats and
    # clothing may have no pixels until the type or profession is applied.
    shape = _mesh_uv(boxes,name,64,64,b'\xff'*4096)
    if not shape:
        return

    def layer(path):
        image = read(name+'/'+path,(64,64),mask=path!=name)
        if not image:
            return None
        pixels = (EMPTY[0],)+tuple(struct.iter_unpack('4B',image[2]))
        panels = []
        for _,uv in shape:
            panel = tuple(pixels[i] for i in uv)
            panels.append(panel if any(p[3] for p in panel) else EMPTY)
        return tuple(panels)

    def hide_hat(layer):
        # Only the outer hat and its horizontal brim, never the inner
        # face, eyes or nose. The zombie no-hat mesh omits the whole head.
        def hat(i):
            y,x = divmod(i-1,64)
            return (x>=32 and 0<=y<18) or (x>=30 and y>=47)
        return tuple(tuple(EMPTY[0] if hat(i) else p for p,i in zip(part,uv))
                     if part is not EMPTY else EMPTY
                     for part,(_,uv) in zip(layer,shape))

    def bake(i, panel):
        if panel is EMPTY:
            return b''
        pixels = [max(1,(r>>3)<<11 | (g>>2)<<5 | b>>3) if a>=128 else 0
                  for r,g,b,a in panel]
        return shape[i][0]+PART.pack(*pixels) if any(pixels) else b''

    base = layer(name)
    if not base:
        return
    roles = {job: layer('profession/'+job) for job in jobs.values() if job!='none'}
    levels = {i: layer('profession_level/'+badge) for i,badge in enumerate(LEVELS,1)}
    for biome_id, biome in types.items():
        clothes = layer('type/'+biome)
        if not clothes:
            continue
        with_hat, bare = _layers(base,clothes), _layers(base,hide_hat(clothes))
        for job_id, job in jobs.items():
            role = roles.get(job)
            if job!='none' and not role:
                continue
            dressed = _layers(bare if _hide_type_hat(zombie,biome,job) else with_hat,role)
            plain = [bake(i,panel) for i,panel in enumerate(dressed)]
            for level in range(6):
                parts = plain
                if level and job not in ('none','nitwit'):
                    badge = levels[level]
                    if not badge:
                        continue
                    parts = plain.copy()
                    for i,stamp in enumerate(badge):
                        if stamp is not EMPTY:
                            parts[i] = bake(i,_over(dressed[i],stamp))
                yield (biome_id*15+job_id)*6+level, b''.join(parts)


def _mesh_assets():
    """Skins with matching 1.21.11 Java geometry."""
    for i, color in enumerate(('lucy','wild','gold','cyan','blue')):
        yield 'axolotl', i, 'axolotl', 'axolotl/axolotl_'+color, (64,64)
    for i, suffix in BEE_STATES:
        yield 'bee', i, 'bee', 'bee/bee'+suffix, (64,64)
    for name in ('chicken','cow','pig'):
        for i, climate in enumerate(CLIMATES,1):
            textured = climate+'_'+name
            key = textured if climate=='cold' or (name=='cow' and climate=='warm') else name
            yield name, i, key, name+'/'+textured, (64,32 if name=='chicken' else 64)
    for i, prefix in enumerate(OXIDATION):
        yield 'copper_golem', i, 'copper_golem', 'copper_golem/'+prefix+'copper_golem', (64,64)
    for i in range(2):
        yield 'creeper', i, 'creeper', 'creeper/creeper', (64,32)
    for i, coat in enumerate(('fox','snow_fox')):
        for asleep in (False,True):
            path = 'fox/'+coat+('_sleep' if asleep else '')
            yield 'fox', i|(0x100 if asleep else 0), 'fox', path, (48,32)
    for i, climate in enumerate(CLIMATES,1):
        yield 'frog', i, 'frog', 'frog/'+climate+'_frog', (48,48)
    yield 'ghast', 0, 'ghast', 'ghast/ghast', (128,64)
    yield 'ghast', 1, 'ghast', 'ghast/ghast_shooting', (128,64)
    yield 'happy_ghast', 0, 'happy_ghast', 'ghast/happy_ghast', (128,128)
    yield 'happy_ghast', 1, 'happy_ghast_baby', 'ghast/happy_ghast_baby', (64,64)
    for i in range(len(CRACKS)):
        yield 'iron_golem', i, 'iron_golem', 'iron_golem/iron_golem', (128,128)
    for name in ('llama','trader_llama'):
        for i, coat in enumerate(LLAMA_COATS):
            yield name, i, name, 'llama/'+coat, (128,64)
    yield 'mooshroom', 1, 'mooshroom', 'cow/brown_mooshroom', (64,64)
    yield 'nautilus', 1, 'nautilus_baby', 'nautilus/nautilus_baby', (64,64)
    for i, gene in enumerate(('', 'lazy_', 'worried_', 'playful_', 'brown_', 'weak_', 'aggressive_')):
        yield 'panda', i, 'panda', 'panda/'+gene+'panda', (64,64)
    for i, color in enumerate(('red_blue','blue','green','yellow_blue','grey')):
        yield 'parrot', i, 'parrot', 'parrot/parrot_'+color, (32,32)
    for i, size in enumerate(('medium','big'),1):
        yield 'pufferfish', i, 'pufferfish_'+size, 'fish/pufferfish', (32,32)
    for i, coat in enumerate(RABBIT_COATS):
        yield 'rabbit', 99 if i==6 else i, 'rabbit', 'rabbit/'+coat, (64,32)
    colors = ('white','orange','magenta','light_blue','yellow','lime','pink','gray',
              'light_gray','cyan','purple','blue','brown','green','red','black')
    for i, color in enumerate(colors,1):
        yield 'shulker', i, 'shulker', 'shulker/shulker_'+color, (64,64)
    yield 'snow_golem', 1, 'snow_golem', 'snow_golem', (64,64)
    yield 'strider', 1, 'strider', 'strider/strider_cold', (64,128)
    yield 'vex', 1, 'vex', 'illager/vex_charging', (32,32)
    yield 'wither', 1, 'wither', 'wither/wither_invulnerable', (64,64)
    for i, suffix in enumerate(('', '_coral'),1):
        key = 'zombie_nautilus'+suffix
        yield 'zombie_nautilus', i, key, 'nautilus/'+key, (128,128)


def _dyed(image, rgb):
    w,h,raw,_ = image
    pixels = bytearray(raw)
    for i, shift in enumerate((16,8,0)):
        value = (rgb>>shift)&255
        pixels[i::4] = bytes((x*value+127)//255 for x in raw[i::4])
    return w,h,bytes(pixels),None


def _pet_meshes(name, roots, read, add):
    from tools import model_layers as models

    wolf = name=='wolf'
    boxes = roots[name]
    size = (64,32)
    collar = read(name+'/'+name+'_collar',size,mask=True)
    collars = []
    if collar:
        if not wolf:
            # One atlas row at the very top of a 16-high body falls between
            # 8x8 sample centers. Extend it by one row within the collar UV.
            pixels = bytearray(collar[2])
            for i in range(20,36):
                at = (6*64+i)*4
                if pixels[at+3] and not pixels[at+259]:
                    pixels[at+256:at+260] = pixels[at:at+4]
            collar = (*size,bytes(pixels),None)
        for rgb in DYES:
            dyed = _dyed(collar,rgb)
            collars.append(dyed if wolf else models.parts_from(roots['cat#collar'],dyed))
    for i, coat in enumerate(WOLVES if wolf else CATS,1):
        path = ('wolf/wolf'+('' if coat=='pale' else '_'+coat)) if wolf else 'cat/'+coat
        wild = read(path,size)
        if wild:
            parts = models.parts_from(boxes,wild)
            add(name,i,models.pack_parts(parts,name))
        if wolf:
            angry = read(path+'_angry',size)
            if angry:
                add(name,i|0x200,models.pack_parts(models.parts_from(boxes,angry),name))
            tame = read(path+'_tame',size)
        else:
            tame = wild
        if not tame:
            continue
        for color, band in enumerate(collars):
            # The wolf's collar is painted on its mane. The cat has a
            # separate, inflated collar layer using the same resting pose.
            dressed = models.parts_from(boxes,models.composite(tame,band)) if wolf else parts+band
            add(name,i|0x4100|(color<<10),models.pack_parts(dressed,name))


def _sheep_meshes(roots, read, add):
    from tools import model_layers as models

    size = (64,32)
    base = read('sheep/sheep',size)
    wool = read('sheep/sheep_wool',size,mask=True)
    under = read('sheep/sheep_wool_undercoat',size,mask=True)
    if not base:
        return
    for i in range(16):
        rgb = _wool_tint(i)
        dyed = models.composite(base,_dyed(under,rgb)) if under else base
        parts = models.parts_from(roots['sheep'],dyed)
        add('sheep',16+i,models.pack_parts(parts,'sheep'))
        if wool:
            outer = models.parts_from(roots['sheep#wool'],_dyed(wool,rgb))
            add('sheep',i,models.pack_parts(parts+outer,'sheep'))


def _horses(boxes, read):
    """Sample the horse's own neck, muzzle, mane and tail UVs, without a saddle."""
    from tools import model_layers as models

    marks = [read('horse/horse_markings_'+m,(64,64),mask=True) for m in HORSE_MARKS]
    for coat, color in enumerate(HORSE_COATS):
        base = read('horse/horse_'+color,(64,64))
        if not base:
            continue
        for index, overlay in enumerate([None]+marks):
            if index and not overlay:
                continue
            image = base
            if overlay:
                # A marking is pigment, never geometry. Preserve the coat's
                # coverage, including the gaps between mane and ears.
                w,h,raw,_ = models.composite(base,overlay)
                tinted = bytearray(raw)
                tinted[3::4] = base[2][3::4]
                image = w,h,bytes(tinted),None
            parts = models.parts_from(boxes,image)
            yield coat|(index<<8), models.pack_parts(parts,'horse')


def _paintings(assets, used, missing, rejected):
    """One 8x8 tile per block, centered on the hanging entity's origin."""
    from tools import model_layers as models

    def read(name, width, height):
        key = 'painting/'+name
        path = 'assets/minecraft/textures/'+key+'.png'
        for archive, custom in getattr(assets,'archives',()):
            if path not in archive.members:
                continue
            try:
                data = archive.read(path)
                w, h, pixels = skin.png(data)
                # Unlike item sprites, a tall painting is not an animation.
                if w%width or h%height or w//width!=h//height or max(pixels[3::4])<128:
                    raise ValueError("invalid painting texture")
            except (ValueError, zipfile.BadZipFile, zlib.error):
                rejected.add(key)
                continue
            used.add(key)
            if custom:
                assets.overrides.add(path)
            return w,h,pixels,data
        missing.add(key)
        return None

    back = read('back',1,1)
    if not back:
        return
    rear = models.full_tile(back)
    clear = [0]*64
    for index, name in enumerate(DYNAMIC['painting'],1):
        width, height = PAINTINGS[name]
        image = read(name,width,height)
        if not image:
            continue
        parts = bytearray()
        for row in range(height):
            for col in range(width):
                u, v = col/width, row/height
                front = models.sample(image,(u,v),((col+1)/width,v),(u,(row+1)/height))
                # Keep only the four outer edges. The +Z face uses ascending
                # local X, like the single-tile fallback in model_layers.
                pixels = (rear if col==0 else clear)+(rear if col+1==width else clear)
                pixels += (rear if row+1==height else clear)+(rear if row==0 else clear)
                pixels += rear+front
                parts.extend(models.PART.pack(2*col+1-width,height-1-2*row,0,1,1,.0625,
                                              1,0,0,0,1,0,0,0,1,0,0,0,0,*pixels))
        yield index, bytes(parts)


def _layer_records(entries):
    """Pool identical cuboids within a species. Order indexes are 1-based
    offsets in each record and zero-based local part numbers in the pool.
    A zero offset denotes a conventional contiguous array of parts.
    """
    records, order, body = bytearray(), bytearray(), bytearray()
    counts = Counter()
    last, indices, start = None, {}, 0
    for (entity, variant), data in sorted(entries.items()):
        first = len(body)//LAYER_PART_BYTES
        if entity!=last:
            indices.clear()
            last, start = entity, first
        count = len(data)//LAYER_PART_BYTES
        offset = 0
        if entity in POOLED:
            first = start
            offset = 1+len(order)//2
            if offset-1+count>MAX_ORDER_WORDS:
                raise ValueError("too many variant part references")
            for pos in range(0,len(data),LAYER_PART_BYTES):
                part = data[pos:pos+LAYER_PART_BYTES]
                if part not in indices:
                    if len(indices)>=MAX_LAYER_PARTS:
                        raise ValueError("too many unique variant parts")
                    indices[part] = len(indices)
                    body.extend(part)
                order.extend(struct.pack('<H',indices[part]))
        else:
            body.extend(data)
        if len(body)>MAX_LAYER_PARTS*LAYER_PART_BYTES:
            raise ValueError("variant part pool limit")
        records.extend(LAYER_ENTRY.pack(entity,variant,count,0,first,offset))
        counts[entity] += 1
    words = len(order)//2
    records.extend(order)
    records.extend(bytes(-len(records)%16))
    return records, body, words, counts


def build_layers(raw, assets, out, registry=None):
    """Optional call from compile_layers, reusing its in-memory ALB1 bridge output."""
    from tools import model_layers as models

    if models.PART.size != LAYER_PART_BYTES or len(raw) > 8<<20:
        raise ValueError("incompatible layer data")
    roots = {}
    for key, boxes in models.unpack(raw):
        if key in roots:
            raise ValueError("duplicate mesh key")
        roots[key] = boxes
    entries = {}
    images = _Images(assets.archives) if hasattr(assets,'archives') else None
    missing_meshes, missing_textures, skipped, used, rejected = set(), set(), set(), set(), set()
    parts_count = 0

    def add(name, variant, model):
        nonlocal parts_count
        if not model:
            skipped.add(name)
            return
        key = LAYER_IDS[name], variant
        n, tail = divmod(len(model), models.PART.size)
        if key in entries or tail or not 0 < n <= 96:
            raise ValueError("invalid variant model")
        parts_count += n
        if parts_count > MAX_LAYER_PARTS or len(entries)>=MAX_LAYER_ENTRIES:
            raise ValueError("variant mesh limit")
        entries[key] = model

    def read(path, size, mask=False):
        image = images.raw(path,size,mask) if images else assets.entity([path])
        if not image:
            missing_textures.add('entity/'+path)
        else:
            used.add('entity/'+path)
        return image

    for name, variant, key, path, size in _mesh_assets():
        if key not in roots:
            missing_meshes.add(key)
            continue
        image = read(path,size)
        if not image:
            continue
        if name=='copper_golem':
            eyes = read(path+'_eyes',size,mask=True)
            if eyes:
                image = models.composite(image,eyes)
        if name=='iron_golem' and variant:
            cracks = read(path+'_crackiness_'+CRACKS[variant],size,mask=True)
            if not cracks:
                continue
            image = models.composite(image,cracks)
        parts = models.parts_from(roots[key],image)
        if name=='creeper' and variant and parts:
            if 'creeper#armor' not in roots:
                missing_meshes.add('creeper#armor')
                continue
            armor = read('creeper/creeper_armor',size,mask=True)
            if not armor:
                continue
            # Preserve the charged outline with ordered coverage. The
            # RGB565 rasterizer cannot scroll or additively blend the pass.
            shell = bytearray(armor[2])
            shell[3::4] = bytes(a//2 for a in shell[3::4])
            parts.extend(models.parts_from(roots['creeper#armor'],(*size,shell,None),cutoff=None))
        if name=='trader_llama' and parts:
            if 'llama#decor' not in roots:
                missing_meshes.add('llama#decor')
                continue
            blanket = read('equipment/llama_body/trader_llama',size,mask=True)
            if not blanket:
                continue
            parts.extend(models.parts_from(roots['llama#decor'],blanket))
        if name=='mooshroom' and parts:
            mushroom = models.image_for(assets,'block/brown_mushroom')
            if mushroom:
                used.add('block/brown_mushroom')
                tile = models.full_tile(mushroom)
                parts.extend(models.panels(tile,(-.16,.25,-.31),.75))
                parts.extend(models.panels(tile,(.16,.25,.12),.75))
                parts.extend(models.panels(tile,(0.,.35,.70),.75,(0.,-.25,.5)))
            else:
                missing_textures.add('block/brown_mushroom')
        add(name,variant,models.pack_parts(parts,name))

    for variant, model in _paintings(assets,used,missing_textures,rejected):
        add('painting',variant,model)

    if 'horse' in roots:
        for variant, model in _horses(roots['horse'],read):
            add('horse',variant,model)
    else:
        missing_meshes.add('horse')

    for name, keys in (('cat',('cat','cat#collar')), ('wolf',('wolf',)), ('sheep',('sheep','sheep#wool'))):
        absent = set(keys)-roots.keys()
        if absent:
            missing_meshes.update(absent)
        elif name=='sheep':
            _sheep_meshes(roots,read,add)
        else:
            _pet_meshes(name,roots,read,add)

    if registry is not None:
        types, jobs = _registry(registry)
        for name in ('villager','zombie_villager'):
            if name not in roots:
                missing_meshes.add(name)
                continue
            for variant, model in _villager_meshes(name,roots[name],read,types,jobs):
                add(name,variant,model)

    for shape, key in enumerate(('tropical_fish_small','tropical_fish_large')):
        if key not in roots:
            missing_meshes.add(key)
            continue
        path = 'fish/tropical_'+('b' if shape else 'a')
        base = read(path,(32,32))
        if not base:
            continue
        for pattern in range(6):
            mask = read(path+'_pattern_'+str(pattern+1),(32,32),mask=True)
            if not mask:
                continue
            before = len(entries)
            for dyes, model in _fish_banks(roots[key],base,mask):
                add('tropical_fish', shape|(pattern<<1)|dyes, model)
            if before==len(entries):
                skipped.add(key)

    if images:
        assets.overrides.update(images.overrides)
        rejected.update(images.rejected_names)
    custom = set(_custom_keys(getattr(assets,'overrides',())))
    if images:
        # The base model compiler can have selected a different source
        # for a malformed replacement. Report only this compiler's choices.
        custom = {key for key in custom if not key.startswith('entity/')}
        custom.update(_custom_keys(images.overrides))
    records, body, words, counts = _layer_records(entries)
    stored = len(body)//LAYER_PART_BYTES
    summary = {'format': 'AVL1', 'protocol': PROTOCOL, 'entities': len(counts),
               'entries': len(entries), 'parts': parts_count, 'bytes': 0,
               'stored_parts': stored, 'order_words': words,
               'textures': len(used), 'missing': len(missing_textures), 'rejected': len(rejected)}
    files = []
    if entries:
        header = HEADER.pack(b'AVL1',PROTOCOL,LAYER_ENTRY.size,len(entries),stored,
                             LAYER_PART_BYTES,int(bool(words)),words,0)
        crc = zlib.crc32(body, zlib.crc32(records,zlib.crc32(header[:-4])))
        blob = header[:-4]+struct.pack('<I',crc)+records+body
        summary['bytes'] = len(blob)
        files.append((LAYER_FILE,blob))
    audit = {**summary, 'file': LAYER_FILE if entries else None,
             'crc32': f'{crc:08x}' if entries else None,
             'rejected_textures': sorted(rejected),
             'villager_registry': registry is not None,
             'painting_dimensions': PAINTINGS,
             'textures_used': sorted(used),
             'pack_textures': sorted(custom & used),
             'by_entity': {name: counts[i] for name,i in LAYER_IDS.items()},
             'missing_meshes': sorted(missing_meshes), 'missing_textures': sorted(missing_textures),
             'no_visible_geometry': sorted(skipped)}
    if registry is not None:
        def mesh(name, biome, job, level):
            return entries.get((LAYER_IDS[name],(biome*15+job)*6+level))
        audit['villager_mesh_materials'] = _villager_audit(types,jobs,mesh)
    files.append((LAYER_AUDIT,(json.dumps(audit,indent=2,sort_keys=True)+'\n').encode('ascii')))
    _publish(out, files)
    return summary
