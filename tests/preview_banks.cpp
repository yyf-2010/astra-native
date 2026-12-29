// Synthetic protocol-774 metadata and single-color records. Build with client/
// on the include path and astra_protocol's render definitions and zlib.
#include "preview_skins.hpp"
#include "hotbar.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
using Bytes=std::vector<uint8_t>;
using Skins=astra::PreviewSkins;
using Atlas=mc::BlockAtlas;
namespace fs=std::filesystem;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"preview_banks.cpp:%d: %s\n",__LINE__,#x); \
    std::abort(); } } while (false)

template<class T> void put(Bytes& dst,const T& data) {
    const auto* p=reinterpret_cast<const uint8_t*>(&data);
    dst.insert(dst.end(),p,p+sizeof(T));
}
uint32_t crc(const Bytes& data,uint32_t initial=0) {
    return uint32_t(crc32(initial,data.data(),uInt(data.size())));
}
Bytes record(const char* magic,uint16_t stride,std::initializer_list<uint32_t> fields,
             const Bytes& payload,bool include_header=false) {
    Bytes out(magic,magic+4);
    put(out,uint16_t(774));
    put(out,stride);
    for (auto value:fields) put(out,value);
    put(out,crc(payload,include_header ? crc(out) : 0));
    out.insert(out.end(),payload.begin(),payload.end());
    return out;
}
void write_file(const fs::path& path,const Bytes& data,mode_t mode=0600) {
    auto temp=path;
    temp+=".new";
    std::ofstream stream(temp,std::ios::binary);
    stream.write(reinterpret_cast<const char*>(data.data()),std::streamsize(data.size()));
    stream.close();
    CHECK(stream && chmod(temp.c_str(),mode)==0);
    fs::rename(temp,path); // No writes through existing mappings or links.
}
void directory(const fs::path& path) {
    CHECK(fs::create_directory(path) && chmod(path.c_str(),0700)==0);
}
const std::string id="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
struct Temp {
    fs::path root,banks,base,delta;
    Temp() {
        const auto workspace=fs::absolute(__FILE__).parent_path().parent_path()/"build"/"previewbanks28";
        fs::create_directories(workspace);
        auto path=(workspace/"root-XXXXXX").string();
        CHECK(mkdtemp(path.data()) && setenv("ASTRA_PACK_DIR",path.c_str(),1)==0);
        root=path;
        banks=root/"BANK1";
        base=banks/"base";
        delta=banks/id;
        directory(banks);
        directory(base);
        directory(delta);
    }
    ~Temp() { fs::remove_all(root); }
};

mc::LayerPart part(uint16_t color) {
    mc::LayerPart p{};
    p.center=p.pivot={0,.5f,0};
    p.extent={.125f,.125f,.125f};
    p.axes[0].x=p.axes[1].y=p.axes[2].z=1;
    p.head=1;
    p.pixels[0]=color;
    return p;
}
Bytes equipment(uint16_t color) {
    using namespace mc::preview_gear;
    const float r=std::sqrt(3*.125f*.125f);
    Bytes payload;
    put(payload,Entry{mc::icon_tag("test",true),0,1,5,0,r,r});
    put(payload,Meta{0,0,mc::GearPart::head,0});
    put(payload,part(color));
    // Fixed registry identifier of the protocol-774 AGE1 format.
    return record("AGE1",sizeof(Entry),{1,1,0,sizeof(mc::LayerPart),uint32_t(payload.size()),
                  0x6330cb23,0x3f16f485,0xef148a03,0x44358f67,0x3484a674,0x6af80152,0x2aed1415,0xc0ee8e69},
                  payload,true);
}
Bytes animation(uint16_t color,uint32_t owner) {
    Bytes data;
    put(data,0u); put(data,0u); put(data,uint16_t(2)); put(data,uint16_t(0)); put(data,2u);
    put(data,1u); put(data,0u); put(data,2u); put(data,1u);
    Atlas::Texture frame{};
    frame.alpha[0]=255;
    frame.pixels[0]=color;
    put(data,frame);
    ++frame.pixels[0];
    put(data,frame);
    return record("ABA1",16,{owner,1,1,2,2},data,true);
}
Bytes atlas(uint16_t color,uint32_t& checksum,unsigned count=1) {
    Bytes data;
    put(data,Atlas::State{0,0,2});
    for (unsigned i=0;i<count;++i) put(data,Atlas::State{0,1,1});
    put(data,uint16_t(0));
    put(data,Atlas::Model{0,0,1,0});
    put(data,Atlas::Quad{});
    Atlas::Texture tile{};
    tile.pixels[0]=color;
    tile.alpha[0]=255;
    put(data,tile);
    checksum=crc(data);
    return record("ABQ1",16,{count+1,1,1,1,1,uint32_t(data.size())},data);
}
constexpr const char* names[]{"icons.ai1","icons.hd1","objects.abq","icons.aba","objects.aba",
                              "blocks.abq","blocks.aba","equipment.age1","variants.amv1"};
struct Set {
    std::array<Bytes,9> files;
    explicit Set(uint16_t color) {
        mc::IconEntry icon{};
        icon.key=1;
        icon.tile.texels[0]=color;
        Bytes entries;
        put(entries,icon);
        const auto owner=crc(entries);
        files[0]=record("AIC1",1,{},entries);
        Bytes hd(514);
        std::memcpy(hd.data()+2,&color,2);
        files[1]=record("AHD1",1,{owner},hd);
        uint32_t geometry=0;
        files[5]=atlas(color,geometry);
        Bytes objects;
        put(objects,0u);
        put(objects,mc::ObjectAtlas::Profile{});
        objects.insert(objects.end(),files[5].begin(),files[5].end());
        files[2]=record("AOB1",sizeof(mc::ObjectAtlas::Profile),{owner,1,1},objects);
        files[3]=animation(color,owner);
        files[4]=files[6]=animation(color,geometry);
        files[7]=equipment(color);
        Bytes faces;
        put(faces,mc::mob_variants::Entry{30,mc::cow,{0,0,0,1},0});
        put(faces,color);
        faces.resize(16+3072);
        files[8]=record("AMV1",16,{1,1,3072,0,0},faces,true);
    }
    void save(const fs::path& dir,mode_t mode=0600) const {
        for (size_t i=0;i<files.size();++i) write_file(dir/names[i],files[i],mode);
    }
};

Bytes actor_index() {
    using mc::live::block_actor_hash;
    using Row=std::pair<uint64_t,uint16_t>;
    Bytes records;
    auto append=[&](std::vector<Row>& rows) {
        std::sort(rows.begin(),rows.end());
        for (auto [key,id]:rows) { put(records,key); put(records,id); }
    };
    std::vector<Row> entities{{block_actor_hash("minecraft:acacia_boat"),0},
                              {block_actor_hash("minecraft:zombie"),150}};
    for (uint16_t n=1;n<=156;++n)
        if (n!=150 && n!=155) entities.emplace_back(n,n);
    append(entities);
    std::vector<Row> states{{block_actor_hash("minecraft:air"),0},{block_actor_hash("minecraft:stone"),1},
                            {block_actor_hash("minecraft:oak_log[axis=y]"),137},
                            {block_actor_hash("minecraft:oak_stairs"),3717}};
    for (unsigned n=1;n<=30444;++n) states.emplace_back(n,0);
    append(states);
    return record("AAI1",10,{156,30448,uint32_t(records.size())},records,true);
}
void statics(const fs::path& root,uint16_t color) {
    Bytes layers;
    put(layers,uint16_t(30)); put(layers,uint16_t(1)); put(layers,part(color));
    write_file(root/"layers.al1",record("ALY1",1,{},layers));
    Bytes mesh;
    const uint16_t descriptor[]{30,1,1,0,0,0,0,0};
    put(mesh,descriptor);
    put(mesh,part(color));
    write_file(root/"variants.avl1",record("AVL1",16,{1,1,sizeof(mc::LayerPart),0,0},mesh,true));
    write_file(root/"actors.aid",actor_index());
    directory(root/"MOB1");
    Bytes pixels(3072),mob;
    std::memcpy(pixels.data(),&color,2);
    put(mob,1u); put(mob,crc(pixels));
    mob.insert(mob.end(),pixels.begin(),pixels.end());
    write_file(root/"MOB1"/"0A.565",mob);
}
const mc::PlayerSkin* player(Skins& skins,uint64_t key,uint16_t color) {
    Bytes disk(Skins::player_bytes);
    std::memcpy(disk.data(),&key,sizeof(key));
    disk[8]=1;
    std::memcpy(disk.data()+13,&color,2);
    const uint32_t sum=crc32(0,disk.data()+13,uInt(disk.size()-13));
    std::memcpy(disk.data()+9,&sum,4);
    CHECK(skins.player(disk.data(),disk.size()));
    auto* current=mc::player_skin(key);
    CHECK(current && current->slim && current->pixels[0]==color);
    return current;
}

void bar_tiles(uint16_t color) {
    mc::Inventory inv;
    inv.reset();
    for (uint8_t i=0;i<10;++i) {
        const uint8_t slot[]={0x6a,uint8_t(i<9 ? i : 40),3,1,0,0};
        CHECK(inv.ingest(slot,sizeof slot));
    }
    astra::Hotbar bar;
    mc::live::View v{};
    auto capture=[&] {
        bar.begin(true);
        CHECK(bar.capture(inv,v,true));
        return bar.size();
    };
    CHECK(capture()==5216);
    for (int i=0;i<10;++i) {
        CHECK(bar.data()[16+8*i+7]==16);
        uint16_t texel;
        std::memcpy(&texel,bar.data()+96+i*512,2);
        CHECK(texel==color);
    }
    CHECK(!capture());
    v.air=22;
    CHECK(capture()==5216 && bar.data()[14]==22);
    CHECK(!capture());
    bar.begin(true); // map covers the world
    CHECK(bar.size()==4 && bar.data()[1]==0);
    CHECK(capture()==5216);
    bar.invalidate();
    CHECK(capture()==5216);
    bar.begin(false);
    CHECK(!bar.capture(inv,v,true));
    CHECK(capture()==5216);
}
void items(uint16_t color,bool objects=true,bool animation=true) {
    CHECK(mc::item_tile(1) && mc::item_tile(1)->texels[0]==color && mc::preview_icon_count==1);
    CHECK(mc::preview_hd_indices && !mc::preview_hd_indices[0] && mc::preview_hd_tiles[0]==color);
    bar_tiles(color);
    CHECK(bool(mc::preview_objects.geometry)==objects);
    CHECK(bool(mc::preview_objects.bounds)==objects);
    if (objects) {
        CHECK(mc::preview_objects.pose(1,0));
        CHECK(mc::preview_objects.geometry->tiles[0].pixels[0]==color);
    }
    CHECK(bool(mc::icon_motion)==animation && bool(mc::object_motion)==(animation && objects));
    if (animation) {
        CHECK(mc::icon_motion->sample(0)->pixels[0]==color);
        if (objects) CHECK(mc::moving_object(0)->pixels[0]==color);
    }
}
void blocks(uint16_t color,bool animation=true) {
    CHECK(mc::block_sprite(1) && mc::block_sprite(1)[0]==color);
    CHECK(bool(mc::preview_motion)==animation);
    if (animation) CHECK(mc::moving_tile(0)->pixels[0]==color);
}
void gear_faces(uint16_t gear,uint16_t faces) {
    const auto layer=mc::equipment_layer(0,5,mc::icon_tag("test",true));
    CHECK(layer.parts && layer.count==1 && layer.parts->pixels[0]==gear);
    const auto* pixels=mc::variant_texture(30,mc::cow,{0,0,0,1},nullptr);
    CHECK(pixels && pixels[0]==faces);
}
void empty_dynamic() {
    CHECK(!mc::preview_icons && !mc::item_tiles && !mc::preview_icon_count);
    CHECK(!mc::preview_hd_indices && !mc::preview_hd_tiles && !mc::preview_objects.geometry);
    CHECK(!mc::preview_motion && !mc::object_motion && !mc::icon_motion);
    CHECK(!mc::preview_blocks && !mc::preview_gear::active && !mc::mob_variants::active);
}

void switching() {
    Temp t;
    Set(10).save(t.root);
    Set(20).save(t.base,0400);
    Set(30).save(t.delta);
    statics(t.root,41);
    statics(t.base,42);
    statics(t.delta,43);
    Skins skins;
    CHECK(skins.load()==8); // Original combined AMV1/AVL1 count.
    items(10); blocks(10); gear_faces(10,10);
    CHECK(skins.load("base")==9);
    CHECK(skins.from_pack()==0);
    items(20); blocks(20); gear_faces(20,20);
    const auto* a=player(skins,9,17);
    const auto* b=player(skins,137,19); // Collision in the player cache.
    const auto* layer=mc::preview_layers[30].parts;
    const auto* mesh=mc::mob_variants::layers.entries;
    const auto* mob=mc::animal_skin[0];
    const auto actor=mc::preview_actor_index;
    auto preserved=[&] {
        CHECK(mc::player_skin(9)==a && a->pixels[0]==17 && mc::player_skin(137)==b && b->pixels[0]==19);
        CHECK(layer && mc::preview_layers[30].parts==layer && layer->pixels[0]==41);
        CHECK(mesh && mc::mob_variants::layers.entries==mesh && mesh->model.part(0).pixels[0]==41);
        CHECK(mob && mc::animal_skin[0]==mob && *mob==41);
        CHECK(actor.data && mc::preview_actor_index.data==actor.data && mc::preview_actor_index.lookup==actor.lookup);
        CHECK(actor.lookup(actor.data,mc::live::block_actor_hash("minecraft:zombie"),false)==150);
    };
    preserved();
    for (auto file:{"layers.al1","variants.avl1","actors.aid","MOB1/0A.565"}) CHECK(fs::remove(t.root/file));
    for (unsigned i=0;i<32;++i) {
        const std::string longer=id+"/never-open-this";
        CHECK(skins.switch_bank(std::string_view(longer).substr(0,64))==5);
        items(30); blocks(30); gear_faces(30,30);
        CHECK(skins.from_pack()==31);
        preserved();
        CHECK(mc::preview_motion->advance(1) && mc::icon_motion->advance(1) && mc::object_motion->advance(1));
        CHECK(mc::moving_tile(0)->pixels[0]==31 && mc::moving_object(0)->pixels[0]==31);
        CHECK(skins.switch_bank("base")==5);
        items(20); blocks(20); gear_faces(20,20);
        preserved();
    }
    CHECK(skins.switch_bank(std::string(64,'9'))==5);
    items(20); blocks(20); gear_faces(20,20);
    CHECK(skins.switch_bank(id)==5);
    const auto* installed=mc::preview_icons;
    for (const auto& bad:std::vector<std::string>{
             "","BASE","../base","base/","./base","/","..",std::string(63,'a'),id+"0",std::string(64,'A'),
             std::string(64,'g'),std::string(61,'0')+"/..",std::string(63,'0')+'\0',std::string("base\0",5)}) {
        CHECK(skins.switch_bank(bad)==0);
        if (!bad.empty()) CHECK(skins.load(bad)==0);
        CHECK(mc::preview_icons==installed);
        preserved();
    }
    CHECK(chmod(t.banks.c_str(),0755)==0);
    CHECK(!skins.switch_bank("base"));
    empty_dynamic();
    preserved();
    skins.release();
    CHECK(!mc::player_skin(9) && !mc::player_skin(137) && !mc::animal_skin[0]);
    CHECK(!mc::preview_actor_index.data && !mc::mob_variants::layers.entries && !mc::preview_layers[30].parts);
    empty_dynamic();
}

void stacked_items() {
    // One item/geometry family straddling the old single-pack limit.
    // Test the last record, not just an early vanilla ID or the file headers.
    static_assert(astra::max_preview_icons==16384);
    Temp t;
    Set(10).save(t.base);
    Skins skins;
    for (unsigned n:{8192u,8193u,16384u,16385u}) {
        Bytes entries;
        for (unsigned i=1;i<=n;++i) {
            mc::IconEntry e{};
            e.key=(1ull<<63)|i;
            e.tile.texels[0]=uint16_t(i);
            put(entries,e);
        }
        const auto owner=crc(entries);
        const auto count=uint16_t(n);
        write_file(t.delta/names[0],record("AIC1",count,{},entries));
        Bytes hd(2*n+512);
        hd[2*n]=42;
        write_file(t.delta/names[1],record("AHD1",count,{owner},hd));
        Bytes poses(4*n);
        put(poses,mc::ObjectAtlas::Profile{});
        uint32_t geometry=0;
        auto inner=atlas(57,geometry,n);
        poses.insert(poses.end(),inner.begin(),inner.end());
        write_file(t.delta/names[2],record("AOB1",sizeof(mc::ObjectAtlas::Profile),{owner,n,1},poses));
        CHECK(skins.switch_bank(id)==5);
        if (n>astra::max_preview_icons) {
            CHECK(skins.from_pack()==0);
            items(10);
            continue;
        }
        CHECK(skins.from_pack()==17 && mc::preview_icon_count==n);
        mc::Inventory::Slot s{};
        s.icon_model=(1ull<<63)|n;
        uint16_t selected=0;
        const uint16_t* detail=nullptr;
        auto* tile=mc::preview_icon(s,&detail,&selected);
        CHECK(tile && tile->texels[0]==n && detail && detail[0]==42 && selected==n);
        CHECK(mc::preview_objects.pose(selected,0) && mc::preview_objects.geometry->tiles[0].pixels[0]==57);
    }
}

void partial() {
    Temp t;
    Set(10).save(t.root);
    const Set base(20),custom(30);
    base.save(t.base);
    Skins skins;
    for (unsigned i:{0,1,2,3,4,7}) write_file(t.delta/names[i],custom.files[i]);
    CHECK(skins.load(id)==5);
    items(30); blocks(20); gear_faces(30,20);
    CHECK(skins.from_pack()==(1|4|16));
    // Compiler outputs without optional models/tracks never inherit base companions.
    for (unsigned i:{2,3,4,7}) CHECK(fs::remove(t.delta/names[i]));
    for (unsigned i:{5,8}) write_file(t.delta/names[i],custom.files[i]);
    CHECK(skins.switch_bank(id)==4);
    items(30,false,false); blocks(30,false); gear_faces(20,30);
    CHECK(skins.from_pack()==(1|2|8));
    write_file(t.delta/names[4],custom.files[4]); // Orphan object animation.
    CHECK(skins.switch_bank(id)==5);
    items(20); blocks(30,false); gear_faces(20,30);
    CHECK(fs::remove(t.delta/names[4]) && fs::remove(t.delta/names[1]));
    CHECK(skins.switch_bank(id)==5);
    items(20); blocks(30,false); gear_faces(20,30);
    CHECK(fs::remove(t.delta/names[5]));
    write_file(t.delta/names[6],custom.files[6]); // No terrain atlas in this bank.
    CHECK(skins.switch_bank(id)==5);
    items(20); blocks(20); gear_faces(20,30);
    // Missing both primary files must not resurrect the legacy root.
    CHECK(fs::remove(t.base/names[0]) && fs::remove(t.base/names[5]));
    CHECK(skins.switch_bank(id)==2);
    CHECK(!mc::preview_icons && !mc::preview_objects.geometry && !mc::icon_motion && !mc::object_motion);
    CHECK(!mc::preview_blocks && !mc::preview_motion);
    gear_faces(20,30);
}

void invalid_members() {
    Temp t;
    const Set base(20),custom(30);
    base.save(t.base);
    custom.save(t.delta);
    Skins skins;
    CHECK(skins.load(id)==5);
    for (size_t i=0;i<custom.files.size();++i) {
        const auto path=t.delta/names[i],backup=t.root/"private-backup";
        auto fallback=[&] {
            CHECK(skins.switch_bank(id)==5);
            items(i<5 ? 20 : 30);
            blocks(i==5 || i==6 ? 20 : 30);
            gear_faces(i==7 ? 20 : 30,i==8 ? 20 : 30);
        };
        for (auto mode:{0644,0700,0200}) {
            CHECK(chmod(path.c_str(),mode)==0);
            fallback();
        }
        CHECK(chmod(path.c_str(),0400)==0);
        fs::create_hard_link(path,backup);
        fallback();
        CHECK(fs::remove(path));
        fs::create_symlink(backup,path);
        fallback();
        CHECK(fs::remove(path) && fs::remove(backup));
        CHECK(mkfifo(path.c_str(),0600)==0);
        fallback();
        CHECK(fs::remove(path));
        auto damaged=custom.files[i];
        damaged.back()^=1;
        write_file(path,damaged);
        fallback();
        if (i==1 || i==2 || i==3 || i==4 || i==6) {
            write_file(path,base.files[i]); // Valid file, wrong owner CRC.
            fallback();
        }
        write_file(path,custom.files[i],0400);
        CHECK(skins.switch_bank(id)==5);
        items(30); blocks(30); gear_faces(30,30);
    }
}
void directories() {
    Temp t;
    Set(10).save(t.root);
    Set(20).save(t.base);
    Set(30).save(t.delta);
    Skins skins;
    CHECK(skins.load(id)==5);
    for (const auto& folder:{t.delta,t.base,t.banks}) {
        auto rejected=[&] {
            if (folder==t.delta) {
                CHECK(skins.switch_bank(id)==5);
                items(20); blocks(20); gear_faces(20,20);
            } else {
                CHECK(!skins.switch_bank("base"));
                empty_dynamic();
            }
        };
        for (auto mode:{0755,0500,01700}) {
            CHECK(chmod(folder.c_str(),mode)==0);
            rejected();
        }
        CHECK(chmod(folder.c_str(),0700)==0);
        const auto target=t.root/"moved";
        fs::rename(folder,target);
        fs::create_directory_symlink(target,folder);
        rejected();
        CHECK(fs::remove(folder));
        fs::rename(target,folder);
    }
    const auto link=t.root/"root-link";
    fs::create_directory_symlink(t.root,link);
    CHECK(setenv("ASTRA_PACK_DIR",(link.string()+"/").c_str(),1)==0 && !skins.switch_bank(id));
    empty_dynamic();
    CHECK(setenv("ASTRA_PACK_DIR","relative",1)==0 && !skins.load(id));
    CHECK(setenv("ASTRA_PACK_DIR",t.root.c_str(),1)==0 && chmod(t.root.c_str(),0755)==0);
    CHECK(!skins.load(id));
    CHECK(chmod(t.root.c_str(),0700)==0);
    CHECK(skins.load(id)==5);
    items(30); blocks(30); gear_faces(30,30);
    statics(t.root,41);
    CHECK(chmod((t.root/"MOB1").c_str(),0755)==0);
    CHECK(skins.load("base")==8 && !mc::animal_skin[0]);
    fs::rename(t.root/"MOB1",t.root/"hidden");
    CHECK(chmod((t.root/"hidden").c_str(),0700)==0);
    fs::create_directory_symlink(t.root/"hidden",t.root/"MOB1");
    CHECK(skins.load(id)==8 && !mc::animal_skin[0]);
    CHECK(fs::remove(t.root/"MOB1"));
    fs::rename(t.root/"hidden",t.root/"MOB1");
    // Legacy load still allows an absent detail file or damaged optional motion.
    CHECK(fs::remove(t.root/names[1]));
    write_file(t.root/names[6],{0});
    CHECK(skins.load()==8 && mc::item_tile(1)->texels[0]==10 && !mc::preview_hd_tiles);
    blocks(10,false);
    gear_faces(10,10);
}
} // namespace

int main() {
    switching();
    stacked_items();
    partial();
    invalid_members();
    directories();
    empty_dynamic();
    std::puts("Preview banks passed: legacy, base, grouped overlays, static assets, players and private paths");
    return 0;
}
