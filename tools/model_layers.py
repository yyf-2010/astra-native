"""Local geometry, sampling and texture helpers for entity variants."""
import math, struct, zipfile, zlib

PART=struct.Struct('<18fI384H')
BOX=struct.Struct('>B123f')
HEADER=struct.Struct('<4sHHI')
PROTOCOL=774
LIMIT=2*1024*1024

# LivingEntityRenderer puts the feet at Y=1.501 in model space. draw_layer
# multiplies normalized coordinates by the hitbox height. Use that same height
# for skins with different ears, hats or coats so the body never changes size.
STANDING_HEIGHT={
    'bat':.9, 'tadpole':.3, 'cat':.7, 'ocelot':.7, 'fox':.7, 'wolf':.85, 'rabbit':.5,
    'cow':1.4, 'cold_cow':1.4, 'warm_cow':1.4, 'mooshroom':1.4, 'pig':.9, 'cold_pig':.9,
    'chicken':.7, 'cold_chicken':.7, 'sheep':1.3, 'creeper':1.7,
    'llama':1.87, 'trader_llama':1.87,
    'horse':1.6, 'skeleton_horse':1.6, 'zombie_horse':1.6, 'donkey':1.5, 'mule':1.6,
    'villager':1.95, 'zombie_villager':1.95, 'wandering_trader':1.95, 'witch':1.95,
    'camel':2.375, 'camel_husk':2.375, 'goat':1.3, 'hoglin':1.4, 'zoglin':1.4,
    'sniffer':1.75, 'copper_golem':.98, 'snow_golem':1.9, 'warden':2.9, 'bogged':1.99,
    'allay':.6, 'bee':.6, 'blaze':1.8, 'breeze':1.77, 'vex':.8, 'phantom':.5,
    'spider':.9, 'cave_spider':.5, 'silverfish':.3, 'endermite':.3,
    'axolotl':.42, 'dolphin':.6, 'guardian':.85, 'elder_guardian':1.9975,
    'cod':.3, 'salmon':.4, 'tropical_fish':.4, 'pufferfish':.7, 'turtle':.4,
    'zombie_nautilus':.95, 'evoker_fangs':.8,
}


def unpack(raw):
    if raw[:4]!=b'ALB1':
        raise ValueError('bridge signature')
    index=4
    while index<len(raw):
        if index+2>len(raw):
            raise ValueError('short layer name')
        length=int.from_bytes(raw[index:index+2],'big')
        index+=2
        if not 0<length<=96 or index+length+2>len(raw):
            raise ValueError('bad layer name')
        name=raw[index:index+length].decode('ascii')
        index+=length
        count=int.from_bytes(raw[index:index+2],'big')
        index+=2
        end=index+count*BOX.size
        if not 0<count<=96 or end>len(raw):
            raise ValueError('bad part count')
        yield name,list(BOX.iter_unpack(raw[index:end]))
        index=end


def minus(a,b):
    return tuple(x-y for x,y in zip(a,b))


def average(points):
    return tuple(sum(t)/len(points) for t in zip(*points))


def dot(a,b):
    return sum(x*y for x,y in zip(a,b))


def sample(image,a,b,c,cutoff=128):
    """8x8 affine UV patch. RGB565 zero is reserved for transparency."""
    width,height,rgba,_=image
    dx,dy=minus(b,a),minus(c,a)
    tile=[]
    for row in range(8):
        for col in range(8):
            s,t=(col+.5)/8,(row+.5)/8
            x=min(width-1,max(0,int(width*(a[0]+dx[0]*s+dy[0]*t))))
            y=min(height-1,max(0,int(height*(a[1]+dx[1]*s+dy[1]*t))))
            base=4*(y*width+x)
            red,green,blue,alpha=rgba[base:base+4]
            color=(red>>3)<<11|(green>>2)<<5|(blue>>3)
            # ALY1 has binary alpha. Ordered coverage on the slime shell
            # keeps the internal face visible through translucent texels.
            threshold=cutoff if cutoff is not None else ((32,224),(160,96))[row%2][col%2]
            tile.append(max(color,1) if alpha>=threshold else 0)
    return tile


def face_tiles(vertices,center,axes,extent,image,cutoff=128,flat=False):
    """Sort arbitrary UV orientations into the P4 order (-X,+X,-Y,+Y,-Z,+Z)."""
    result=[None]*6
    if flat:
        result[:4]=[[0]*64]*4
    for i in range(0,24,4):
        face=vertices[i:i+4]
        local=[tuple(dot(minus(p[:3],center),axis)/e for axis,e in zip(axes,extent)) for p in face]
        if flat:
            # The four edge quads collapse to lines. The bridge negates
            # all three coordinates, so positive winding faces local -Z.
            a,b,c=local[0],local[1],local[3]
            winding=(b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0])
            if abs(winding)<.001:
                continue
            side,index=2,4+int(winding<0)
        else:
            mid=average(local)
            side=max(range(3),key=lambda n:abs(mid[n]))
            index=side*2+int(mid[side]>0)
            if abs(mid[side])<.999:
                raise ValueError("noncuboid face")
        if result[index] is not None:
            raise ValueError("noncuboid face")
        # A P4 piece reads local U ascending and V descending, regardless
        # of whether the authored face was mirrored or rotated.
        u,v=(2 if side==0 else 0),(2 if side==1 else 1)
        corners={(p[u]>0,p[v]<0):vert[3:] for p,vert in zip(local,face)}
        if len(corners)!=4:
            raise ValueError("degenerate face")
        a,b,c=corners[False,False],corners[True,False],corners[False,True]
        result[index]=sample(image,a,b,c,cutoff)
    if None in result:
        raise ValueError("missing cuboid face")
    return [value for tile in result for value in tile]


def parts_from(boxes,image,cutoff=128):
    """Recover oriented cuboids, including thin two-sided Java planes."""
    parts=[]
    for box in boxes:
        head,pivot=box[0],box[1:4]
        if head>1 or not all(math.isfinite(x) for x in box):
            raise ValueError('invalid vertex')
        vertices=[box[i:i+5] for i in range(4,len(box),5)]
        points=[p[:3] for p in vertices]
        center=average(points)
        edges=[minus(points[1],points[0]),minus(points[3],points[0]),
               minus(average(points[:4]),center)]
        lengths=[math.sqrt(dot(d,d)) for d in edges]
        # Axolotl legs have a tiny authored inflation. Normalizing their
        # near-zero dimension amplifies float error into an invalid UV face.
        flat=min(lengths)<.00025
        if flat:
            for i in range(0,24,4):
                a,b=(minus(points[i+j],points[i]) for j in (1,3))
                normal=tuple(a[j-2]*b[j-1]-b[j-2]*a[j-1] for j in range(3))
                edges=[a,b,normal]
                lengths=[math.sqrt(dot(d,d)) for d in edges]
                if min(lengths[:2])>.0005 and lengths[2]>1e-7:
                    break
            else:
                continue
        axes=[tuple(v/length for v in edge) for edge,length in zip(edges,lengths)]
        if any(abs(dot(axes[i],axes[(i+1)%3]))>.001 for i in range(3)):
            continue
        extent=(lengths[0]/2,lengths[1]/2,.0005 if flat else lengths[2])
        texels=face_tiles(vertices,center,axes,extent,image,cutoff,flat)
        if not any(texels):
            continue
        parts.append((center,extent,axes,pivot,head,texels))
    return parts


def pack_parts(parts,name=''):
    if not parts or len(parts)>96:
        return b''
    low,high=math.inf,-math.inf
    for center,extent,axes,*_ in parts:
        radius=sum(abs(axis[1])*e for axis,e in zip(axes,extent))
        low=min(low,center[1]-radius)
        high=max(high,center[1]+radius)
    if high-low<1e-5:
        return b''
    scale=1/(high-low)
    # A standalone horizontal cutout has no meaningful vertical span.
    # Keep it centered and scale by the authored width, not the thin edge.
    longest=max(max(part[1]) for part in parts)*2
    if high-low<longest*.01:
        scale,low=1/longest,(low+high-longest)/2
    # draw_layer multiplies each axis by hitbox height. Do not stretch
    # horizontal shafts to the height of the whole hitbox or shrink a
    # boat just because it has oars or a chest above the hull.
    if name.endswith(('_boat','_raft')):
        scale,low=1/.5625,-.375
    elif name.endswith('minecart'):
        scale,low=1/.7,-.3125
    elif name in ('arrow','spectral_arrow','trident'):
        scale,low=2.,-.25
    elif name=='ender_dragon':
        scale,low=1/8,-1.501
    elif name in ('ghast','happy_ghast','happy_ghast_baby'):
        # The hitbox is the body. Stretching the body plus the dangling
        # tentacles into that cube would shrink both adult and baby heads.
        body=max(parts,key=lambda part:min(part[1]))
        radius=min(body[1])
        if radius>.25:
            scale,low=1/(2*radius),body[0][1]-radius
    elif name in ('squid','glow_squid'):
        # SquidRenderer translates the swimming body by +0.5 - 1.2.
        scale,low=1/.8,-.801
    elif name in ('nautilus','nautilus_baby'):
        # AVL1 can pass the species for either shell. The eight-pixel baby
        # is already half size in ALB1 and draw_layer halves its height too.
        baby=name=='nautilus_baby' or high-low<.75
        scale,low=(2 if baby else 1)/.95,-1.501
    elif name=='wither':
        # WitherBossRenderer doubles the resting model, including its lift.
        scale,low=2/3.5,-1.501
    elif name=='end_crystal':
        # The bedrock pedestal extends into the block below the crystal.
        scale,low=1.,.5
    elif name in ('wind_charge','breeze_wind_charge','wither_skull'):
        scale,low=1/.3125,0.
    elif name=='shulker_bullet':
        scale,low=.5/.3125,-.3
    elif name=='llama_spit':
        scale,low=1/.25,-.15
    elif name in STANDING_HEIGHT:
        scale,low=1/STANDING_HEIGHT[name],-1.501
    def relative(p):
        return (p[0]*scale,(p[1]-low)*scale,p[2]*scale)
    raw=bytearray()
    for center,extent,axes,pivot,head,texels in parts:
        center=relative(center)
        extent=tuple(v*scale for v in extent)
        pivot=relative(pivot) if head else (0.,0.,0.)
        if max(map(abs,center+extent+pivot))>4 or min(extent)<1e-5:
            return b''
        raw.extend(PART.pack(*center,*extent,*axes[0],*axes[1],*axes[2],*pivot,head,*texels))
    return bytes(raw)


def bake(boxes,image):
    return pack_parts(parts_from(boxes,image))


def image_for(assets,key):
    """Load only the specified visual PNG through the existing bounded reader."""
    path='assets/minecraft/textures/'+key+'.png'
    archives=getattr(assets,'archives',())
    if key.startswith('entity/'):
        # UVs are normalized to the client atlas. If both sources have the
        # same key, reject unrelated aspect ratios but allow integer HD scales.
        if any(custom and path in archive.members for archive,custom in archives):
            for archive,custom in archives:
                if custom or path not in archive.members:
                    continue
                from controller import skin_assets as skin
                try:
                    w,h,_=skin.png(archive.read(path))
                except (ValueError,zipfile.BadZipFile,zlib.error):
                    continue
                return assets.entity([key[7:]],(w,h))
        return assets.entity([key[7:]])
    from controller import skin_assets as skin
    for archive,custom in archives:
        if path not in archive.members:
            continue
        try:
            data=archive.read(path)
            w,h,rgba=skin.png(data)
            if h<w or h%w:
                continue
            if custom:
                assets.overrides.add(path)
            # Item and block sprites may be vertical animation strips.
            return w,w,rgba[:4*w*w],data
        except (ValueError,zipfile.BadZipFile,zlib.error):
            continue
    return None


def composite(base,overlay,opacity=255):
    """Apply same-UV details before sampling. Either atlas may be HD."""
    w,h,b,_=base
    u,v,t,_=overlay
    if w*v!=u*h:
        raise ValueError("overlay aspect ratio")
    result=bytearray(b)
    for y in range(h):
        row=((2*y+1)*v//(2*h))*u
        for x in range(w):
            i,j=4*(y*w+x),4*(row+(2*x+1)*u//(2*w))
            a=(t[j+3]*opacity+127)//255
            if not a:
                continue
            # PNG channels are straight alpha. Mixing with invisible black
            # before normalizing produces dark edges on sparse outer layers.
            top,bottom=255*a,(255-a)*b[i+3]
            both=top+bottom
            for k in range(3):
                result[i+k]=(top*t[j+k]+bottom*b[i+k]+both//2)//both
            result[i+3]=(both+127)//255
    return w,h,bytes(result),None


def panels(tile,center=(0.,.5,0.),size=1.,pivot=None):
    """First +Z face (pixels+320) is the upright billboard, U right and V down.

    Crossed geometry also works without a camera-facing path and is reused
    for fixed mushrooms. Mirror the reverse face only.
    """
    if not any(tile):
        return []
    back=[tile[8*y+7-x] for y in range(8) for x in range(8)]
    texels=[0]*256+back+tile
    parts=[]
    for angle in (math.pi/4,-math.pi/4):
        c,s=math.cos(angle),math.sin(angle)
        axes=((c,0.,s),(0.,1.,0.),(-s,0.,c))
        parts.append((center,(size/2,size/2,.0005),axes,pivot or (0.,0.,0.),int(pivot is not None),texels))
    return parts


def full_tile(image):
    return sample(image,(0.,0.),(1.,0.),(0.,1.))


def block_box(read,name):
    pumpkin=name=='snow_golem'
    keys=('pumpkin_side','pumpkin_top','carved_pumpkin') if pumpkin else ('tnt_side','tnt_top','tnt_bottom')
    images=[read('block/'+key) for key in keys]
    if not all(images):
        return []
    side,top,other=map(full_tile,images)
    texels=side*2+top*2+side+other if pumpkin else side*2+other+top+side*2
    if not any(texels):
        return []
    axes=((1.,0.,0.),(0.,1.,0.),(0.,0.,1.))
    if pumpkin:
        return [((0.,0.,0.),(.32,)*3,axes,(0.,-.25,0.),1,texels)]
    return [((0.,.5,0.),(.5,)*3,axes,(0.,0.,0.),0,texels)]
