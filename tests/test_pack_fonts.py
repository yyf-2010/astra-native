"""In-memory font stacks. No player data, archives or network required."""
import base64
import io
import json
import os
import stat
import struct
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import weakref
import zipfile
import zlib

from controller import hud_glyphs as fonts
from controller.skin_assets import png


DEFAULT="assets/minecraft/font/default.json"
NAMED="assets/demo/font/hud.json"
IMAGE="assets/demo/textures/font/marker.png"
A,B,C,D,E="\ue011","\ue012","\ue013","\ue014","\U000f0001"


def pack(files,stream=None,method=zipfile.ZIP_DEFLATED):
    stream=stream if stream is not None else io.BytesIO()
    with zipfile.ZipFile(stream,"w",compression=method) as archive:
        for name,content in files.items():
            if isinstance(content,list):
                content=json.dumps({"providers":content}).encode()
            archive.writestr(name,content)
    return stream


def sheet(width=8,height=8,red=1):
    data=bytearray()
    for y in range(height):
        data.append(0)
        for x in range(width):
            n=x+y*width
            data.extend((red,n&255,(n>>8)&255,255))
    header=struct.pack(">IIBBBBB",width,height,8,6,0,0,0)
    return (b"\x89PNG\r\n\x1a\n"+fonts.chunk(b"IHDR",header)+
            fonts.chunk(b"IDAT",zlib.compress(data))+fonts.chunk(b"IEND",b""))


def bitmap(chars,**kwargs):
    return {"type":"minecraft:bitmap","file":"demo:font/marker.png","ascent":7,
            "chars":[chars],**kwargs}


def space(**advances):
    return {"type":"space","advances":advances}


def ref(name):
    return {"type":"minecraft:reference","id":name}


def metric(result,char,face="minecraft:default"):
    return result["fonts"][face][str(ord(char))]


def red(result,char,face="minecraft:default"):
    raw=base64.b64decode(result["images"][metric(result,char,face)[3]],validate=True)
    return png(raw)[2][0]


class FontStackTests(unittest.TestCase):
    def test_overrides_both_directions_and_preserves_stream_ownership(self):
        old=pack({DEFAULT:[bitmap(A)],IMAGE:sheet(red=9)})
        new=pack({IMAGE:sheet(red=19)},method=zipfile.ZIP_STORED)
        add=pack({DEFAULT:[bitmap(B),space(**{C:-4})]})
        old.seek(3)
        new.seek(2)
        add.seek(1)
        result=fonts.compile_layers([old,new,add])
        self.assertEqual((old.tell(),new.tell(),add.tell()),(3,2,1))
        self.assertEqual((red(result,A),red(result,B)),(19,19))
        self.assertEqual(metric(result,C),[-4])
        self.assertEqual(len(result["images"]),1)
        reverse=fonts.compile_layers([add,new,old])
        self.assertEqual((red(reverse,A),red(reverse,B)),(9,9))
        self.assertEqual(fonts.compile_layers([]),{"fonts":{},"images":[]})
        self.assertTrue(fonts.compile_pack(old)==fonts.compile_layers([old]))
        self.assertTrue(fonts.compile_pack(old)==fonts.compile_layers([old,old]))
        pointer=weakref.ref(old)
        del old
        self.assertIsNone(pointer())

    def test_provider_order_refs_cycles_and_space(self):
        low=pack({DEFAULT:[bitmap(A),space(**{B:2,C:3})],
                  NAMED:[space(**{B:4,D:7}),ref("minecraft:default")]})
        middle=pack({DEFAULT:[ref("demo:hud"),space(**{D:-10})],IMAGE:sheet()})
        top=pack({DEFAULT:[space(**{A:-4.125}),space(**{A:42}),ref("missing")],
                  NAMED:[space(**{B:-8.125,E:1.234})]})
        result=fonts.compile_layers([low,middle,top])
        self.assertEqual([metric(result,c) for c in (A,B,C,D,E)],
                         [[-4.12],[-8.12],[3],[7],[1.23]])
        self.assertFalse(result["images"])
        self.assertEqual(metric(result,D,"demo:hud"),[7])
        self.assertEqual(metric(result,E,"demo:hud"),[1.23])

    def test_default_private_points_bitmap_spacers_and_small_named_face(self):
        base=pack({DEFAULT:[bitmap(A+E), bitmap(B+C,height=-9,ascent=-5000),
                            bitmap(D,height=8,ascent=-5000),bitmap("x")],
                   IMAGE:sheet(16,8),
                   NAMED:[bitmap("z"*129)]})
        high=pack({NAMED:[bitmap("x")],DEFAULT:[space(**{" ":9,"r":False,"s":2000})]})
        result=fonts.compile_layers([base,high])
        table=result["fonts"]["minecraft:default"]
        self.assertEqual(set(table),{str(ord(c)) for c in (A,B,C,D,E)})
        self.assertEqual(metric(result,A)[:3],[9,8,7])
        self.assertEqual(metric(result,E)[:3],[9,8,7])
        self.assertEqual(metric(result,B),[-8])
        self.assertEqual(metric(result,C),[-8])
        self.assertEqual(metric(result,D),[17])
        self.assertEqual(metric(result,"x","demo:hud")[:3],[17,8,7])
        self.assertNotIn(str(ord("z")),result["fonts"]["demo:hud"])

    def test_foreign_files_and_broken_high_layers_do_not_mask_good_assets(self):
        low=pack({DEFAULT:[bitmap(A+B)],IMAGE:sheet(16,8,red=17)})
        high=pack({DEFAULT:[bitmap(A,file="demo:../outside.png"),
                            bitmap(B,file="demo:/absolute.png"),
                            dict(bitmap(C),chars=[A,B+C]),{"type":"bitmap","chars":None},
                            ref("../escape"),{"type":"ttf","file":"forbidden"},
                            {"type":"unihex","hex_file":"forbidden"}],
                   IMAGE:b"invalid", "assets/demo/font/../bad.json":[bitmap(E)],
                   "assets/demo/lang/ignored.json":b"invalid",
                   "assets/demo/sounds/ignored.ogg":b"x"*2000,
                   "unused.py":b"raise Exception('forbidden')"})
        malformed=pack({DEFAULT:b"{",IMAGE:sheet(7,8,red=29)})
        result=fonts.compile_layers([low,high,malformed])
        self.assertEqual((red(result,A),red(result,B)),(17,17))
        self.assertEqual(len(result["fonts"]["minecraft:default"]),2)
        self.assertNotIn("forbidden",json.dumps(result))

    def test_named_reference_can_resolve_lower_or_higher_png_only_layer(self):
        defs=pack({DEFAULT:[ref("demo:hud")],NAMED:[bitmap(A),space(**{B:-1})]})
        pixels=pack({IMAGE:sheet(red=33)})
        for layers in ([defs,pixels],[pixels,defs]):
            result=fonts.compile_layers(layers)
            self.assertEqual(red(result,A),33)
            self.assertEqual(metric(result,A),metric(result,A,"demo:hud"))
            self.assertEqual(metric(result,B),[-1])
            self.assertEqual(len(result["images"]),1)

    def test_cache_limits_are_shared_across_layers(self):
        rows=["".join(chr(0xe000+130*y+x) for x in range(130)) for y in range(2)]
        image=pack({IMAGE:sheet(130,2),DEFAULT:[dict(bitmap(A),chars=rows)]})
        spaces=pack({NAMED:[space(**{chr(0xe500+i):i for i in range(700)})]})
        result=fonts.compile_layers([spaces,image])
        self.assertEqual(len(result["images"]),256)
        self.assertEqual(len(result["fonts"]["demo:hud"]),512)
        self.assertLessEqual(len(json.dumps(result,separators=(",",":"))),fonts.MAX_CACHE)
        with patch.object(fonts,"MAX_CACHE",8192):
            small=fonts.compile_layers([spaces,image])
            self.assertLess(len(json.dumps(small)),8192)
        with self.assertRaises(ValueError):
            fonts.compile_layers([image]*(fonts.MAX_LAYERS+1))


    def test_archive_size_including_exact_128_mib_and_private_stamp(self):
        # Simulate a sparse ZIP without allocating or writing a large file.
        class OffsetStream(io.BytesIO):
            def __init__(self,offset):
                super().__init__()
                self.offset=offset
                self.write(bytes(65557))

            def tell(self):
                return self.offset+super().tell()

            def seek(self,pos,whence=0):
                if whence==0:
                    pos-=self.offset
                return self.offset+super().seek(pos,whence)

        content={DEFAULT:[space(**{A:-12})]}
        length=len(pack(content).getvalue())+65557
        limit=128<<20
        stream=pack(content,OffsetStream(limit-length))
        self.assertEqual(stream.tell(),limit)
        self.assertEqual(metric(fonts.compile_pack(stream),A),[-12])
        info=SimpleNamespace(st_mode=stat.S_IFREG|0o600,st_uid=os.geteuid(),st_size=limit,
                             st_ino=1,st_mtime_ns=2)
        self.assertEqual(fonts.stamped(info),[1,limit,2])
        info.st_size+=1
        with self.assertRaises(ValueError):
            fonts.stamped(info)
        stream.write(b"x")
        with self.assertRaises(ValueError):
            fonts.compile_pack(stream)
        self.assertEqual(stream.tell(),limit+1)

    def test_directory_streaming_and_corrupt_headers(self):
        class Bounded(io.BytesIO):
            def read(self,n=-1):
                if not 0<=n<=65557:
                    raise AssertionError("unbounded archive read")
                return super().read(n)

        stream=Bounded()
        with zipfile.ZipFile(stream,"w") as archive:
            for i in range(48):
                entry=zipfile.ZipInfo("other/%d"%i)
                entry.comment=b"x"*5000
                archive.writestr(entry,b"")
            archive.writestr(DEFAULT,json.dumps({"providers":[space(**{B:7})]}))
        self.assertEqual(metric(fonts.compile_pack(stream),B),[7])
        with patch.object(fonts,"MAX_ENTRIES",48),self.assertRaises(ValueError):
            fonts.compile_pack(stream)
        with self.assertRaises(ValueError):
            fonts.compile_pack(io.BytesIO(b"not zip data"))
        broken=bytearray(stream.getvalue())
        struct.pack_into("<H",broken,len(broken)-22+10,0)
        with self.assertRaises(ValueError):
            fonts.compile_pack(io.BytesIO(broken))

    def test_bad_crc_fake_expansion_and_symlink_are_local_failures(self):
        low=pack({IMAGE:sheet(red=10),DEFAULT:[bitmap(A)]})
        bad=bytearray(pack({IMAGE:sheet(red=20)},method=zipfile.ZIP_STORED).getvalue())
        bad[30+len(IMAGE)]^=1
        fake=bytearray(pack({IMAGE:b"x"*100000}).getvalue())
        offset=fake.index(b"PK\x01\x02")
        struct.pack_into("<I",fake,22,8)
        struct.pack_into("<I",fake,offset+24,8)
        link=zipfile.ZipInfo(IMAGE)
        link.external_attr=(stat.S_IFLNK|0o600)<<16
        for high in (io.BytesIO(bad),io.BytesIO(fake),pack({link:sheet(red=99)}),
                     pack({IMAGE:bytes((1<<20)+1)})):
            self.assertEqual(red(fonts.compile_layers([low,high]),A),10)
        for invalid in (b"["*18000+b"]"*18000,b" "*(512*1024+1),
                        b'{"providers":[],"size":'+b'1'*50000+b'}'):
            self.assertEqual(red(fonts.compile_layers([low,pack({DEFAULT:invalid})]),A),10)

    def test_priority_keeps_default_even_after_font_limit(self):
        files={"assets/demo/font/extra%d.json"%i:[space(**{A:i})] for i in range(100)}
        low=pack({DEFAULT:[space(**{C:4})]})
        result=fonts.compile_layers([low,pack(files)])
        self.assertEqual(metric(result,C),[4])
        self.assertEqual(len(result["fonts"]),80)

    def test_budget_preserves_other_top_faces_before_fallback_documents(self):
        low=pack({DEFAULT:[space(**{C:3})]})
        high=pack({DEFAULT:[space(**{A:1})],NAMED:[space(**{B:2})]})
        budget=fonts._Budget()
        with zipfile.ZipFile(high) as z:
            budget.raw=fonts.PNG_RESERVE+sum(i.file_size for i in z.infolist())
        with patch.object(fonts,"_Budget",return_value=budget):
            result=fonts.compile_layers([low,high])
        self.assertEqual(metric(result,A),[1])
        self.assertEqual(metric(result,B,"demo:hud"),[2])
        self.assertNotIn(str(ord(C)),result["fonts"]["minecraft:default"])

    def test_duplicate_document_and_stream_position_after_failure(self):
        original=pack({DEFAULT:[bitmap(A)]})
        # Two equally long paths map to the same document after mutation.
        other=DEFAULT.replace("default","another")
        raw=pack({DEFAULT:[bitmap(B)],other:[bitmap(C)]}).getvalue()
        broken=io.BytesIO(raw.replace(other.encode(),DEFAULT.encode()))
        original.seek(5)
        broken.seek(6)
        with self.assertRaises(ValueError):
            fonts.compile_layers([original,broken])
        self.assertEqual((original.tell(),broken.tell()),(5,6))


if __name__=="__main__":
    unittest.main()
