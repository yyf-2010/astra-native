"""Small synthetic atlases exercise the adapter without a game or a resource pack."""
from functools import lru_cache
import itertools
import json
import math
import unittest

from tools.block_special import special, supplement


@lru_cache(maxsize=16)
def atlas(w=64, h=64, scale=1):
    # The red/green channels encode the source UV, including in HD overrides.
    data = bytearray()
    for y in range(h*scale):
        for x in range(w*scale):
            data.extend((x//scale, y//scale, 103, 255))
    return w*scale, h*scale, bytes(data)


def flat(color):
    return 64, 64, bytes(color)*4096


def load(path):
    if "/signs/" in path or "/skeleton/" in path or "/creeper/" in path:
        return atlas(64, 32)
    if path.endswith("/enchanting_table_book"):
        return atlas(64, 32)
    if "/bell/" in path:
        return atlas(32, 32)
    if "/conduit/" in path:
        return atlas(32, 16)
    if "/decorated_pot/" in path:
        return atlas(16, 16) if path.endswith("_side") else atlas(32, 32)
    if "/enderdragon/" in path:
        return atlas(256, 256)
    return atlas()


def face(result, element, side):
    model, images = result
    tex = model["elements"][element]["faces"][side]["texture"]
    return images[model["textures"][tex[1:]]][2]


def uv(result, element, side, x=0, y=0):
    i = (x+y*16)*4
    return tuple(face(result, element, side)[i:i+2])


class SpecialTests(unittest.TestCase):
    def test_ordinary_hidden_and_unrelated_names_do_not_load_images(self):
        calls = []
        for name in ("stone_pressure_plate", "oak_pressure_plate", "lantern", "soul_lantern",
                     "nether_portal", "end_portal_frame", "water", "bubble_column", "lava",
                     "moving_piston", "light", "air", "cave_air", "void_air", "structure_void",
                     "barrier", "cobblestone_wall", "pitcher_crop", "flower_pot", "piston_head",
                     "barrel", "anything_chest", "unknown_sign", "blue_head", "../red_bed"):
            self.assertIsNone(special(name, {}, calls.append), name)
        self.assertEqual(calls, [])

    def test_catalog_and_output_contract(self):
        woods = "oak spruce birch jungle acacia dark_oak mangrove cherry pale_oak bamboo crimson warped"
        dyes = ("white light_gray gray black brown red orange yellow lime green cyan "
                "light_blue blue purple magenta pink")
        names = set(("chest trapped_chest ender_chest conduit shulker_box decorated_pot "
                     "end_portal end_gateway").split())
        for wax in ("", "waxed_"):
            for age in ("", "exposed_", "weathered_", "oxidized_"):
                names.update(wax+age+"copper_"+part for part in ("chest", "golem_statue"))
        for wood in woods.split():
            names.update(wood+"_"+kind for kind in ("sign", "wall_sign", "hanging_sign", "wall_hanging_sign"))
        for dye in dyes.split():
            names.update(dye+"_"+kind for kind in ("bed", "banner", "wall_banner", "shulker_box"))
        for mob in ("player", "zombie", "creeper", "dragon", "piglin", "skeleton", "wither_skeleton"):
            part = "_skull" if "skeleton" in mob else "_head"
            names.update((mob+part, mob+"_wall"+part))
        self.assertEqual(len(names), 150)
        for name in sorted(names):
            with self.subTest(name=name):
                model, images = special(name, {}, load)
                self.assertTrue(model["elements"])
                self.assertEqual(json.loads(json.dumps(model)), model)
                self.assertEqual(set(model["textures"].values()), set(images))
                for el in model["elements"]:
                    self.assertTrue(all(-16 <= a < b <= 32 for a, b in zip(el["from"], el["to"])))
                    self.assertTrue(el["faces"])
                    for f in el["faces"].values():
                        self.assertEqual(f["uv"], [0, 0, 16, 16])
                        self.assertTrue(f["texture"].startswith("#astra:"))
                        self.assertIn(f["texture"][1:], model["textures"])
                for resource, (w, h, rgba) in images.items():
                    self.assertTrue(resource.startswith("astra:"))
                    self.assertEqual((w, h, len(rgba)), (16, 16, 1024))
                    self.assertIsInstance(rgba, bytes)
                    self.assertTrue(any(rgba[3::4]))

    def test_chest_front_lid_and_both_double_seams(self):
        result = special("chest", {}, load)
        self.assertEqual(uv(result, 0, "north"), (55, 41))
        self.assertEqual(uv(result, 1, "up"), (41, 0))
        self.assertEqual(uv(result, 2, "north"), (5, 4))
        for half, start, stop, latch, seam in (("left", 1, 16, 15, "east"),
                                               ("right", 0, 15, 0, "west")):
            calls = []
            model, _ = special("trapped_chest", {"type": half},
                               lambda path: calls.append(path) or atlas())
            self.assertEqual(calls, ["minecraft:entity/chest/trapped_" + half])
            base, lid, lock = model["elements"]
            self.assertEqual((base["from"][0], lid["to"][0]), (start, stop))
            self.assertEqual((lock["from"][0], lock["to"][0]), (latch, latch+1))
            for part in (base, lid, lock):
                self.assertNotIn(seam, part["faces"])

    def test_cardinal_chest_and_copper_variants(self):
        for direction, pos in (("north", [7, 7, 0]), ("east", [15, 7, 7]),
                               ("south", [7, 7, 15]), ("west", [0, 7, 7])):
            model, _ = special("ender_chest", {"facing": direction}, load)
            self.assertEqual(model["elements"][2]["from"], pos)
        calls = []
        props = {"type": "right", "facing": "west"}
        wax = special("waxed_weathered_copper_chest", props, lambda path: calls.append(path) or atlas())
        self.assertEqual(calls, ["minecraft:entity/chest/copper_weathered_right"])
        self.assertEqual(wax, special("weathered_copper_chest", props, load))

    def test_bed_sections_meet_without_inner_walls(self):
        for part, row, legs_z, seam in (("head", 6, 0, "south"), ("foot", 28, 13, "north")):
            bed = special("red_bed", {"part": part, "facing": "north"}, load)
            body, left, right = bed[0]["elements"]
            self.assertEqual(uv(bed, 0, "up"), (6, row))
            self.assertEqual((body["from"][1], body["to"][1]), (3, 9))
            self.assertNotIn(seam, body["faces"])
            self.assertEqual((left["from"][2], right["from"][2]), (legs_z, legs_z))
        east = special("red_bed", {"part": "head", "facing": "east"}, load)
        self.assertEqual(uv(east, 0, "up"), (6, 21))
        self.assertEqual(east[0]["elements"][1]["to"][0], 16)

    def test_sign_post_chains_and_all_16_yaws(self):
        boards = set()
        for rotation in range(16):
            model, _ = special("pale_oak_sign", {"rotation": str(rotation)}, load)
            board, post = model["elements"]
            self.assertEqual(board["from"][1], post["to"][1])
            self.assertIn(board.get("rotation", {}).get("angle", 0), (-45, -22.5, 0, 22.5, 45))
            boards.add(json.dumps(board, sort_keys=True))
        self.assertEqual(len(boards), 16)
        wall = special("bamboo_wall_sign", {"facing": "east"}, load)[0]["elements"]
        self.assertEqual((len(wall), wall[0]["from"][0]), (1, 0))
        attached = special("oak_hanging_sign", {"attached": "true"}, load)[0]["elements"]
        free = special("oak_hanging_sign", {"attached": "false"}, load)[0]["elements"]
        beam = special("oak_wall_hanging_sign", {}, load)[0]["elements"]
        self.assertEqual((len(attached), len(free), len(beam)), (2, 3, 4))
        self.assertEqual((beam[1]["from"], beam[1]["to"]), ([0, 14, 6], [16, 16, 10]))

    def test_dye_changes_cloth_but_never_support(self):
        white = lambda path: flat((255, 255, 255, 255))
        red = special("red_banner", {}, white)
        blue = special("blue_banner", {}, white)
        self.assertEqual(face(red, 0, "north"), face(blue, 0, "north"))
        self.assertEqual(face(red, 1, "north"), face(blue, 1, "north"))
        self.assertEqual(face(red, 2, "north")[:4], bytes((176, 46, 38, 255)))
        self.assertNotEqual(face(red, 2, "south"), face(blue, 2, "south"))
        wall = special("red_wall_banner", {}, white)[0]["elements"]
        self.assertEqual(len(wall), 2)
        self.assertLess(wall[-1]["from"][1], 0)

    def test_shulker_interlocking_edges_and_six_facings(self):
        # The eye pixels in the mob-only bottom strip must never reach a box.
        src = bytearray(64*64*4)
        for y in range(64):
            for x in range(64):
                if y < 16:
                    c = (1, 2, 3, 255)
                elif 16 <= y < 28:
                    c = (203, 0, 0, 255 if y < 24 or x % 16 < 4 else 0)
                elif 28 <= y < 44:
                    c = (9, 8, 7, 255)
                elif y < 52:
                    c = (0, 214, 0, 255)
                else:
                    c = (255, 255, 255, 255)
                i = (y*64+x)*4
                src[i:i+4] = bytes(c)
        for facing, opposite in (("up", "down"), ("east", "west"), ("north", "south"),
                                 ("down", "up"), ("west", "east"), ("south", "north")):
            box = special("purple_shulker_box", {"facing": facing}, lambda path: (64, 64, src))
            self.assertEqual(face(box, 0, facing)[:4], bytes((1, 2, 3, 255)))
            self.assertEqual(face(box, 0, opposite)[:4], bytes((9, 8, 7, 255)))
            for w, h, rgba in box[1].values():
                self.assertEqual(min(rgba[3::4]), 255)
        box = special("shulker_box", {"facing": "up"}, lambda path: (64, 64, src))
        self.assertEqual(uv(box, 0, "north", 1, 9), (203, 0))
        self.assertEqual(uv(box, 0, "north", 8, 9), (0, 214))
        self.assertEqual(uv(box, 0, "north", 1, 15), (0, 214))

    def test_skull_front_wall_mount_and_default_player_overlay(self):
        for name in ("skeleton_skull", "wither_skeleton_skull", "zombie_head", "creeper_head"):
            self.assertEqual(uv(special(name, {}, load), 0, "south"), (8, 8))
            self.assertEqual(uv(special(name, {"rotation": "4"}, load), 0, "west"), (8, 8))
        wall = special("creeper_wall_head", {"facing": "west"}, load)
        self.assertEqual(wall[0]["elements"][0]["from"], [8, 4, 4])
        self.assertEqual(uv(wall, 0, "west"), (8, 8))
        skin = bytearray(bytes((20, 0, 0, 255))*4096)
        for row in range(8, 16):
            start = 4*(row*64+40)
            skin[start:start+32] = bytes((220, 0, 0, 128))*8
        player = special("player_head", {}, lambda path: (64, 64, skin))
        self.assertEqual(face(player, 0, "south")[:4], bytes((120, 0, 0, 255)))
        self.assertGreater(len(special("piglin_wall_head", {}, load)[0]["elements"]), 3)
        self.assertGreater(len(special("dragon_head", {}, load)[0]["elements"]), 3)

    def test_copper_statue_poses_are_distinct_and_wax_neutral(self):
        poses = set()
        for pose in ("standing", "sitting", "running", "star"):
            p = {"copper_golem_pose": pose, "facing": "east"}
            calls = []
            model, _ = special("oxidized_copper_golem_statue", p, lambda r: calls.append(r) or atlas())
            self.assertEqual(calls, ["minecraft:entity/copper_golem/oxidized_copper_golem"])
            self.assertEqual(model, special("waxed_oxidized_copper_golem_statue", p, load)[0])
            if pose == "sitting":
                pieces = model["elements"]
                for foot in (pieces[6], pieces[8]):
                    self.assertEqual(foot["to"][1], pieces[0]["from"][1])
            poses.add(json.dumps(model["elements"], sort_keys=True))
        self.assertEqual(len(poses), 4)

    def test_decorated_pot_conduit_and_end_surfaces(self):
        pot = special("decorated_pot", {}, load)
        self.assertEqual(uv(pot, 0, "north"), (1, 0))
        self.assertEqual(uv(pot, 0, "north", 15, 15), (14, 15))
        self.assertEqual(uv(pot, 1, "north"), (0, 11))
        self.assertEqual(uv(pot, 2, "up"), (15, 7))
        shell = special("conduit", {}, load)[0]["elements"][0]
        self.assertEqual((shell["from"], shell["to"]), ([5, 5, 5], [11, 11, 11]))
        portal = special("end_portal", {}, load)
        gateway = special("end_gateway", {}, load)
        self.assertEqual(set(portal[0]["elements"][0]["faces"]), {"up", "down"})
        self.assertEqual(portal[0]["elements"][0]["to"][1], 12)
        cube = gateway[0]["elements"][0]
        self.assertEqual(len(cube["faces"]), 6)
        self.assertFalse(cube["shade"])
        for side, data in cube["faces"].items():
            self.assertEqual(side, data["cullface"])
        self.assertGreater(len(set(face(portal, 0, "up")[1::4])), 1)

    def test_hd_and_separate_pack_content(self):
        first = special("chest", {}, load)
        high = special("chest", {}, lambda path: atlas(scale=2))
        self.assertEqual(first, high)
        other = special("chest", {}, lambda path: flat((45, 34, 99, 255)))
        self.assertTrue(set(first[1]).isdisjoint(other[1]))
        high[0]["elements"][0]["faces"].clear()
        high[1].clear()
        self.assertEqual(first, special("chest", {}, load))

    def test_stacked_pack_sheet_and_legacy_wide_skin(self):
        first = atlas()[2]
        second = flat((245, 5, 175, 255))[2]
        self.assertEqual(special("chest", {}, lambda path: (64, 128, first+second)),
                         special("chest", {}, load))
        self.assertEqual(special("player_head", {}, lambda path: atlas(64, 32)),
                         special("player_head", {}, load))

    def test_downsampling_ignores_rgb_under_transparency(self):
        # A 24-wide board scaled to 16. The first output column covers one
        # transparent red texel and half of an opaque green one.
        pixels = bytearray(bytes((240, 0, 0, 0)) * (64*32))
        for y in range(2, 14):
            i = 4*(64*y+3)
            pixels[i:i+4] = bytes((0, 200, 0, 255))
        sign = special("spruce_wall_sign", {}, lambda path: (64, 32, pixels))
        self.assertEqual(face(sign, 0, "north")[:4], bytes((0, 200, 0, 85)))

    def test_partial_pack_uses_ordinary_material_only_for_missing_region(self):
        def sides(path):
            if path == "minecraft:entity/decorated_pot/decorated_pot_side":
                return atlas(16, 16)
            return None
        pot = special("decorated_pot", {}, sides)
        self.assertEqual(uv(pot, 0, "north"), (1, 0))
        self.assertEqual(set(pot[0]["textures"].values()) - set(pot[1]),
                         {"minecraft:block/terracotta"})

    def test_missing_truncated_transparent_or_decoder_error(self):
        def broken(path):
            raise OSError("bad image")
        for loader in (broken, lambda path: None, lambda path: (1, 2, bytes(2)),
                       lambda path: (0, 0, b""), lambda path: flat((0, 255, 255, 0))):
            model, images = special("chest", {}, loader)
            self.assertFalse(images)
            self.assertEqual(set(model["textures"].values()),
                             {"minecraft:block/oak_planks", "minecraft:block/iron_block"})
        self.assertIsNone(special("chest", {"type": "../../unknown"}, load))
        self.assertIsNone(special("oak_sign", {"rotation": "bad"}, load))
        self.assertIsNone(special("oak_sign", {"rotation": "16"}, load))
        self.assertIsNone(special("creeper_wall_head", {"facing": "ground"}, load))


def corners(element):
    """Evaluate local block-model rotations independently of the compiler."""
    for point in itertools.product(*zip(element["from"], element["to"])):
        r = element.get("rotation")
        if r:
            axis = "xyz".index(r["axis"])
            a, b = (axis+1) % 3, (axis+2) % 3
            oa, ob = r["origin"][a], r["origin"][b]
            x, y = point[a]-oa, point[b]-ob
            angle = math.radians(r["angle"])
            c, s = math.cos(angle), math.sin(angle)
            point = list(point)
            point[a], point[b] = oa+c*x-s*y, ob+s*x+c*y
        yield tuple(point)


class SupplementTests(unittest.TestCase):
    def test_additions_are_separate_and_never_infer_contents(self):
        calls = []
        for flag in ("false", None, True, "1"):
            self.assertIsNone(supplement("lectern", {"has_book": flag}, calls.append))
        for name in ("spawner", "trial_spawner", "vault", "chest", "bookshelf",
                     "chiseled_bookshelf", "nether_portal", "oak_sign"):
            self.assertIsNone(supplement(name, {"has_book": "true"}, calls.append))
        for name in ("enchanting_table", "lectern", "bell"):
            self.assertIsNone(special(name, {"has_book": "true"}, calls.append))
        self.assertEqual(calls, [])

    def test_floating_book_covers_page_edges_and_double_sided_leaf(self):
        calls = []
        result = supplement("enchanting_table", {}, lambda path: calls.append(path) or load(path))
        self.assertEqual(calls, ["minecraft:entity/enchanting_table_book"])
        model, images = result
        self.assertEqual(set(model["textures"].values()), set(images))
        pieces = model["elements"]
        self.assertEqual(len(pieces), 6)
        points = [p for el in pieces for p in corners(el)]
        self.assertTrue(all(0 < x < 16 and 12 < y < 21 and 0 < z < 16 for x, y, z in points))
        self.assertEqual(uv(result, 1, "up"), (11, 9))
        self.assertEqual(uv(result, 3, "up"), (27, 9))
        self.assertEqual(uv(result, 2, "up"), (5, 18))
        self.assertEqual(uv(result, 4, "up"), (17, 18))
        self.assertEqual(set(pieces[-1]["faces"]), {"up", "down"})
        self.assertEqual(uv(result, -1, "up"), (28, 17))
        self.assertEqual(uv(result, -1, "down"), (29, 10))
        # The loose page and the left stack share an edge in ABQ coordinates.
        def vertices(el):
            return {tuple(round(v*16) for v in pt) for pt in corners(el)}
        self.assertEqual(len(vertices(pieces[-1]) & vertices(pieces[2])), 2)

    def test_lectern_has_book_only_and_fits_all_four_slopes(self):
        theta = math.radians(22.5)
        c, s = math.cos(theta), math.sin(theta)
        for direction, (dx, dz) in {"north": (0, -1), "west": (-1, 0),
                                    "south": (0, 1), "east": (1, 0)}.items():
            props = {"facing": direction, "has_book": "true", "powered": "false"}
            model, images = supplement("lectern", props, load)
            self.assertEqual((model, images), supplement("lectern", dict(props, powered="true"), load))
            self.assertEqual(len(model["elements"]), 5)
            distances = []
            for part in model["elements"]:
                self.assertTrue({"up", "down"} <= part["faces"].keys())
                for x, y, z in corners(part):
                    # Project back onto the unrotated JAR desk, y=16 with z in 3..16.
                    along = (x-8)*dx + (z-8)*dz
                    across = (x-8)*dz - (z-8)*dx
                    distances.append((y-8)*c + along*s - 8)
                    self.assertLess(abs(across), 7.98)
                    self.assertTrue(3 < 8+(y-8)*s-along*c < 16)
            self.assertAlmostEqual(min(distances), .125)
            self.assertLess(max(distances), 1.5)
            self.assertIsNone(supplement("lectern", dict(props, has_book="false"), load))

    def test_bell_hangs_below_existing_bar_in_all_attachments(self):
        for mount in ("ceiling", "floor", "single_wall", "double_wall"):
            for facing in ("east", "west", "north", "south"):
                calls = []
                props = {"attachment": mount, "facing": facing}
                model, images = supplement("bell", props, lambda path: calls.append(path) or load(path))
                self.assertEqual(calls, ["minecraft:entity/bell/bell_body"])
                self.assertEqual(set(model["textures"].values()), set(images))
                body, rim = model["elements"]
                self.assertEqual((body["from"], body["to"]), ([5, 6, 5], [11, 13, 11]))
                self.assertEqual((rim["from"], rim["to"]), ([4, 4, 4], [12, 6, 12]))

    def test_supplement_pack_scaling_and_ordinary_references(self):
        self.assertEqual(supplement("enchanting_table", {}, lambda _: atlas(64, 32, 2)),
                         supplement("enchanting_table", {}, load))
        for name, fallback in (("lectern", {"brown_terracotta", "sandstone_top"}),
                               ("bell", {"gold_block"})):
            model, images = supplement(name, {"has_book": "true"}, lambda _: None)
            self.assertFalse(images)
            self.assertEqual(set(model["textures"].values()),
                             {"minecraft:block/"+v for v in fallback})


if __name__ == "__main__":
    unittest.main()
