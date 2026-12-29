"""Index local visual assets and read bounded texture layers."""
import contextlib
import os
import re
import stat
import tempfile
import zipfile
import zlib
from pathlib import Path
from controller import skin_assets as skin

MAX_FILE=1<<20
MAX_TOTAL=96<<20
SAFE=re.compile(r"assets/[a-z0-9_.-]+/(?:textures/(?:[a-z0-9_.-]+/)*[a-z0-9_.-]+\.png(?:\.mcmeta)?|(?:blockstates|models|items|equipment)/(?:[a-z0-9_.-]+/)*[a-z0-9_.-]+\.json)")


class Assets:
    """Index only visual assets. No jar classes, language files or audio."""
    def __init__(self,path):
        path=Path(path)
        if not path.is_file() or path.stat().st_size>64<<20:
            raise ValueError("bad archive size")
        self.archive=zipfile.ZipFile(path)
        self.members={}
        try:
            if len(self.archive.infolist())>40000:
                raise ValueError("too many entries")
            size=0
            for info in self.archive.infolist():
                if info.is_dir():
                    continue
                name=info.orig_filename
                if ('\\' in name or '\0' in name or name.startswith('/') or
                        any(p in ('','.','..') for p in name.split('/'))):
                    raise ValueError('unsafe member name')
                if not SAFE.fullmatch(name):
                    continue
                mode=info.external_attr>>16
                if (name in self.members or len(name)>240 or name.count('/')>24 or
                        info.flag_bits&1 or stat.S_IFMT(mode) not in (0,stat.S_IFREG) or
                        info.compress_type not in (zipfile.ZIP_STORED,zipfile.ZIP_DEFLATED) or
                        info.file_size>MAX_FILE):
                    raise ValueError('invalid or duplicate visual asset')
                size+=info.file_size
                if size>MAX_TOTAL:
                    raise ValueError('expanded size limit')
                self.members[name]=info
        except BaseException:
            self.archive.close()
            raise

    def close(self):
        self.archive.close()

    def read(self,name):
        info=self.members[name]
        with self.archive.open(info) as stream:
            data=stream.read(MAX_FILE+1)
        if len(data)!=info.file_size:
            raise ValueError('asset length')
        return data


@contextlib.contextmanager
def new_directory(out):
    """Stage on the target filesystem and publish only a complete, new tree."""
    out=Path(out).absolute()
    if out.exists() or out.is_symlink():
        raise FileExistsError('choose a new output directory')
    out.parent.mkdir(mode=0o700,parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.astra-preview-',dir=out.parent) as work:
        stage=Path(work)/'result'
        stage.mkdir(mode=0o700)
        yield stage
        if out.exists() or out.is_symlink():
            raise FileExistsError('output already exists')
        stage.rename(out)


def rgb(data):
    result=bytearray(len(data)//4*3)
    for i in range(3):
        result[i::3]=data[i::4]
    return result


class Sources:
    def __init__(self,archives):
        self.archives=archives
        self.overrides=set()

    def entity(self,names,dimensions=None):
        for archive,custom in self.archives:
            for name in names:
                path="assets/minecraft/textures/entity/"+name+".png"
                if path not in archive.members:
                    continue
                try:
                    data=archive.read(path)
                    width,height,rgba=skin.png(data)
                    if dimensions and dimensions!=(width,height):
                        # A higher resolution pack may retain the same UV layout.
                        w,h=dimensions
                        if width<w or height<h or width%w or height%h or width//w!=height//h:
                            continue
                        scale=width//w
                        buf=bytearray()
                        for y in range(h):
                            for x in range(w):
                                index=4*((y*scale+scale//2)*width+x*scale+scale//2)
                                buf.extend(rgba[index:index+4])
                        width,height,rgba=w,h,bytes(buf)
                    if custom:
                        self.overrides.add(path)
                    return width,height,rgba,data
                except (ValueError,zipfile.BadZipFile,zlib.error):
                    continue
        return None
