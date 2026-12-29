"""Synthetic local skin conversion, native lookup and cache rejection tests."""
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile
import unittest
import zipfile
import zlib

from controller import skin_assets as skin
from tools import mob_variants as mv
from tools import model_layers as models
from tools.asset_cache import Assets, Sources

ROOT = Path(__file__).resolve().parents[1]
CLEAR = (0,0,0,0)
RED, GREEN, BLUE, WHITE = (255,0,0,255), (0,255,0,255), (0,0,255,255), (255,255,255,255)


def png(color=CLEAR, size=(64,64), patches=()):
    def chunk(key, body):
        return struct.pack('>I',len(body))+key+body+struct.pack('>I',zlib.crc32(key+body))
    w,h = size
    pix = bytearray(bytes(color)*w*h)
    for x,y,width,height,paint in patches:
        for j in range(y,y+height):
            offset = (w*j+x)*4
            pix[offset:offset+4*width] = bytes(paint)*width
    raw = b''.join(b'\x00'+pix[i:i+4*w] for i in range(0,len(pix),4*w))
    ihdr = struct.pack('>IIBBBBB',w,h,8,6,0,0,0)
    return b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',ihdr)+chunk(b'IDAT',zlib.compress(raw))+chunk(b'IEND',b'')


def registry():
    # Intentionally rearrange the numeric IDs. Filename order is not a registry.
    def table(items):
        return {'entries': {'minecraft:'+k: {'protocol_id': i} for k,i in items.items()}}
    return {'minecraft:villager_type': table({'plains':4,'snow':1}),
            'minecraft:villager_profession': table({'farmer':7,'none':0,'nitwit':11,'butcher':2})}


def cube(uv=(0,0,1,1), center=(0,0,0), radius=1, head=1):
    vertices = []
    for side in range(3):
        for direction in (-1,1):
            for u,v in ((0,0),(1,0),(1,1),(0,1)):
                p = [0,0,0]
                p[side] = direction
                p[(side+1)%3] = u*2-1
                p[(side+2)%3] = v*2-1
                xyz = tuple(x+radius*y for x,y in zip(center,p))
                vertices.extend((*xyz,uv[0]+u*uv[2],uv[1]+v*uv[3]))
    return models.BOX.pack(head,0,0,0,*vertices)


def model_data(keys):
    if not isinstance(keys,dict):
        keys = {key: [cube()] for key in keys}
    return b'ALB1'+b''.join(struct.pack('>H',len(k))+k.encode()+struct.pack('>H',len(parts))+
                           b''.join(parts) for k,parts in keys.items())


def checksum(data):
    return zlib.crc32(data[mv.HEADER.size:],zlib.crc32(data[:mv.HEADER.size-4]))


def corrupt(data, offset, fmt, value):
    changed = bytearray(data)
    struct.pack_into('<'+fmt,changed,offset,value)
    struct.pack_into('<I',changed,mv.HEADER.size-4,checksum(changed))
    return changed


def banks(data):
    h = mv.HEADER.unpack_from(data)
    start = mv.HEADER.size+mv.ENTRY.size*h[3]
    result = {}
    for row in mv.ENTRY.iter_unpack(data[mv.HEADER.size:start]):
        loc = start+row[-1]*mv.BANK_BYTES
        result[row[:-1]] = struct.unpack_from('<1536H',data,loc)
    return result


def layer_rows(data):
    h = mv.HEADER.unpack_from(data)
    start = mv.HEADER.size+h[3]*mv.LAYER_ENTRY.size
    body = (start+h[7]*2+15)&~15
    assert len(data)==body+h[4]*models.PART.size
    for e,v,n,_,first,order in mv.LAYER_ENTRY.iter_unpack(data[mv.HEADER.size:start]):
        offsets = (struct.unpack_from('<'+str(n)+'H',data,start+(order-1)*2) if order else range(n))
        yield (e,v), tuple(models.PART.unpack_from(data,body+(first+i)*models.PART.size)
                           for i in offsets)


class Fixtures:
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix='astra-mob-test-',dir='/tmp')
        self.addCleanup(work.cleanup)
        self.folder = Path(work.name)
        self.out = self.folder/'private'
        self.report = self.folder/'registries.json'
        self.report.write_text(json.dumps(registry()))

    def archive(self, entries, name='local.zip', folder='entity'):
        path = self.folder/name
        with zipfile.ZipFile(path,'w',compression=zipfile.ZIP_DEFLATED) as z:
            for key, data in entries.items():
                z.writestr('assets/minecraft/textures/'+folder+'/'+key+'.png',data)
        result = Assets(path)
        self.addCleanup(result.close)
        return result


class Conversion(Fixtures,unittest.TestCase):
    def test_p4_uv_orientation_and_alpha_before_rgb565(self):
        w, h = 64, 32
        rgba = tuple((i%256,i//8%256,i//4%256,255) for i in range(w*h))
        rgb = bytes(c for p in rgba for c in p[:3])
        parts = mv._layout((w,h,rgba),mv.CAT,True)
        self.assertEqual(mv._pack(parts),b''.join(
            skin.tiles(rgb,box,i==0,w) for i,box in enumerate(mv.CAT)))
        self.assertEqual(mv._blend(RED,(0,255,0,128)), (127,128,0,255))
        self.assertEqual(mv._blend(CLEAR,(1,2,3,192)), (1,2,3,192))
        with self.assertRaises(ValueError):
            mv._indices(w,h,(40,0,16,8,8),False)

    def test_biome_profession_hat_and_level_stay_on_their_own_entity(self):
        files = {}
        colors = (RED,GREEN,BLUE,WHITE,(255,255,0,255))
        for name, base in (('villager',RED),('zombie_villager',BLUE)):
            files[name+'/'+name] = png(base)
            files[name+'/type/plains'] = png()
            files[name+'/type/snow'] = png(patches=[(40,8,8,10,GREEN),(6,44,8,20,GREEN)])
            files[name+'/profession/farmer'] = png(patches=[(40,8,4,4,WHITE),(6,44,2,20,WHITE)])
            files[name+'/profession/butcher'] = png(patches=[(40,8,8,1,WHITE)])
            files[name+'/profession/nitwit'] = png(patches=[(6,44,8,20,WHITE)])
            for level, color in zip(mv.LEVELS,colors):
                files[name+'/profession_level/'+level] = png(patches=[(11,54,2,3,color)])
        summary = mv.build([self.archive(files)],self.report,self.out)
        data = (self.out/mv.FILENAME).read_bytes()
        self.assertEqual(mv.HEADER.unpack_from(data)[-1],checksum(data))
        self.assertEqual(summary['entries'],2*2*4*6)
        mapping = banks(data)
        front = 5*64
        badge = front+4*8+5
        for entity, base_color in ((139,0xf800),(153,31)):
            def get(job, level=0, biome=1):
                return mapping[entity,11,biome,job,level,0]
            self.assertEqual(get(0)[384+front+7],2016)
            self.assertEqual(get(7)[384+front+7],base_color)
            self.assertEqual(get(7)[384+front],65535)
            self.assertEqual(get(7)[front],65535)
            self.assertEqual(get(7)[front+7],2016)
            self.assertEqual(get(7,biome=4)[front+7],base_color)
            self.assertEqual([get(7,n)[badge] for n in range(6)],
                             [2016,63488,2016,31,65535,65504])
            for job in (0,11):
                self.assertEqual(get(job,5),get(job,0))
        # Only the normal snowy type declares a full hat in 1.21.11.
        self.assertEqual(mapping[139,11,1,2,0,0][384+front+8],63488)
        self.assertEqual(mapping[153,11,1,2,0,0][384+front+8],2016)

    def test_pack_priority_resolution_and_private_no_replace(self):
        jar = self.archive({'villager/villager':png(RED), 'villager/type/snow':png(BLUE),
                            'villager/profession/farmer':png(GREEN)}, 'base.jar')
        pack = self.archive({'villager/villager':b'broken', 'villager/type/snow':png(WHITE,(128,128)),
                             'villager/profession/farmer':png(BLUE,(64,32))})
        mv.build([(pack,True),(jar,False)],self.report,self.out)
        report = (self.out/mv.AUDIT).read_text()
        audit = json.loads(report)
        self.assertNotIn(str(self.folder),report)
        self.assertEqual(audit['sources'][0],{'used':1,'rejected':2})
        self.assertEqual(audit['pack_textures'],['entity/villager/type/snow'])
        self.assertEqual(audit['textures_used']['villager/type/snow']['scale'],2)
        data = (self.out/mv.FILENAME).read_bytes()
        mapping = banks(data)
        self.assertEqual(mapping[139,11,1,0,0,0][0],65535)
        self.assertEqual(mapping[139,11,4,0,0,0][0],63488)
        self.assertEqual(mapping[139,11,1,7,0,0][0],2016)
        for f in self.out.iterdir():
            self.assertEqual(stat.S_IMODE(f.stat().st_mode),0o600)
        with self.assertRaises(FileExistsError):
            mv.build([jar],self.report,self.out)
        self.assertEqual((self.out/mv.FILENAME).read_bytes(),data)
        (self.out/mv.FILENAME).unlink()
        with self.assertRaises(FileExistsError):
            mv.build([jar],self.report,self.out)
        self.assertFalse((self.out/mv.FILENAME).exists())
        self.assertEqual((self.out/mv.AUDIT).read_text(),report)

    def test_registry_and_missing_inputs(self):
        bad = registry()
        bad['minecraft:villager_type']['entries']['minecraft:snow']['protocol_id'] = 4
        with self.assertRaises(ValueError):
            mv.build([],bad,self.out)
        self.assertFalse(self.out.exists())
        for key,value in (('minecraft:villager_type',None), ('minecraft:entity_type',[]),
                          ('minecraft:entity_type',{'entries':{'minecraft:horse':{'protocol_id':65}}})):
            with self.assertRaises(ValueError):
                mv.build([],{**registry(),key:value},self.out)
        self.assertEqual(mv.build([],registry(),self.out)['entries'],0)
        self.assertFalse((self.out/mv.FILENAME).exists())
        self.assertTrue((self.out/mv.AUDIT).is_file())

    def test_writer_requires_a_private_real_directory(self):
        destination = self.folder/'directory'
        destination.mkdir(mode=0o700)
        self.out.symlink_to(destination,target_is_directory=True)
        with self.assertRaises(OSError):
            mv.build([],self.report,self.out)
        self.assertFalse(list(destination.iterdir()))
        self.out.unlink()
        destination.chmod(0o755)
        with self.assertRaises(ValueError):
            mv.build([],self.report,destination)
        self.assertFalse(list(destination.iterdir()))

    def test_sheep_pets_horse_and_shared_species(self):
        small = (64,32)
        entries = {'cat/tabby':png(BLUE,small),'cat/ocelot':png(RED,small),
                   'cat/cat_collar':png(size=small,patches=[(20,6,20,1,WHITE)]),
                   'wolf/wolf':png(RED,small),'wolf/wolf_angry':png(GREEN,small),
                   'wolf/wolf_tame':png(BLUE,small),
                   'wolf/wolf_collar':png(size=small,patches=[(21,7,30,1,WHITE)]),
                   'sheep/sheep':png(RED,small),'sheep/sheep_wool':png(WHITE,small),
                   'horse/horse_creamy':png(RED),
                   'horse/horse_markings_blackdots':png(patches=[(0,32,40,32,BLUE)]),
                   'spider/spider':png(RED,small),'spider/cave_spider':png(BLUE,small),
                   'spider_eyes':png(size=small,patches=[(40,12,8,8,GREEN)]),
                   'pig/temperate_pig':png(BLUE),'cow/temperate_cow':png(RED),
                   'chicken/temperate_chicken':png(GREEN,small)}
        mv.build([self.archive(entries)],self.report,self.out)
        by_key = banks((self.out/mv.FILENAME).read_bytes())
        def get(name, v):
            return by_key[(*mv.ENTITIES[name],0,0,0,v)]
        self.assertNotEqual(get('cat',10),get('ocelot',0))
        self.assertEqual(len({get('cat',10|0x4100|(i<<10)) for i in range(16)}),16)
        self.assertEqual(len({get('wolf',4|0x4100|(i<<10)) for i in range(16)}),16)
        self.assertEqual(get('wolf',4|0x200)[0],2016)
        self.assertEqual(len({get('sheep',i)[0] for i in range(16)}),16)
        self.assertEqual(get('sheep',19)[0],63488)
        self.assertEqual(get('sheep',3)[384+5*64],63488)
        self.assertEqual(get('horse',1)[0],63488)
        self.assertEqual(get('horse',0x401)[0],31)
        self.assertEqual(get('horse',0x401)[384],63488)
        self.assertNotEqual(get('spider',0),get('cave_spider',0))
        self.assertEqual(get('cave_spider',0)[384+5*64],2016)
        self.assertEqual([get(n,2)[0] for n in ('cow','pig','chicken')],[63488,31,2016])


NATIVE = r"""
#include "preview_variants.hpp"
#include <cassert>
#include <cstdlib>
#include <set>
#include <type_traits>
static_assert(!std::is_copy_constructible_v<astra::PreviewVariants>);
static_assert(mc::mob_variant_id(21,"mod:tabby")==0);
static_assert(mc::mob_variant_id(148,"minecraft:tabby")==0);
static_assert(mc::mob_variant_id(-1,"warm")==0);
template<class Model>
static unsigned part_index(const Model& layer,unsigned i) {
    if constexpr (requires { layer.order; }) return layer.order ? layer.order[i] : i;
    return i;
}
int main(int argc, char** argv) {
    assert(argc==4);
    const int root=open(argv[1],O_RDONLY|O_DIRECTORY);
    assert(root>=0);
    const unsigned expected=unsigned(std::atoi(argv[2]));
    const unsigned models=unsigned(std::atoi(argv[3]));
    astra::PreviewVariants cache;
    uint16_t marker=1;
    const auto missing=[&] {
        return mc::variant_texture(139,mc::villager,{},&marker)==&marker &&
               !mc::mob_variants::active && !mc::mob_variants::layers.entries;
    };
    assert(missing());
    for (int cycle=0;cycle<2;++cycle) {
        assert(cache.load(root)==expected+models);
        const auto* index=mc::mob_variants::active;
        assert(bool(index)==bool(expected));
        if (index) {
            assert(index->first[mc::mob_variants::entity_count]==expected);
            std::set<const uint16_t*> unique;
            for (unsigned i=0;i<expected;++i) {
                const auto e=index->at(i);
                const auto* p=mc::variant_texture(e.entity,e.animal,e.meta,&marker);
                assert(p==index->pixels+size_t(e.bank)*1536);
                assert(p[1535]==index->pixels[(size_t(e.bank)+1)*1536-1]);
                unique.insert(p);
            }
            assert(unique.size()==index->banks);
            assert(mc::variant_texture(139,mc::cat,{4,7,1,0},&marker)==&marker);
            assert(mc::variant_texture(139,mc::villager,{4,7,6,0},&marker)==&marker);
            assert(mc::variant_texture(-1,-1,{},&marker)==&marker);
            assert(mc::variant_texture(999,0,{},&marker)==&marker);
            assert(mc::variant_texture(21,mc::cat,{},&marker)==&marker);
            if (index->first[149]!=index->first[148]) {
                const auto* red=mc::variant_texture(148,mc::wolf,{0,0,0,0x7904},nullptr);
                assert(red && red==mc::variant_texture(148,mc::wolf,{0,0,0,0x104},nullptr));
                assert(red!=mc::variant_texture(148,mc::wolf,{0,0,0,0x4104},nullptr));
            }
        }
        const auto layers=mc::mob_variants::layers;
        assert(layers.count==models);
        mc::LayerPart base{};
        mc::EntityLayer fallback{&base,1,2,3};
        auto unknown=mc::variant_layer(93,{},fallback);
        assert(unknown.parts==&base && unknown.count==1 && unknown.radius==2 && unknown.vertical==3);
        for (unsigned i=0;i<models;++i) {
            const auto& e=layers.entries[i];
            const unsigned id=e.key>>16;
            mc::MobVariant m{};
            m.variant=uint16_t(e.key);
            if (id==96) m.variant*=257;
            if (id==139 || id==153) {
                const unsigned v=m.variant;
                m={uint16_t(v/90),uint16_t(v/6%15),uint16_t(v%6),0};
            }
            auto layer=mc::variant_layer(id,m,{});
            assert(layer.count && layer.radius>0 && layer.vertical>0);
            assert(layer.parts==e.model.parts && layer.count==e.model.count);
            for (unsigned j=0;j<layer.count;++j)
                assert(layer.parts[part_index(layer,j)].head<=1);
        }
        assert(!mc::variant_layer(136,{0,0,0,12},{}).parts);
        assert(!mc::variant_layer(55,{},{}).parts);
        assert(!mc::variant_layer(153,{7,0,0,0},{}).parts);
        assert(!mc::variant_layer(139,{1,1,6,0},{}).parts);
        assert(!mc::variant_layer(139,{0,15,0,0},{}).parts);
        assert(!mc::variant_layer(66,{0,0,0,7},{}).parts);
        assert(!mc::variant_layer(148,{0,0,0,0x100},{}).parts);
        assert(!mc::variant_layer(21,{0,0,0,0x800a},{}).parts);
        if (auto red=mc::variant_layer(148,{0,0,0,0x7904},{}); red.parts) {
            auto default_collar=mc::variant_layer(148,{0,0,0,0x104},{});
            assert(default_collar.parts && default_collar.count==red.count);
            for (unsigned j=0;j<red.count;++j)
                assert(red.parts+part_index(red,j)==default_collar.parts+part_index(default_collar,j));
        }
        assert(!mc::variant_layer(93,{},{}).parts && !mc::variant_layer(93,{0,0,0,52},{}).parts);
        if (mc::variant_layer(96,{},{}).parts) {
            auto normal=mc::variant_layer(96,{},{}).parts;
            assert(mc::variant_layer(96,{0,0,0,4},{}).parts==normal);
            assert(mc::variant_layer(96,{0,0,0,0x404},{}).parts!=normal);
        }
        assert(cache.load(root)==expected+models);
        assert(!cache.load(-1) && missing());
        cache.release();
        assert(missing());
    }
    close(root);
}
"""


@unittest.skipUnless(shutil.which('c++'),'requires a local C++20 compiler')
class Native(Fixtures,unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory(prefix='astra-variant-native-',dir='/tmp')
        cls.addClassCleanup(work.cleanup)
        cls.exe = Path(work.name)/'variants'
        source = NATIVE
        for name, variants in mv.DYNAMIC.items():
            entity = (mv.ENTITIES[name][0] if name in mv.ENTITIES else mv.LAYER_IDS[name])
            for i, resource in enumerate(variants,1):
                for prefix in ('minecraft:', ''):
                    source += f'static_assert(mc::mob_variant_id({entity},"{prefix}{resource}")=={i});\n'
        subprocess.run(['c++','-std=c++20','-Wall','-Wextra','-Wpedantic','-Werror',
                        '-DASTRA_FRAME_WIDTH=240','-DASTRA_RENDER_SCALE=4',
                        '-I'+str(ROOT/'client'),'-I'+str(ROOT/'vendor/native-client/src'),
                        '-x','c++','-','-lz','-o',str(cls.exe)],
                       input=source, text=True, check=True, timeout=60, cwd=work.name,
                       env={**os.environ,'TMPDIR':work.name,'CLANG_MODULE_CACHE_PATH':work.name+'/modules'})

    def check(self, faces=0, meshes=0):
        subprocess.run([str(self.exe),str(self.out),str(faces),str(meshes)], check=True,
                       timeout=8, cwd=self.folder)

    def fixture(self):
        src = self.archive({'villager/villager':png(RED), 'zombie_villager/zombie_villager':png(BLUE),
                            'wolf/wolf_tame':png(GREEN,(64,32)),
                            'wolf/wolf_collar':png(size=(64,32),patches=[(21,7,30,1,WHITE)]),
                            'frog/warm_frog':png(BLUE,(48,48))})
        count = mv.build([src], self.report,self.out)['entries']
        rows = mv.build_layers(model_data(['frog']),Sources([(src,False)]),self.out)
        self.assertEqual(rows['entries'],1)
        return count

    def test_all_layer_variants_and_immutable_lifecycle(self):
        keys = {row[2] for row in mv._mesh_assets()}
        keys.update(('tropical_fish_small','tropical_fish_large','horse','creeper#armor',
                     'llama#decor','cat','cat#collar','wolf','sheep','sheep#wool'))
        images = {path:png(WHITE,size) for _,_,_,path,size in mv._mesh_assets()}
        images['creeper/creeper_armor'] = png(BLUE,(64,32))
        images['equipment/llama_body/trader_llama'] = png(GREEN,(128,64))
        for severity in mv.CRACKS[1:]:
            images['iron_golem/iron_golem_crackiness_'+severity] = png(RED,(128,128))
        for prefix in mv.OXIDATION:
            images['copper_golem/'+prefix+'copper_golem_eyes'] = png(BLUE)
        for coat in mv.HORSE_COATS:
            images['horse/horse_'+coat] = png(GREEN)
        for mark in mv.HORSE_MARKS:
            images['horse/horse_markings_'+mark] = png(RED)
        for shape in ('a','b'):
            name = 'fish/tropical_'+shape
            images[name] = png(WHITE,(32,32))
            for i in range(6):
                images[name+'_pattern_'+str(i+1)] = png(size=(32,32),patches=[(i*3,0,12,32,WHITE)])
        raw = model_data(sorted(keys))
        result = mv.build_layers(raw,Sources([(self.archive(images),False)]),self.out)
        audit = json.loads((self.out/mv.LAYER_AUDIT).read_bytes())
        self.assertEqual(audit['missing_meshes'],[])
        self.assertEqual(audit['by_entity']['tropical_fish'],3072)
        self.assertEqual(result['entries'],3199)
        self.assertEqual(audit['by_entity']['horse'],35)
        self.assertEqual(audit['by_entity']['iron_golem'],4)
        data = (self.out/mv.LAYER_FILE).read_bytes()
        h = mv.HEADER.unpack_from(data)
        self.assertEqual(h[-1],checksum(data))
        fish = {}
        for (entity,v),parts in layer_rows(data):
            if entity==136:
                fish[v] = parts[0][19:]
            if entity==28:
                self.assertTrue(all(p==31 for p in parts[0][19:]))
            if entity==70:
                self.assertTrue(all(p==(63488 if v else 65535) for p in parts[0][19:]))
            if entity==32:
                self.assertEqual(len(parts),v+1)
                if v:
                    self.assertEqual(set(parts[1][19:]),{0,31})
            if entity in (78,134):
                self.assertEqual(len(parts),2 if entity==134 else 1)
                self.assertTrue(all(p==(2016 if entity==134 else 65535) for p in parts[-1][19:]))
        self.assertLess(result['stored_parts'],result['parts'])
        self.assertNotEqual(fish[0],fish[1<<4])
        self.assertNotEqual(fish[0],fish[1<<8])
        self.assertNotEqual(fish[1<<8],fish[(1<<8)|2])
        self.check(0,result['entries'])


    def test_invalid_face_bank_rejected_without_losing_other_mesh(self):
        count = self.fixture()
        self.check(count,1)
        path = self.out/mv.FILENAME
        data = path.read_bytes()
        header = mv.HEADER.unpack_from(data)
        r = mv.HEADER.size
        first = data[r:r+mv.ENTRY.size]
        offsets = {e[0]: r+i*mv.ENTRY.size for i,e in enumerate(
            mv.ENTRY.iter_unpack(data[r:r+count*mv.ENTRY.size]))}
        cases = [
            data[:-1], data+b'\0', data[:-1]+bytes([data[-1]^1]),
            corrupt(data,0,'4s',b'BAD1'), corrupt(data,4,'H',773),
            corrupt(data,6,'H',12), corrupt(data,8,'I',4097), corrupt(data,12,'I',0),
            corrupt(data,16,'I',4096), corrupt(data,20,'I',1), corrupt(data,24,'I',1),
            corrupt(data,r,'H',65535), corrupt(data,r+2,'H',5),
            corrupt(data,r+4,'H',7), corrupt(data,r+6,'H',15), corrupt(data,r+8,'H',6),
            corrupt(data,r+10,'H',1), corrupt(data,r+12,'I',header[4]),
            corrupt(data,r+12,'I',1), corrupt(data,r+mv.ENTRY.size,'16s',first),
            corrupt(data,offsets[148]+10,'H',0), corrupt(data,offsets[153]+12,'I',0)]
        for i,bad in enumerate(cases):
            with self.subTest(case=i):
                path.write_bytes(bad)
                self.check(0,1)
        path.write_bytes(data)
        self.check(count,1)

    def test_invalid_mesh_and_nonfinite_geometry_are_isolated(self):
        count = self.fixture()
        path = self.out/mv.LAYER_FILE
        data = path.read_bytes()
        r = mv.HEADER.size
        part = r+mv.LAYER_ENTRY.size
        cases = [
            data[:-1], data[:-1]+bytes([data[-1]^1]),
            corrupt(data,r,'H',140), corrupt(data,r+2,'H',0), corrupt(data,r+4,'H',0),
            corrupt(data,r+4,'H',97), corrupt(data,r+6,'H',1), corrupt(data,r+8,'I',1),
            corrupt(data,r+12,'I',1), corrupt(data,part,'f',float('nan')),
            corrupt(data,part+12,'f',-1), corrupt(data,part+24,'f',10),
            corrupt(data,part+60,'f',float('inf')), corrupt(data,part+72,'I',2)]
        for i,bad in enumerate(cases):
            with self.subTest(case=i):
                path.write_bytes(bad)
                self.check(count,0)
        path.write_bytes(data)
        self.check(count,1)

    def test_private_directory_regular_file_and_links(self):
        count = self.fixture()
        path = self.out/mv.FILENAME
        alias = self.out/'alias'
        self.out.chmod(0o755)
        self.check()
        self.out.chmod(0o700)
        path.chmod(0o644)
        self.check(0,1)
        path.chmod(0o400)
        self.check(count,1)
        os.link(path,alias)
        self.check(0,1)
        alias.unlink()
        path.rename(alias)
        path.symlink_to(alias)
        self.check(0,1)
        path.unlink()
        os.mkfifo(path,0o600)
        self.check(0,1)
        path.unlink()
        alias.rename(path)
        self.check(count,1)

    def test_three_dimensional_villager_roles_hats_and_badges(self):
        def panel(x,y,w,h,i,head=False):
            return cube((x/64,y/64,w/64,h/64),(0,i/8,0),.1,int(head))
        # Separate head, protruding nose, three arm sections, robe, hat, brim.
        boxes = [panel(22,26,8,12,0), panel(8,8,8,10,1,True), panel(26,2,2,4,2,True)]
        boxes += [panel(48,26,4,4,i) for i in range(3,6)]
        boxes += [panel(6,44,8,20,6), panel(40,8,8,10,7,True), panel(31,48,16,16,8,True)]
        names = ('villager','zombie_villager')
        images = {}
        for prefix,skin_color in zip(names,(RED,BLUE)):
            images[prefix+'/'+prefix] = png(patches=[
                (22,26,8,12,skin_color),(8,8,8,10,skin_color),
                (26,2,2,4,GREEN),(48,26,4,4,skin_color)])
            for i,biome in enumerate(mv.TYPES):
                images[prefix+'/type/'+biome] = png(patches=[
                    (40,8,8,10,GREEN),(6,44,8,20,(0,8+16*i,8,255))])
            for i,role in enumerate(mv.PROFESSIONS[1:],1):
                patches = [(6,44,8,8,(16*i,0,128,255))]
                if role=='farmer':
                    patches += [(40,8,8,10,WHITE),(31,48,16,16,WHITE)]
                images[prefix+'/profession/'+role] = png(patches=patches)
            for i,badge in enumerate(mv.LEVELS,1):
                images[prefix+'/profession_level/'+badge] = png(patches=[
                    (6,54,3,4,(32*i,32*i,0,255))])

        def table(names):
            return {'entries': {'minecraft:'+n: {'protocol_id':i} for i,n in enumerate(names)}}
        jobs = list(mv.PROFESSIONS)
        jobs[5],jobs[9] = jobs[9],jobs[5]
        report = {'minecraft:villager_type':table(mv.TYPES),
                  'minecraft:villager_profession':table(jobs)}
        raw = model_data({name:boxes for name in names})
        summary = mv.build_layers(raw,Sources([(self.archive(images),False)]),self.out,report)
        self.assertEqual(summary['entries'],1260)
        audit = json.loads((self.out/mv.LAYER_AUDIT).read_bytes())
        for name in names:
            details = audit['villager_mesh_materials'][name]
            self.assertEqual(details['distinct_professions_by_level'],dict.fromkeys(mv.TYPES,[15]*6))
            self.assertEqual(details['incomplete_badge_sets'],[])
            self.assertEqual(details['unexpected_badges'],[])
        self.assertLess(summary['stored_parts'],summary['parts']//4)
        faces = {}
        for (entity,v),parts in layer_rows((self.out/mv.LAYER_FILE).read_bytes()):
            biome,job,level = v//90,v//6%15,v%6
            self.assertTrue(all(p[19]==(63488 if entity==139 else 31) for p in
                                (parts[0],parts[1],*parts[3:6])))
            self.assertEqual(parts[2][19],2016)
            self.assertEqual(parts[2][18],1)
            self.assertEqual(len(parts)==9,jobs[job]=='farmer')
            if jobs[job]=='farmer':
                self.assertEqual(parts[7][19:]+parts[8][19:],(65535,)*768)
            faces[entity,biome,job,level] = parts[6][19:83]
        for entity in (139,153):
            for biome in range(7):
                for level in range(6):
                    self.assertEqual(len({faces[entity,biome,j,level] for j in range(15)}),15)
                for job in range(15):
                    expected = 1 if jobs[job] in ('none','nitwit') else 6
                    self.assertEqual(len({faces[entity,biome,job,l] for l in range(6)}),expected)
        self.check(0,1260)

    def test_horse_neck_and_body_never_sample_empty_atlas_space(self):
        # The native fallback needs 10 high x 22 deep. The complete Java
        # model has a separate neck texture, here green against a red hide.
        base = png(patches=[(22,32,20,22,RED),(0,54,64,10,RED),(0,0,4,12,GREEN)])
        spot = png(patches=[(0,54,64,10,(0,0,255,128)),(32,0,8,8,WHITE)])
        src = self.archive({'horse/horse_white':base,'horse/horse_markings_white':spot})
        count = mv.build([src],self.report,self.out)['entries']
        rows = banks((self.out/mv.FILENAME).read_bytes())
        self.assertEqual(rows[66,4,0,0,0,0][:384],(63488,)*384)
        self.assertNotIn(0,rows[66,4,0,0,0,256][:384])
        raw = model_data({'horse':[
            cube((0,54/64,1,10/64),head=0),
            cube((0,0,4/64,12/64),(0,1,0),.35),
            cube((32/64,0,8/64,8/64),(0,-1,0),.35)]})
        summary = mv.build_layers(raw,Sources([(src,False)]),self.out)
        blob = (self.out/mv.LAYER_FILE).read_bytes()
        self.assertEqual((summary['entries'],summary['parts'],summary['stored_parts']),(2,4,3))
        for (entity,v),parts in layer_rows(blob):
            self.assertEqual((entity,len(parts)),(66,2))
            self.assertEqual(parts[0][19:],(0x7810 if v else 63488,)*384)
            self.assertEqual(parts[1][19:],(2016,)*384)
        self.check(count,2)

    def test_pooled_part_ranges_reference_order_and_alignment(self):
        src = self.archive({'horse/horse_white':png(RED),'horse/horse_creamy':png(BLUE)})
        raw = model_data({'horse':[cube(),cube(),cube()]})
        result = mv.build_layers(raw,Sources([(src,False)]),self.out)
        self.assertEqual((result['parts'],result['stored_parts'],result['order_words']),(6,2,6))
        path = self.out/mv.LAYER_FILE
        data = path.read_bytes()
        r = mv.HEADER.size
        words = r+2*mv.LAYER_ENTRY.size
        self.assertEqual(struct.unpack_from('<6H',data,words),(0,0,0,1,1,1))
        self.check(0,2)
        cases = [
            corrupt(data,8,'I',8193), corrupt(data,12,'I',49153),
            corrupt(data,20,'I',0), corrupt(data,20,'I',2), corrupt(data,24,'I',49153),
            corrupt(data,24,'I',5), corrupt(data,24,'I',7),
            corrupt(data,r+12,'I',0), corrupt(data,r+16+8,'I',1),
            corrupt(data,r+16+12,'I',1), corrupt(data,r+16+12,'I',5),
            corrupt(data,words,'H',1), corrupt(data,words+6,'H',2),
            corrupt(data,words+6,'6s',b'\0'*6), corrupt(data,words+12,'H',1)]
        for i,bad in enumerate(cases):
            with self.subTest(case=i):
                path.write_bytes(bad)
                self.check()
        path.write_bytes(data)
        self.check(0,2)

    def test_collar_wool_and_custom_mask_priority(self):
        small = (64,32)
        entries = {'cat/tabby':png(BLUE,small),
                   'cat/cat_collar':png(size=small,patches=[(20,6,16,1,WHITE)]),
                   'wolf/wolf':png(RED,small),'wolf/wolf_tame':png(GREEN,small),
                   'wolf/wolf_angry':png(BLUE,small),
                   'wolf/wolf_collar':png(size=small,patches=[(21,7,30,1,WHITE)]),
                   'sheep/sheep':png(RED,small),'sheep/sheep_wool':png(WHITE,small),
                   'sheep/sheep_wool_undercoat':png(WHITE,small),
                   'horse/horse_white':png(GREEN), 'horse/horse_markings_white':png(RED)}
        base = self.archive(entries,'base.zip')
        pack = self.archive({'horse/horse_white':png(CLEAR),
                             'horse/horse_markings_white':png(CLEAR)},'pack.zip')
        assets = Sources([(pack,True),(base,False)])
        # A previous pass picked this path. It must not leak into the
        # variant audit after the transparent override is rejected.
        assets.overrides.add('assets/minecraft/textures/entity/horse/horse_white.png')
        faces = mv.build(assets.archives,self.report,self.out)
        native = banks((self.out/mv.FILENAME).read_bytes())
        self.assertEqual(faces['rejected'],1)
        self.assertEqual(native[66,4,0,0,0,0],native[66,4,0,0,0,256])
        self.assertEqual(native[66,4,0,0,0,0][0],2016)
        raw = model_data({'cat':[cube()],'cat#collar':[cube((20/64,6/32,16/64,16/32))],
                          'wolf':[cube((21/64,7/32,12/64,6/32))],
                          'sheep':[cube()],'sheep#wool':[cube(radius=1.01)],'horse':[cube()]})
        summary = mv.build_layers(raw,assets,self.out,self.report)
        self.assertEqual(summary['rejected'],1)
        self.assertIn('assets/minecraft/textures/entity/horse/horse_markings_white.png',assets.overrides)
        for filename in (mv.AUDIT,mv.LAYER_AUDIT):
            report = json.loads((self.out/filename).read_bytes())
            self.assertEqual(report['pack_textures'],['entity/horse/horse_markings_white'])
        mesh = dict(layer_rows((self.out/mv.LAYER_FILE).read_bytes()))
        self.assertEqual(mesh[66,0],mesh[66,256])
        self.assertEqual(set(mesh[66,0][0][19:]),{2016})
        for animal,coat in ((21,10),(148,4)):
            dyed = [mesh[animal,coat|0x4100|(i<<10)][-1][19:] for i in range(16)]
            self.assertEqual(len(set(dyed)),16)
        self.assertEqual(len({mesh[111,v] for v in range(32)}),32)
        self.assertEqual(len(mesh[111,0]),2)
        self.assertEqual(len(mesh[111,16]),1)
        self.check(faces['entries'],summary['entries'])

    def test_paintings_use_registry_order_real_dimensions_and_front_uv(self):
        images = {name:png(RED,(w*16,h*16)) for name,(w,h) in mv.PAINTINGS.items()}
        images['back'] = png(BLUE,(16,16))
        # A landscape cannot be cropped to a square. A tall painting cannot
        # be mistaken for two frames of a block animation either.
        images['graham'] = png(RED,(16,32),[(0,16,16,16,GREEN)])
        fallback = self.archive(images,'client.zip','painting')
        pack = self.archive({
            'courbet':png(RED,(64,32),[(16,0,16,32,WHITE),(32,0,32,32,GREEN)]),
            'graham':png(WHITE,(16,16)), 'alban':png(CLEAR,(16,16)),
        },'overrides.zip','painting')
        assets = Sources([(pack,True),(fallback,False)])
        result = mv.build_layers(b'ALB1',assets,self.out)
        self.assertEqual((result['entries'],result['parts'],result['textures']),(51,321,52))
        report = json.loads((self.out/mv.LAYER_AUDIT).read_bytes())
        self.assertEqual(report['pack_textures'],['painting/courbet'])
        self.assertEqual(report['rejected_textures'],['painting/alban','painting/graham'])
        data = (self.out/mv.LAYER_FILE).read_bytes()
        start = mv.HEADER.size+mv.LAYER_ENTRY.size*result['entries']
        panels = {}
        for e,v,n,_,offset,_ in mv.LAYER_ENTRY.iter_unpack(data[mv.HEADER.size:start]):
            self.assertEqual(e,93)
            key = mv.DYNAMIC['painting'][v-1]
            w,h = mv.PAINTINGS[key]
            self.assertEqual(n,w*h)
            panels[key] = []
            for p in range(n):
                part = models.PART.unpack_from(data,start+(offset+p)*models.PART.size)
                x,y = p%w,p//w
                self.assertEqual(part[:6],(x*2+1-w,h-1-y*2,0,1,1,.0625))
                self.assertEqual(part[-128:-64],(31,)*64)
                panels[key].append(part[-64:])
        self.assertEqual(panels['courbet'][0][:8],(0xf800,)*4+(0xffff,)*4)
        self.assertEqual(panels['courbet'][1],(0x7e0,)*64)
        self.assertEqual(panels['graham'],[(0xf800,)*64,(0x7e0,)*64])
        self.assertEqual(panels['alban'],[(0xf800,)*64])
        self.check(0,51)


if __name__=='__main__':
    unittest.main()
