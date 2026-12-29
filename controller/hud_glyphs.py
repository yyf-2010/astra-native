"""Small, private glyph cache for the live HUD, shared across both views.

The converter is run outside the supervisor. Read only local font metadata
and bounded PNGs in a mounted server pack. Never extract archive paths,
interpret TTFs or pass server markup, audio, and file names to the browser.
"""
import base64
import json
import os
import re
import stat
import struct
from typing import NamedTuple
import zlib


MAX_CACHE=512*1024
FONT=re.compile(r"assets/([a-z0-9_.-]+)/font/([a-z0-9_./-]+)\.json")
RESOURCE=re.compile(r"[a-z0-9_.-]+:[a-z0-9_./-]+")


def private(n):
    return (0xe000<=n<=0xf8ff or 0xf0000<=n<=0xffffd or 0x100000<=n<=0x10fffd)


def resource(value):
    if not isinstance(value,str) or not value or len(value)>80:
        return None
    if ":" not in value:
        value="minecraft:"+value
    if (not RESOURCE.fullmatch(value) or ".." in value or
            any(p in ("",".") for p in value.replace(":","/").split("/"))):
        return None
    return value


def chunk(tag,data):
    return struct.pack(">I",len(data))+tag+data+struct.pack(">I",zlib.crc32(tag+data))


def tile(pixels,w,x,y,cw,ch):
    # Preserve pixel edges. Strip metadata and right-side transparent
    # padding. Keep all output sizes small even for decorative server art.
    stride=w*4
    right=0
    for yy in range(y,y+ch):
        for xx in range(cw-1,right-1,-1):
            if pixels[yy*stride+(x+xx)*4+3]:
                right=xx+1
                break
    if not right:
        return 0,None
    scale=min(1,96/right,40/ch)
    width,height=max(1,round(right*scale)),max(1,round(ch*scale))
    data=bytearray()
    for row in range(height):
        start=(y+int((row+.5)*ch/height))*stride+x*4
        data.append(0)
        for col in range(width):
            i=start+int((col+.5)*right/width)*4
            data.extend(pixels[i:i+4])
    header=struct.pack(">IIBBBBB",width,height,8,6,0,0,0)
    png=(b"\x89PNG\r\n\x1a\n"+chunk(b"IHDR",header)+
         chunk(b"IDAT",zlib.compress(data,4))+chunk(b"IEND",b""))
    return right,base64.b64encode(png).decode("ascii")


# The deployed converter is standalone (-IB). Read ZIP32 central records in
# two passes instead of retaining ZipInfo objects and arbitrary ZIP comments.
# All budgets except archive bytes / entry count are shared by the stack.
MAX_PACK=128<<20
MAX_LAYERS=32
MAX_ENTRIES=40000
MAX_FONTS=80
PNG_RESERVE=4<<20
DEFAULT="minecraft:default"
_END=struct.Struct("<4s4H2IH")
_CENTRAL=struct.Struct("<4s6H3I5H2I")
_LOCAL=struct.Struct("<4s5H3I2H")
_CELL=struct.Struct("<BBI")
_ERRORS=(ValueError,KeyError,TypeError,IndexError,AttributeError,RecursionError,
         zlib.error,OverflowError,struct.error)


def _exact(stream,n):
    data=stream.read(n)
    if len(data)!=n:
        raise ValueError("short font archive")
    return data


class _Budget:
    def __init__(self):
        self.raw=16<<20
        self.compressed=20<<20
        self.pixels=16<<20
        self.providers=8192
        self.cells=65536


class _Layer:
    """Seekable caller-owned stream. Only read selected font JSONs and PNGs."""
    def __init__(self,stream):
        self.stream=stream
        stream.seek(0,os.SEEK_END)
        size=stream.tell()
        if not _END.size<=size<=MAX_PACK:
            raise ValueError("font archive size")
        start=max(0,size-_END.size-65535)
        stream.seek(start)
        tail=_exact(stream,size-start)
        pos=tail.rfind(b"PK\x05\x06")
        if pos<0 or pos+_END.size>len(tail):
            raise ValueError("font archive end")
        _,disk,first,count,total,length,offset,comment=_END.unpack_from(tail,pos)
        if (disk or first or count!=total or total>MAX_ENTRIES or
                pos+_END.size+comment!=len(tail) or length<total*_CENTRAL.size or
                offset+length!=start+pos):
            raise ValueError("font archive directory")
        self.offset=offset
        self.end=offset+length
        self.count=total

    def entries(self,wanted=None):
        stream=self.stream
        stream.seek(self.offset)
        found=set()
        for _ in range(self.count):
            (magic,_,_,flags,method,_,_,crc,packed,size,n,extra,note,disk,_,mode,
             offset)=_CENTRAL.unpack(_exact(stream,_CENTRAL.size))
            if (magic!=b"PK\x01\x02" or disk or not n or
                    stream.tell()+n+extra+note>self.end):
                raise ValueError("invalid font directory entry")
            if n>128:
                stream.seek(n+extra+note,os.SEEK_CUR)
                continue
            name=_exact(stream,n)
            if extra or note:
                stream.seek(extra+note,os.SEEK_CUR)
            if not name.startswith(b"assets/") or not name.isascii():
                continue
            name=name.decode("ascii")
            if wanted is None:
                match=FONT.fullmatch(name)
                if not match:
                    continue
                key=resource(":".join(match.groups()))
                if not key:
                    continue
                limit=512<<10
            else:
                if name not in wanted:
                    continue
                key=name
                limit=1<<20
            if (flags&~0x80e or method not in (0,8) or size>limit or packed>limit+65536
                    or (not method and size!=packed) or offset+_LOCAL.size+n+packed>self.offset
                    or stat.S_IFMT(mode>>16) not in (0,stat.S_IFREG)):
                continue
            if key in found:
                raise ValueError("duplicate font asset")
            found.add(key)
            yield key,_Asset(self,name,offset,flags,method,crc,packed,size)
        if stream.tell()!=self.end:
            raise ValueError("font directory length")


class _Asset(NamedTuple):
    layer: _Layer
    name: str
    offset: int
    flags: int
    method: int
    crc: int
    packed: int
    size: int

    def read(self,budget):
        layer,name,offset,flags,method,crc,packed,size=self
        if size>budget.raw or packed>budget.compressed:
            raise ValueError("font input budget")
        budget.raw-=size
        budget.compressed-=packed
        stream=layer.stream
        stream.seek(offset)
        sig,_,bits,kind,_,_,check,clen,length,n,extra=_LOCAL.unpack(_exact(stream,_LOCAL.size))
        if (sig!=b"PK\x03\x04" or bits!=flags or kind!=method or n!=len(name)
                or (not flags&8 and (check,clen,length)!=(crc,packed,size))
                or stream.tell()+n+extra+packed>layer.offset or _exact(stream,n)!=name.encode("ascii")):
            raise ValueError("invalid local font entry")
        if extra:
            stream.seek(extra,os.SEEK_CUR)
        data=_exact(stream,packed)
        if method:
            decoder=zlib.decompressobj(-15)
            data=decoder.decompress(data,size+1)
            if not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
                raise ValueError("font decompression")
        if len(data)!=size or zlib.crc32(data)!=crc:
            raise ValueError("font checksum")
        return data


def _integer(value):
    if len(value)>16:
        raise ValueError("font integer")
    return int(value)


def _providers(entry,face,budget):
    """Reduce one document at a time. Keep no arbitrary server JSON or text."""
    # Keep part of the shared read budget available for actual pixels when
    # many layers contain large fallback or Unicode provider documents.
    if entry.size>budget.raw-PNG_RESERVE:
        return
    data=entry.read(budget)
    if (b"\0" in data or data.count(b'{')+data.count(b'[')+data.count(b',')>16384):
        raise ValueError("font metadata size")
    group=json.loads(data,parse_int=_integer)["providers"]
    if not isinstance(group,list):
        return
    group=[p for p in group[:512] if isinstance(p,dict)]
    # Apply the small named-font exception per document. Adding a lower
    # fallback repertoire must not suppress a higher icon font's ASCII keys.
    total=sum(len(row) for p in group if isinstance(p.get("chars"),list)
              for row in p["chars"] if isinstance(row,str))
    small=face!=DEFAULT and total<=128
    for p in group:
        if not budget.providers or not budget.cells:
            break
        kind=p.get("type")
        if not isinstance(kind,str):
            continue
        kind=kind.split(":")[-1]
        if kind=="reference":
            ref=resource(p.get("id"))
            if ref:
                budget.providers-=1
                yield kind,ref
        elif kind=="space" and isinstance(p.get("advances"),dict):
            spaces=[]
            for ch,advance in p["advances"].items():
                if (len(ch)==1 and ch!=" " and type(advance) in (float,int)
                        and -1024<=advance<=1024):
                    spaces.append((str(ord(ch)),round(advance,2)))
                    budget.cells-=1
                    if not budget.cells:
                        break
            if spaces:
                budget.providers-=1
                yield kind,spaces
        elif kind=="bitmap":
            rows=p.get("chars")
            height,ascent=p.get("height",8),p.get("ascent")
            file=resource(p.get("file"))
            if (not file or not file.endswith(".png") or not isinstance(rows,list)
                    or not 0<len(rows)<=256 or not isinstance(rows[0],str)
                    or not 0<len(rows[0])<=256 or type(height) is not int
                    or type(ascent) is not int or abs(height)>1024
                    or not all(isinstance(s,str) and len(s)==len(rows[0]) for s in rows)):
                continue
            targets=bytearray()
            for y,row in enumerate(rows):
                for x,c in enumerate(row):
                    code=ord(c)
                    if private(code) or small and 32<code<=0x10ffff:
                        targets.extend(_CELL.pack(x,y,code))
                        budget.cells-=1
                        if not budget.cells:
                            break
                if not budget.cells:
                    break
            if targets:
                budget.providers-=1
                ns,path=file.split(":")
                yield kind,f"assets/{ns}/textures/{path}",len(rows[0]),len(rows),height,ascent,targets


def _index(layers,budget):
    # Providers stack, images replace. Collect documents first so the default
    # face remains usable even if many unrelated named fonts precede it.
    documents={}
    for rank,layer in enumerate(layers):
        for face,entry in layer.entries():
            if face not in documents and len(documents)>=MAX_FONTS:
                if face!=DEFAULT:
                    continue
                documents.popitem()
            documents.setdefault(face,[]).append((rank,entry))
    # Finish each higher layer before charging lower fallback documents.
    # Otherwise repeated large fonts can starve unrelated top-layer faces.
    providers={face:[] for face in documents}
    jobs=[(rank,face,entry) for face,items in documents.items() for rank,entry in items]
    jobs.sort(key=lambda job:(job[0],job[1]!=DEFAULT))
    images={}
    for _,face,entry in jobs:
        try:
            for command in _providers(entry,face,budget):
                providers[face].append(command)
                if command[0]=="bitmap":
                    images.setdefault(command[1],[])
        except _ERRORS:
            continue
    if images:
        count=0
        for layer in layers:
            for name,entry in layer.entries(images):
                count+=1
                if count>16384:
                    raise ValueError("font texture index")
                images[name].append(entry)
    return providers,images


def compile_layers(streams):
    """Merge caller-owned seekable binary ZIP streams, lowest priority first.

    Each face tries higher providers first, in declaration order. References
    see the merged set of faces and PNG lookup is global across the stack.
    """
    if __package__:
        from .skin_assets import png
    else:
        from skin_assets import png
    if len(streams)>MAX_LAYERS:
        raise ValueError("too many font layers")
    budget=_Budget()
    positions=[stream.tell() for stream in streams]
    try:
        layers=[_Layer(stream) for stream in reversed(streams)]
        providers,textures=_index(layers,budget)
        fonts,images,seen={},[],{}
        remaining=MAX_CACHE-max(4096,256+sum(len(name)+8 for name in providers))

        def add(table,key,metric,icon=None):
            nonlocal remaining
            if key in table or len(table)>=512 or remaining<128:
                return
            if icon:
                if icon not in seen:
                    if len(images)>=256 or len(icon)+256>=remaining:
                        return
                    seen[icon]=len(images)
                    images.append(icon)
                    remaining-=len(icon)+4
                metric.append(seen[icon])
            table[key]=metric
            remaining-=64

        def bitmap(table,command):
            _,name,cols,rows,height,ascent,cells=command
            if not any(str(code) not in table for _,_,code in _CELL.iter_unpack(cells)):
                return
            for entry in textures[name]:
                try:
                    data=entry.read(budget)
                    w,h=struct.unpack_from(">II",data,16)
                    if (not w or not h or w%cols or h%rows or w*h>min(262144,budget.pixels)):
                        continue
                    budget.pixels-=w*h
                    w,h,pixels=png(data)
                    break
                except _ERRORS:
                    continue
            else:
                return
            cw,ch=w//cols,h//rows
            drawn=0
            for x,y,code in _CELL.iter_unpack(cells):
                if remaining<128 or len(table)>=512 or drawn>=512:
                    break
                key=str(code)
                if key in table:
                    continue
                drawn+=1
                if height<=0 or ascent<-512:
                    add(table,key,[max(-1024,min(1024,round(cw*height/ch)+1))])
                    continue
                ink,icon=tile(pixels,w,x*cw,y*ch,cw,ch)
                if icon:
                    add(table,key,[round(ink*height/ch)+1,height,ascent],icon)

        def build(face,trail=()):
            if face in fonts:
                return fonts[face]
            if face not in providers or len(trail)>6 or face in trail or remaining<128:
                return {}
            table={}
            for command in providers[face]:
                if remaining<128 or len(table)>=512:
                    break
                if command[0]=="reference":
                    for k,v in build(command[1],trail+(face,)).items():
                        add(table,k,v)
                elif command[0]=="space":
                    for k,v in command[1]:
                        add(table,k,[v])
                else:
                    bitmap(table,command)
            fonts[face]=table
            return table

        build(DEFAULT)
        for name in providers:
            build(name)
        # Break the recursive closure before returning. A long-lived caller
        # can immediately release its streams and start another conversion.
        del build
        return {"fonts":{k:v for k,v in fonts.items() if v},"images":images}
    finally:
        for stream,position in zip(streams,positions):
            stream.seek(position)


def compile_pack(stream):
    """Compatibility entry point for the original single-pack HUD cache."""
    return compile_layers([stream])


def stamped(info):
    if (not stat.S_ISREG(info.st_mode) or info.st_uid!=os.geteuid() or info.st_mode&0o077
            or not 0<info.st_size<=MAX_PACK):
        raise ValueError("private pack required")
    return [info.st_ino,info.st_size,info.st_mtime_ns]
