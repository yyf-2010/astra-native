"""Self-contained synthetic tests. Run with python3 -B tests/test_model_lod.py -v.

The consumer test uses only local Python code and an in-memory pack.
The subprocess measures the preview independently from fixture construction.
"""

import gc
import json
from pathlib import Path
import struct
import subprocess
import sys
import time
import tracemalloc
import unittest
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
from tools.model_lod import preview_model

SIDES = ("north", "south", "east", "west", "up", "down")
LIMIT = 3 << 20


def _json(obj):
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def _units(data):
    return data.count(b",") + data.count(b"[") + data.count(b"{")


def _box(low=(0, 0, 0), high=(1, 1, 1), texture="#tile", **fields):
    return {"from": list(low), "to": list(high),
            "faces": {"south": {"texture": texture}}, **fields}


def _voxel(i):
    x, y, z = i % 16, i // 16 % 16, i // 256
    return _box((x, y, z), (x+1, y+1, z+1),
                name="Synthetic block cube %04d" % i,
                rotation={"angle": 0, "axis": "y", "origin": [8, 8, 8]},
                shade=True, light_emission=0,
                faces={side: dict(uv=[0, 0, 16, 16], texture="#tile",
                                 rotation=90, tintindex=0) for side in SIDES})


def _fields():
    return {"parent": "demo:block/base", "ambientocclusion": False, "gui_light": "front",
            "textures": {"tile": "#base", "particle": "#tile"},
            "texture_size": [16, 16],
            "display": {"gui": {"rotation": [30, 135, 0], "scale": [.7, .7, .7],
                                "translation": [0, 1, 0]},
                        "ground": {"scale": [.5, .5, .5]}}}


def _grid(count=3428):
    # Never build a Python list of thousands of decoded voxel objects.
    data = bytearray(b'{"elements":[')
    for i in range(count):
        if i:
            data.extend(b",\n")
        data.extend(json.dumps(_voxel(i)).encode("ascii"))
    data.extend(b'],')
    data.extend(_json(_fields())[1:])
    return bytes(data)


def _preview(data):
    result = preview_model(data)
    assert type(result) is bytes and b"\0" not in result
    assert len(result) <= 256 << 10 and _units(result) <= 16384
    obj = json.loads(result.decode("utf-8"))
    assert 0 < len(obj["elements"]) <= 256
    return result, obj


def _memory_probe():
    import resource
    limited = False
    try:
        soft, hard = resource.getrlimit(resource.RLIMIT_DATA)
        ceiling = 72 << 20
        if soft == resource.RLIM_INFINITY or soft > ceiling:
            resource.setrlimit(resource.RLIMIT_DATA, (ceiling, hard))
        limited = 0 < resource.getrlimit(resource.RLIMIT_DATA)[0] <= ceiling
    except (OSError, ValueError):
        if sys.platform.startswith("linux"):
            raise
    data = _grid()
    gc.collect()
    tracemalloc.start()
    out = preview_model(data)
    _, peak = tracemalloc.get_traced_memory()
    tracemalloc.stop()
    start = time.perf_counter()
    for _ in range(3):
        if preview_model(data) != out:
            raise AssertionError("unstable result")
    elapsed = (time.perf_counter() - start) / 3
    if sys.platform.startswith("linux"):
        # A fork+exec launched late in a large unittest run can retain the
        # parent's pre-exec RSS in ru_maxrss. VmHWM covers the new address
        # space, including interpreter startup, fixture and all conversions.
        status = Path("/proc/self/status").read_text(encoding="ascii")
        peak_kib, unit = next(row.split()[1:] for row in status.splitlines()
                              if row.startswith("VmHWM:"))
        assert unit == "kB" and int(peak_kib) > 0
        rss = int(peak_kib) * 1024
    else:
        rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    print(json.dumps(dict(input_bytes=len(data), output_bytes=len(out), units=_units(out),
                          count=len(json.loads(out)["elements"]), peak_extra=peak,
                          peak_rss=rss, seconds=round(elapsed, 4), limited=limited)))


class ModelTests(unittest.TestCase):
    def test_byte_exact_and_parent_only(self):
        small = b" \r\n" + _json(dict(_fields(), elements=[_box()])) + b"\t "
        self.assertIs(preview_model(small), small)
        parent = _json({"parent": "demo:item/flat", "textures": {"layer0": "demo:item/a"}})
        self.assertIs(preview_model(parent), parent)
        # Exact byte cap, exact GUI cap. The standalone API also handles
        # 257+ cubes even if an archive gated solely by json_budget won't call it.
        data = _json({"elements": [_box()] * 256})
        data += b" " * ((256 << 10) - len(data))
        self.assertIs(preview_model(data), data)
        for over in [data + b" ", _json({"elements": [_box()] * 257})]:
            result, obj = _preview(over)
            self.assertLessEqual(len(obj["elements"]), 128)
            self.assertLessEqual(len(result), 80 << 10)

    def test_bytes_limit_and_whitespace(self):
        base = _json({"elements": [_box()], "textures": {"tile": "demo:block/a"}})
        exact = base + b" " * (LIMIT - len(base))
        self.assertEqual(_preview(exact)[1], json.loads(base))
        with self.assertRaises(ValueError):
            preview_model(exact + b" ")

    def test_exact_structural_budget(self):
        # Raw counters include punctuation inside strings. Keep the additional
        # punctuation below the per-element budget and distribute it evenly.
        boxes = [_box(name="") for _ in range(180)]
        missing = 16384 - _units(_json({"elements": boxes}))
        for i, box in enumerate(boxes):
            box["name"] = (",[{," * 40)[:missing // len(boxes) + (i < missing % len(boxes))]
        data = _json({"elements": boxes})
        self.assertEqual(_units(data), 16384)
        self.assertIs(preview_model(data), data)
        boxes[0]["name"] += ","
        data = _json({"elements": boxes})
        self.assertLess(len(data), 256 << 10)
        self.assertEqual(_units(data), 16385)
        self.assertLess(_units(_preview(data)[0]), 16384)

    def test_utf8_escapes_planes_and_inheritance(self):
        name = '立方体 "\\", ] } { [ , "elements": [ 🐚'
        plane = _box((1, 2, 4), (3, 4, 4), name=name,
                     rotation=dict(origin=[4, 5, 6], angle=-22.5, axis="z", rescale=True),
                     faces={"south": dict(texture="#继承", rotation=180, uv=[3, 2, 1, 0],
                                          cullface="west", tintindex=-1, double_sided=True)})
        fields = dict(_fields(), overrides=[dict(model="demo:item/new",
                                                 predicate={"custom_model_data": 1})])
        for ascii_only in [True, False]:
            raw = json.dumps(dict(fields, elements=[plane]), ensure_ascii=ascii_only)
            data = raw.replace('"elements"', '"ele\\u006dents"').encode() + b" " * (260 << 10)
            result, obj = _preview(data)
            self.assertEqual(obj, dict(fields, elements=[plane]))
            self.assertIs(preview_model(result), result)

    def test_complete_voxel_grid(self):
        data = _grid()
        self.assertTrue(2.1 * (1 << 20) < len(data) < 2.4 * (1 << 20))
        result, obj = _preview(data)
        self.assertLessEqual(len(result), 80 << 10)
        elements = obj.pop("elements")
        self.assertEqual(obj, _fields())
        self.assertEqual(len(elements), 128)
        ids = [int(el["name"].split()[-1]) for el in elements]
        self.assertEqual(ids, sorted(set(ids)))
        self.assertTrue(all(el == _voxel(i) for el, i in zip(elements, ids)))
        positions = [el["from"] for el in elements]
        self.assertEqual(len({(x//8, y//8, z//7) for x, y, z in positions}), 8)
        self.assertGreaterEqual(len({(x//4, y//4) for x, y, z in positions}), 15)
        shell = sum(x in (0, 15) or y in (0, 15) or z in (0, 13) for x, y, z in positions)
        self.assertGreaterEqual(shell, 110)
        self.assertEqual(preview_model(data), result)

    def test_late_silhouette_volume_and_rare_material(self):
        boxes = [_box((i%9, i%7, 1), (i%9+1, i%7+1, 2), name=str(i)) for i in range(600)]
        # A big core, a rare texture, and outer markers ordered last.
        additions = [_box((-4, -4, -4), (12, 12, 12), name="core"),
                     _box(texture="#detail", name="button"),
                     _box((0, 0, 0), (1, 1, 1), name="swung",
                          rotation={"origin": [100, 0, 0], "axis": "y", "angle": 180})]
        # No larger +X marker should obscure the rotated tip.
        for k in (0, 1, 2, 4, 5):
            p = [1, 1, 1]
            p[k % 3] = -20 if k < 3 else 210
            additions.append(_box(p, [v+1 for v in p], name="marker%d" % k))
        boxes.extend(additions)
        doc = dict(elements=boxes, groups=[dict(name="editor", children=list(range(len(boxes))))],
                   textures={"detail": "#part", "part": "demo:block/red", "tile": "demo:block/a"})
        _, obj = _preview(_json(doc))
        self.assertEqual(obj["textures"], doc["textures"])
        self.assertNotIn("groups", obj)
        self.assertEqual(obj["elements"][-len(additions):], additions)
        self.assertTrue(all(el in boxes for el in obj["elements"]))

    def test_sheet_and_rod(self):
        for sheet in (True, False):
            parts = bytearray(b'{"elements":[')
            for i in range(3200):
                x, y = (i % 80, i // 80) if sheet else (i / 100, 0)
                if i:
                    parts.extend(b",")
                parts.extend(_json(_box((x, y, 0), (x + .1, y + .1, 0))))
            parts.extend(b"]}")
            _, obj = _preview(bytes(parts))
            cells = set()
            for el in obj["elements"]:
                x, y, z = el["from"]
                cells.add((x // 5, y // 5) if sheet else int(x * 4))
            self.assertGreaterEqual(len(cells), 100)

    def test_output_both_costs(self):
        for name in ("a" * 1200, "{" * 210):
            data = _json(dict(elements=[_box(name=name)] * 400))
            result, obj = _preview(data)
            self.assertLessEqual(len(result), 80 << 10)
            self.assertLess(len(obj["elements"]), 128)
            self.assertGreater(len(obj["elements"]), 40)
            self.assertEqual(obj["elements"], [_box(name=name)] * len(obj["elements"]))

    @unittest.skipUnless(sys.platform in ("linux", "darwin"), "requires resource.getrusage")
    def test_peak_in_subprocess(self):
        proc = subprocess.run([sys.executable, "-I", "-B", str(Path(__file__).resolve()),
                               "--measure"], check=True, capture_output=True, timeout=90)
        report = json.loads(proc.stdout)
        print("synthetic memory", report, flush=True)
        self.assertLess(report["peak_extra"], 3 << 20)
        self.assertLess(report["peak_rss"], 72 << 20)
        self.assertEqual(report["count"], 128)
        if sys.platform.startswith("linux"):
            self.assertTrue(report["limited"])


class RejectTests(unittest.TestCase):
    def reject(self, data):
        with self.assertRaises(ValueError) as ctx:
            preview_model(data)
        self.assertEqual(str(ctx.exception), "invalid or over-budget model")
        self.assertIsNone(ctx.exception.__context__)

    def test_envelope_and_syntax(self):
        one = _json(_box())
        doc = b'{"elements":[' + one + b']}'
        for data in (
                None, "", memoryview(doc), b"", b" ", b"null", b"[]", b"{}",
                b'{"elements":[]}', b'{"elements":null}', b'{"elements":[[]]}',
                b'{"model":{"type":"minecraft:model","model":"demo:block/a"}}',
                b'{"model":{},' + doc[1:], b'{"textures":{"a":"demo:block/a"}}',
                b'{"parent":"demo:item/a"}' + b" " * (256 << 10),
                doc + b"{}", doc + b"\0", doc + b"\xff", doc.decode().encode("utf-16"),
                doc[:-1], doc[:-1] + b",}", doc[:-2] + b",]}", doc[:-2] + b" 0]}",
                doc[:-1] + b', "ele\\u006dents":[' + one + b"]}",
                doc.replace(b'"from"', b'"from":0,"fr\\u006fm"'),
                doc.replace(b'"south"', b'"south":{},"south"'),
                doc.replace(b'"#tile"', b'"\\u0000"'),
                b'{"\\ud800":1,' + doc[1:], b'{"credit":"\\udfff",' + doc[1:],
                b'{"credit":"\xff",' + doc[1:], b'{"credit":"\\q",' + doc[1:],
                b'{"credit":"bad\n",' + doc[1:], b'{"extra":truee,' + doc[1:],
                b'{"extra":01,' + doc[1:], b'{"extra":1e999,' + doc[1:],
                b'{"extra":NaN,' + doc[1:], b'{"extra":-Infinity,' + doc[1:],
                b'{"extra":' + b"9"*65 + b"," + doc[1:]):
            self.reject(data)

    def test_unselected_tail_is_validated(self):
        head = b'{"elements":[' + (_json(_box()) + b",") * 3600
        for tail in [b"null", b"{}", b'{"faces":[]}', _json(_box(texture="#")),
                     _json(_box(shade=0)), _json(_box()).replace(b"0", b"1e900", 1),
                     _json(_box(name="\\")).replace(b'"name"', b'"name":0,"name"')]:
            self.reject(head + tail + b"]}")

    def test_invalid_shapes_faces_and_metadata(self):
        for obj in [
                {"parent": "../bad"}, {"parent": 12}, {"textures": []},
                {"textures": {"a": "#b", "b": "#a"}}, {"textures": {"a": 1}},
                {"textures": {"": "demo:block/a"}}, {"textures": {"#foo": "bad"}},
                {"textures": {"a": "demo:../bad"}}, {"textures": {"a": "a"*241}},
                {"gui_light": []}, {"ambientocclusion": 1}, {"display": None},
                {"display": {"gui": []}}, {"display": {"gui": {"scale": [0, 1]}}},
                {"display": {"gui": {"rotation": [0, 0, False]}}},
                {"overrides": {}}, {"overrides": [{"model": "bad"}]}]:
            self.reject(_json(dict(obj, elements=[_box()])))
        for prop in [
                {"from": [0, "0", 0]}, {"to": [0, 0]}, {"to": [0, 0, 0]},
                {"to": [4096, 0, 0]}, {"from": [0, True, 0]}, {"faces": {}},
                {"faces": {"bad": {"texture": "#a"}}}, {"faces": {"south": []}},
                {"rotation": {}}, {"rotation": dict(axis="w", angle=0)},
                {"rotation": dict(axis="x", angle=90, rescale=True)},
                {"rotation": dict(axis="y", angle=1, origin=True)},
                {"shade": 1}, {"light_emission": 16}]:
            self.reject(_json({"elements": [dict(_box(), **prop)]}))
        for face in [
                {}, {"texture": None}, {"texture": ""}, {"texture": "demo:../bad"},
                {"texture": "#x", "uv": [0, 0, 0]}, {"texture": "#x", "rotation": 45},
                {"texture": "#x", "rotation": False}, {"texture": "#x", "cullface": "foo"},
                {"texture": "#x", "tintindex": True}, {"texture": "#x", "double_sided": 1}]:
            self.reject(_json({"elements": [_box(faces={"south": face})]}))

    def test_depth_and_amplification_budgets(self):
        doc = _json({"elements": [_box()]})
        self.reject(b'{"x":' + b"["*20000 + b"]"*20000 + b"," + doc[1:])
        self.reject(doc.replace(b'"from"', b'"x":' + b"["*14 + b"]"*14 + b',"from"'))
        self.reject(doc.replace(b'"from"', b'"x":[' + b"{},"*300 + b'0],"from"'))
        self.reject(b'{"x":[' + b"{},"*9000 + b"0]," + doc[1:])
        self.reject(_json({"elements": [_box(name="a" * (16 << 10))]}))
        self.reject(_json({"elements": [_box()], "x": "a" * (128 << 10)}))
        self.reject(_json({"elements": [_box()], "textures": {str(i): "a" for i in range(513)}}))
        self.reject(_json({"elements": [_box(texture="demo:a%d" % i) for i in range(513)]}))
        self.reject(b'{"elements":[' + (_json(_box()) + b",") * 16384 + _json(_box()) + b"]}")


def _png():
    def chunk(name, data):
        return (struct.pack(">I", len(data)) + name + data +
                struct.pack(">I", zlib.crc32(name + data)))
    row = b"\0" + bytes((200, 70, 20, 255)) * 16
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", 16, 16, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(row * 16)) + chunk(b"IEND", b""))


class ConsumerTests(unittest.TestCase):
    def test_in_memory_item_and_block(self):
        try:
            from tools import item_visuals, item_cache, block_cache
        finally:
            sys.path.pop(0)
        data, model = _preview(_grid())
        image = (16, 16, bytes((200, 70, 20, 255)) * 256)
        pixels = item_visuals.geometry(model["elements"], model["display"]["gui"],
                                       model["gui_light"], lambda face: (image, item_visuals.WHITE),
                                       set())
        self.assertTrue(pixels and any(pixels[3::4]))

        class Pack:
            members = {
                "assets/demo/models/block/preview.json": data,
                "assets/demo/models/block/base.json": _json({"textures": {"base": "demo:block/a"}}),
                "assets/demo/textures/block/a.png": _png(),
            }

            def read(self, path):
                return self.members[path]

        archives = [(Pack(), True)]
        items = item_cache.Sources(archives, compact=True)
        blocks = block_cache.Visuals(archives, compact=True)
        try:
            ref = "demo:block/preview"
            picture = items.draw(ref, (), False, ())
            self.assertEqual(picture.method, "elements")
            self.assertFalse(picture.transparent or picture.reasons or picture.missing)
            self.assertEqual(picture.rgba, pixels)
            mesh = block_cache.Mesh()
            textures, elements = blocks.model(ref, mesh.trace)
            block_cache._bake(mesh, blocks, elements, textures, 0, 0, False, 0xffffff)
            self.assertFalse(mesh.trace.errors or mesh.trace.warnings)
            self.assertEqual(len(mesh.quads), 6 * len(model["elements"]))
            self.assertEqual(mesh.trace.textures, {"demo:block/a"})
        finally:
            blocks.close()
            items.close()


if __name__ == "__main__":
    if sys.argv[1:] == ["--measure"]:
        _memory_probe()
    else:
        unittest.main()
