"""Bounded PNG decoding and RGB565 face sampling."""
import struct, zlib

def png(data, max_side=1024):
    """Decode only bounded, non-interlaced PNGs. Ignore all text/metadata."""
    if len(data)>1048576 or data[:8]!=b'\x89PNG\r\n\x1a\n':
        raise ValueError('PNG signature or length')
    offset=8
    header=palette=alpha=None
    compressed=bytearray()
    ended=False
    while offset+12<=len(data):
        size,kind=struct.unpack_from('>I4s',data,offset)
        end=offset+8+size
        if end+4>len(data) or zlib.crc32(data[offset+4:end])!=struct.unpack_from('>I',data,end)[0]:
            raise ValueError('PNG chunk')
        payload=data[offset+8:end]
        offset=end+4
        if kind==b'IHDR':
            if header or len(payload)!=13:
                raise ValueError('PNG header')
            header=struct.unpack('>IIBBBBB',payload)
        elif header is None:
            raise ValueError('missing PNG header')
        elif kind==b'PLTE':
            if len(payload)%3 or not 0<len(payload)<=768:
                raise ValueError('PNG palette')
            palette=payload
        elif kind==b'tRNS':
            if len(payload)>256:
                raise ValueError('PNG transparency')
            alpha=payload
        elif kind==b'IDAT':
            compressed.extend(payload)
        elif kind==b'IEND':
            ended=not size and offset==len(data)
            break
        elif not kind[0]&32:
            raise ValueError('unsupported PNG chunk')
    if not ended or not header:
        raise ValueError('incomplete PNG')
    w,h,bits,kind,method,filters,interlace=header
    if (not 0<w<=max_side or not 0<h<=max_side or w*h>262144 or method or filters or interlace
            or kind not in (0,2,3,4,6) or bits not in (1,2,4,8)
            or (bits!=8 and kind not in (0,3)) or (kind==3 and not palette)):
        raise ValueError('unsupported PNG')
    channels={0:1,2:3,3:1,4:2,6:4}[kind]
    stride=(w*channels*bits+7)//8
    size=h*(1+stride)
    dec=zlib.decompressobj()
    try:
        rows=dec.decompress(bytes(compressed),size+1)
    except zlib.error as err:
        raise ValueError('PNG compression') from err
    if len(rows)!=size or not dec.eof or dec.unused_data:
        raise ValueError('PNG size mismatch')
    prev=bytearray(stride)
    rgba=bytearray()
    mask=(1<<bits)-1
    transparent=None
    if alpha is not None and kind!=3:
        if kind not in (0,2) or len(alpha)!=channels*2:
            raise ValueError('PNG alpha')
        transparent=struct.unpack('>'+'H'*channels,alpha)
    for pos in range(0,len(rows),stride+1):
        tag=rows[pos]
        if tag>4:
            raise ValueError('PNG filter')
        row=bytearray(rows[pos+1:pos+1+stride])
        if tag:
            for i,b in enumerate(row):
                left=row[i-channels] if i>=channels else 0
                up=prev[i]
                if tag==1:
                    value=left
                elif tag==2:
                    value=up
                elif tag==3:
                    value=(left+up)//2
                else:
                    diag=prev[i-channels] if i>=channels else 0
                    x,y,z=abs(up-diag),abs(left-diag),abs(left+up-2*diag)
                    value=left if x<=y and x<=z else up if y<=z else diag
                row[i]=(b+value)&255
        prev=row
        if kind==6:
            rgba.extend(row)
            continue
        for x in range(w):
            if kind in (0,3):
                n=(row[x*bits//8]>>(8-bits-(x*bits%8)))&mask
                if kind==3:
                    if n*3>=len(palette):
                        raise ValueError('PNG palette index')
                    rgba.extend(palette[3*n:3*n+3])
                    rgba.append(alpha[n] if alpha and n<len(alpha) else 255)
                else:
                    rgba.extend([255*n//mask]*3+[0 if transparent==(n,) else 255])
            elif kind==4:
                rgba.extend([row[x*2]]*3+[row[x*2+1]])
            else:
                color=row[x*3:x*3+3]
                rgba.extend(color)
                rgba.append(0 if transparent==tuple(color) else 255)
    return w,h,bytes(rgba)


def tiles(rgb, part, rotate, stride=64):
    if not part:
        return bytes(768)
    u,v,w,h,d = part
    faces = [(0,d,d,h),(d+w,d,d,h),(d+w,0,w,d),(d,0,w,d),
             (2*d+w,d,w,h),(d,d,w,h)]
    out = bytearray()
    for axis in range(6):
        index = (0,1,5,4,2,3)[axis] if rotate else axis
        x,y,width,height = faces[index]
        for row in range(8):
            for col in range(8):
                a,b = col,row
                if rotate and axis<2:
                    a,b = row,col
                if index in (1,4):
                    a=7-a
                px=u+x+(2*a+1)*width//16
                py=v+y+(2*b+1)*height//16
                if px >= stride or (py*stride+px+1)*3 > len(rgb):
                    raise ValueError('Invalid texture coordinates')
                i=(py*stride+px)*3
                r,g,blue=rgb[i:i+3]
                out.extend(struct.pack('<H', (r>>3)<<11 | (g>>2)<<5 | (blue>>3)))
    return out
