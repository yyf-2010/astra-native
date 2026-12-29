"""Offline tests for the atlas-bound animation companion."""
import contextlib
import json
from pathlib import Path
import tempfile
import unittest
import zipfile
import struct
import zlib

from tools import block_motion as motion
from tools.asset_cache import Assets


def chunk(name, body):
    return struct.pack(">I",len(body))+name+body+struct.pack(">I",zlib.crc32(name+body))


def png(color=b'\x19\xde\x56\xff',width=64,height=64,body=None):
    header=struct.pack(">IIBBBBB",width,height,8,6,0,0,0)
    raw=body if body is not None else (b'\0'+color*width)*height
    return (b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',header)+
            chunk(b'IDAT',zlib.compress(raw))+chunk(b'IEND',b''))


class AnimationTests(unittest.TestCase):
    def test_no_invented_timing_for_tall_nonanimated_textures(self):
        with tempfile.TemporaryDirectory() as work:
            result=motion.bake([],work,0,1,[dict(texture_id=0,inferred=True)],objects=True)
            self.assertEqual(result,dict(no_schedule=1,tracks=0))
            self.assertFalse((Path(work)/'objects.aba').exists())

    def test_server_fractional_durations_and_isolated_out_of_range(self):
        self.assertEqual(motion.schedule(dict(frametime=2.5),4,recover=True),
                         ([(0,3),(1,5),(2,8),(3,10)],False))
        self.assertEqual(motion.schedule(dict(frames=[0,1,2,3,4,3]),4,recover=True)[0],
                         [(0,1),(1,2),(2,3),(3,4),(3,5)])
        for meta in (dict(frametime=float('nan')),dict(frames=[99]),dict(frames=[False])):
            with self.assertRaises(ValueError):
                motion.schedule(meta,4,recover=True)
        with self.assertRaises(ValueError):
            motion.schedule(dict(frametime=2.5),4)

    def test_schedule(self):
        self.assertEqual(motion.schedule({},3),([(0,1),(1,2),(2,3)],False))
        self.assertEqual(motion.schedule(dict(frametime=2,frames=[2,dict(index=0,time=3),2],
                                              interpolate=True),3),([(2,2),(0,5),(2,7)],True))
        for meta in (dict(frames=[-1]),dict(frames=[False]),dict(frames=[1]),
                     dict(frames=[dict(index=0,time=0)]),dict(frametime=1<<31),
                     dict(frames=[0]*2049),dict(frames="0")):
            with self.assertRaises(ValueError):
                motion.schedule(meta,1)

    def test_build_and_bad_sequence(self):
        with tempfile.TemporaryDirectory() as work:
            root=Path(work)
            path=root/'test.zip'
            image=png(width=1,height=2,body=b'\0\xff\0\0\xff\0\0\0\xff\xff')
            with zipfile.ZipFile(path,'w') as z:
                for name,steps in [('light',[1,0,1]),('bad',[1,2]),('water_flow',[1,0])]:
                    key=f'assets/test/textures/block/{name}.png'
                    if name=='water_flow':
                        key=key.replace('test','minecraft')
                    z.writestr(key,image)
                    z.writestr(key+'.mcmeta',json.dumps({'animation':{'frames':steps}}))
            rows=[dict(texture_id=i,resource='test:block/'+name,sheet=[1,2],rect=[0,1,1,1],
                       frame_count=2,frame=1,inferred=False,tint=0xffffff)
                  for i,name in enumerate(('light','bad'))]
            (root/'blocks.audit.json').write_text(json.dumps(dict(
                summary=dict(crc32=1234,ntextures=2),static_frames=rows)))
            with contextlib.closing(Assets(path)) as z:
                result=motion.build([(z,True)],root)
                with self.assertRaises(FileExistsError):
                    motion.build([(z,True)],root)
            self.assertEqual((result['bad'],result['fluid'],result['tracks'],result['frames']),(1,1,2,5))
            data=(root/'blocks.aba').read_bytes()
            header=motion.HEADER.unpack_from(data)
            self.assertEqual(header[:7],(b'ABA1',774,16,1234,2,2,5))
            self.assertEqual(header[-1],zlib.crc32(data[32:],zlib.crc32(data[:28])))
            self.assertEqual(motion.TRACK.unpack_from(data,32),(0,0,3,0,3))
            self.assertEqual(motion.TRACK.unpack_from(data,48),(3,3,2,0,2))
            self.assertEqual(motion.FRAME.unpack_from(data,64),(1,0,0))
            self.assertEqual(motion.FRAME.unpack_from(data,80),(3,0,0))
            self.assertEqual(data[104:106],b'\x1f\0')
