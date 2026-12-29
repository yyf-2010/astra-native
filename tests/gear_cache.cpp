#include "preview_equipment.hpp"
#include "item_preview.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {
using Bytes=std::vector<uint8_t>;
using mc::GearPart;
using mc::equipment_layer;
using mc::equipment_part;
using mc::equipment_pixels;
using mc::icon_tag;

template<class T>
void append(Bytes& b,const T& value) {
    const auto* p=reinterpret_cast<const uint8_t*>(&value);
    b.insert(b.end(),p,p+sizeof(value));
}

struct Sample {
    struct Header {
        char magic[4]={'A','G','E','1'};
        uint16_t protocol=774, stride=24;
        uint32_t records=3, parts=2, colors=2, part_bytes=844, bytes=3*24+2*(8+844)+2*8;
        uint8_t registry[32]={
            0x23,0xcb,0x30,0x63,0x85,0xf4,0x16,0x3f,0x03,0x8a,0x14,0xef,0x67,0x8f,0x35,0x44,
            0x74,0xa6,0x84,0x34,0x52,0x01,0xf8,0x6a,0x15,0x14,0xed,0x2a,0x69,0x8e,0xee,0xc0};
        uint32_t crc=0;
    } header;
    static_assert(sizeof(Header)==64);
    mc::preview_gear::Entry entries[3]{};
    mc::preview_gear::Meta meta[2]={{0,2,GearPart::head,0},{2,0,GearPart::head,0}};
    mc::LayerPart parts[2]{};
    mc::preview_gear::Dye dyes[2]={{0,{0,0,0},{255,255,255}}, {2,{0,0,128},{127,127,127}}};

    Sample() {
        const float r=std::sqrt(.15f*.15f*3);
        entries[0]={954,0,1,5,0,r,r+.375f};
        entries[1]={icon_tag("leather",true),0,1,5,0,r,r+.375f};
        entries[2]={icon_tag("synthetic:helmet",true),1,1,5,0,r,r+.375f};
        if (entries[2].key<entries[1].key) std::swap(entries[1],entries[2]);
        for (auto& p:parts) {
            p.center=p.pivot={0,.875f,0};
            p.extent={.15f,.15f,.15f};
            p.axes[0]={1,0,0};
            p.axes[1]={0,1,0};
            p.axes[2]={0,0,1};
            p.head=1;
        }
        parts[0].pixels[0]=0xa328;
        parts[0].pixels[1]=0x07e0;
        parts[0].pixels[2]=0x001f;
        parts[1].pixels[0]=0x001f;
    }

    Bytes file() const {
        Bytes out;
        append(out,header);
        append(out,entries);
        append(out,meta);
        append(out,parts);
        append(out,dyes);
        const uint32_t crc=uint32_t(crc32(crc32(0,out.data(),60),out.data()+64,unsigned(out.size()-64)));
        std::memcpy(out.data()+60,&crc,4);
        return out;
    }
};

struct Temp {
    char path[40]="/tmp/astra-gear-test-XXXXXX";
    int fd=-1;
    astra::PreviewEquipment owner;
    Temp() {
        assert(mkdtemp(path));
        fd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
        assert(fd>=0);
    }
    ~Temp() {
        owner.release();
        unlinkat(fd,"equipment.age1",0);
        close(fd);
        rmdir(path);
    }
    unsigned load(const Bytes& bytes) {
        owner.release();
        int file=openat(fd,"equipment.age1",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
        assert(file>=0);
        assert(bytes.empty() || write(file,bytes.data(),bytes.size())==ssize_t(bytes.size()));
        close(file);
        return owner.load(fd);
    }
};

void synthetic() {
    Temp t;
    const auto data=Sample{}.file();
    assert(!equipment_layer(954,5).parts && !t.owner.load(t.fd));
    assert(t.load(data)==3);
    const auto base=equipment_layer(954,5);
    assert(base.count==1 && equipment_part(base.parts[0])==GearPart::head);
    assert(!equipment_layer(954,2).parts && !equipment_layer(954,-1).parts);
    assert(!equipment_layer(954,6).parts && !equipment_layer(954,261).parts);
    assert(!equipment_layer(0,5,954).parts);
    assert(base.parts==equipment_layer(0,5,icon_tag("minecraft:leather",true)).parts);
    assert(base.parts==equipment_layer(954,5,icon_tag("missing",true)).parts);
    const auto override=equipment_layer(954,5,icon_tag("synthetic:helmet",true));
    assert(override.count==1 && override.parts!=base.parts && override.parts->pixels[0]==31);
    const auto& helmet=base.parts[0];
    uint16_t red[384], black[384];
    assert(equipment_pixels(helmet,0,red)==helmet.pixels);
    assert(equipment_pixels(helmet,0xff000000,nullptr)==helmet.pixels);
    assert(equipment_pixels(helmet,0xffff0000,red)==red);
    assert(equipment_pixels(helmet,0xff000000,black)==black);
    assert(red[0]==0xf800 && red[1]==0x07e0 && red[2]==0x7810 && red[3]==0);
    assert(black[0]==1 && black[1]==0x07e0 && black[2]==16 && black[3]==0);
    assert(helmet.pixels[0]==0xa328);
    assert(equipment_pixels(*override.parts,0xffffffff,red)==override.parts->pixels);
    const auto detached=helmet;
    assert(equipment_pixels(detached,0xffffffff,red)==detached.pixels);
    astra::PreviewEquipment other;
    assert(!other.load(-1) && equipment_layer(954,5).parts==base.parts);
    assert(other.load(t.fd)==3);
    t.owner.release();
    assert(equipment_layer(954,5).parts);
    other.release();
    assert(!equipment_layer(954,5).parts);
    for (size_t offset:{0u,4u,8u,28u,60u,64u,143u,310u,1811u}) {
        auto changed=data;
        changed[offset]^=1;
        assert(!t.load(changed) && !mc::preview_gear::active);
    }
    for (size_t len:{size_t(0),size_t(63),data.size()-1})
        assert(!t.load(Bytes(data.begin(),data.begin()+len)));
    auto invalid=[&](auto change){
        Sample sample;
        change(sample);
        assert(!t.load(sample.file()) && !equipment_layer(954,5).parts);
    };
    invalid([](auto& s){s.header.registry[0]^=1;});
    invalid([](auto& s){s.header.records=UINT32_MAX;});
    invalid([](auto& s){s.header.parts=UINT32_MAX;});
    invalid([](auto& s){s.header.colors=UINT32_MAX;});
    invalid([](auto& s){s.entries[0].key=966;});
    invalid([](auto& s){s.entries[0].first=1;});
    invalid([](auto& s){s.entries[2].key=s.entries[1].key;});
    invalid([](auto& s){s.entries[1].first=UINT32_MAX;});
    invalid([](auto& s){s.entries[1].slot=3;});
    invalid([](auto& s){s.entries[0].count=0;});
    invalid([](auto& s){s.entries[0].radius=0;});
    invalid([](auto& s){s.parts[0].pivot.x=std::numeric_limits<float>::quiet_NaN();});
    invalid([](auto& s){s.parts[0].axes[1]=s.parts[0].axes[0];});
    invalid([](auto& s){s.parts[0].head=0;});
    invalid([](auto& s){s.meta[1].first=3;});
    invalid([](auto& s){s.meta[1].role=GearPart::left_arm;});
    invalid([](auto& s){s.dyes[1].texel=384;});
    invalid([](auto& s){s.dyes[1].texel=s.dyes[0].texel;});
    invalid([](auto& s){s.dyes[1].gain[2]=128;});
    assert(t.load(data)==3);
    assert(fchmodat(t.fd,"equipment.age1",0644,0)==0 && !t.owner.load(t.fd));
    assert(unlinkat(t.fd,"equipment.age1",0)==0);
    assert(symlinkat("absent",t.fd,"equipment.age1")==0 && !t.owner.load(t.fd));
    assert(!mc::preview_gear::active);
}

void complete_cache(const char* path) {
    astra::PreviewEquipment owner;
    const int fd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    assert(fd>=0);
    const unsigned count=owner.load(fd);
    close(fd);
    assert(count && mc::preview_gear::active);
    const auto& index=*mc::preview_gear::active;
    unsigned aliases=0, custom=0;
    uint16_t tile[384];
    for (unsigned i=0;i<count;++i) {
        const auto& e=index.entries[i];
        const bool hashed=e.key>>63;
        const auto layer=equipment_layer(hashed ? 0 : uint16_t(e.key),e.slot,hashed ? e.key : 0);
        assert(layer.parts==index.parts+e.first && layer.count==e.count);
        assert(layer.radius>0 && layer.vertical>0);
        for (unsigned j=0;j<layer.count;++j) {
            const auto& part=layer.parts[j];
            const auto role=equipment_part(part);
            assert(role==index.meta[e.first+j].role);
            assert(bool(part.head)==(role==GearPart::head));
            if (role==GearPart::left_arm || role==GearPart::left_leg || role==GearPart::left_wing)
                assert(part.center.x>0 && part.pivot.x>0);
            if (role==GearPart::right_arm || role==GearPart::right_leg || role==GearPart::right_wing)
                assert(part.center.x<0 && part.pivot.x<0);
            const auto* colored=equipment_pixels(part,0xff24ce78,tile);
            assert(std::any_of(colored,colored+384,[](uint16_t c){return c!=0;}));
        }
        if (hashed) ++custom;
        else ++aliases;
    }
    auto alias=[](uint16_t id,int slot,const char* name){
        const auto a=equipment_layer(id,slot);
        const auto b=equipment_layer(0,slot,icon_tag(name,true));
        assert(a.count && a.count==b.count && a.parts==b.parts);
        for (int s=2;s<=5;++s) if (s!=slot) assert(!equipment_layer(id,s).count);
    };
    alias(862,4,"elytra");
    alias(887,5,"minecraft:turtle_scute");
    constexpr const char* materials[]={"leather","copper","chainmail","iron","diamond","gold","netherite"};
    for (unsigned i=0;i<7;++i) for (unsigned n=0;n<4;++n)
        alias(uint16_t(954+4*i+n),5-int(n),materials[i]);
    assert(aliases==30);
    std::printf("AGE1 verified %u asset slots, %u item aliases, %u parts\n",custom,aliases,index.part_count);
}
} // namespace

int main(int argc,char** argv) {
    synthetic();
    if (argc==2) complete_cache(argv[1]);
    assert(!mc::preview_gear::active);
}
