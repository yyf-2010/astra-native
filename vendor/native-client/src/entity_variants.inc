// Included in namespace mc. The data-driven families use the order
// negotiated for this world, never a guessed ordering of local resources.
void EntityVariantIds::add(std::string_view registry, int index, std::string_view resource) {
    if (index < 0 || index >= 4096) return;
    if (registry.starts_with("minecraft:")) registry.remove_prefix(10);
    const int entity = registry == "cat_variant" ? 21 : registry == "chicken_variant" ? 26 :
                       registry == "cow_variant" ? 30 : registry == "pig_variant" ? 100 :
                       registry == "frog_variant" ? 55 : registry == "wolf_variant" ? 148 :
                       registry == "zombie_nautilus_variant" ? 152 :
                       registry == "painting_variant" ? 93 : -1;
    if (entity < 0) return;
    const uint16_t local = mob_variant_id(entity,resource);
    for (unsigned i=0; i<count_; ++i) {
        auto& entry=entries_[i];
        if (entry.entity==entity && entry.index==index) {
            entry.variant=uint8_t(local);
            return;
        }
    }
    if (local && count_<std::size(entries_))
        entries_[count_++]={uint16_t(index),uint8_t(entity),uint8_t(local)};
}

uint16_t EntityVariantIds::lookup(int entity, int index) const {
    for (unsigned i=0; i<count_; ++i)
        if (entries_[i].entity==entity && entries_[i].index==index) return entries_[i].variant;
    return 0;
}

namespace {
// Protocol 774 entity metadata indices and serializer IDs. Apply only the
// bits owned by this field: the server can send any subset in any order.
void update_variant(MobVariant& mob, const EntityVariantIds& ids, int kind,
                    int key, int type, int32_t value, float real) {
    auto& v=mob.variant;
    const auto bits=[&](unsigned mask, unsigned set) {
        v=uint16_t((v & ~mask) | (set & mask));
    };
    switch (kind) {
    case 7: case 98: // axolotl, parrot
        if (key==(kind==7 ? 17 : 19) && type==1) v=uint16_t(unsigned(value)<5 ? value : 0);
        break;
    case 11: // bee
        if (key==17 && type==0) bits(8,value);
        if (key==18 && (type==1 || type==2)) bits(0x100,value>0 ? 0x100 : 0);
        break;
    case 21: case 148: { // cat, wolf
        const bool cat=kind==21;
        if (key==(cat ? 19 : 22) && type==(cat ? 21 : 23))
            bits(255,ids.lookup(kind,value));
        if (key==17 && type==0) bits(0x100,value&4 ? 0x100 : 0);
        if (!cat && key==21 && (type==1 || type==2)) bits(0x200,value>0 ? 0x200 : 0);
        if (key==(cat ? 22 : 20) && type==1)
            bits(0x7c00,unsigned(value)<16 ? 0x4000u | (unsigned(value)<<10) : 0);
        break;
    }
    case 26: case 30: case 55: case 100: case 152: {
        const int index=kind==100 ? 18 : kind==152 ? 20 : 17;
        const int serializer=kind==26 ? 27 : kind==30 ? 22 : kind==55 ? 25 : kind==100 ? 26 : 28;
        if (key==index && type==serializer) v=ids.lookup(kind,value);
        break;
    }
    case 28: // copper golem weathering, not its activity at index 17
        if (key==16 && type==34) v=uint16_t(value<4 ? value : 0);
        break;
    case 32:
        if (key==17 && type==8) v=uint16_t(value);
        break;
    case 54: // fox
        if (key==17 && type==1) bits(255,value==1 ? 1 : 0);
        if (key==18 && type==0) bits(0x100,value&0x20 ? 0x100 : 0);
        break;
    case 57: case 58: case 88: // ghast charging, happy ghast or nautilus baby
        if (key==16 && type==8) v=uint16_t(value);
        break;
    case 66: // horse coat + markings
        if (key==18 && type==1) v=uint16_t(value);
        break;
    case 70: // vanilla iron golems have 100 health
        if (key==9 && type==3) v=uint16_t((real<75.f)+(real<50.f)+(real<25.f));
        break;
    case 78: case 134:
        if (key==20 && type==1) v=uint16_t(unsigned(value)<4 ? value : 0);
        break;
    case 96: // panda genes can arrive in separate updates
        if (key==20 && type==0) bits(255,value);
        if (key==21 && type==0) bits(0xff00,unsigned(value)<<8);
        break;
    case 107:
        if (key==17 && type==1) v=uint16_t(unsigned(value)<3 ? value : 0);
        break;
    case 108:
        if (key==17 && type==1) v=uint16_t(unsigned(value)<6 || value==99 ? value : 0);
        break;
    case 111:
        if (key==17 && type==0) v=uint16_t(value&31);
        break;
    case 112: // shulker: 16 means undyed
        if (key==18 && type==0) v=uint16_t(value<16 ? value+1 : 0);
        break;
    case 121:
        if (key==16 && type==0) v=uint16_t(!(value&0x10));
        break;
    case 129:
        if (key==18 && type==8) v=uint16_t(value);
        break;
    case 136: // tropical fish, packed shape, pattern, body and pattern dyes
        if (key==17 && type==1) {
            const auto raw=uint32_t(value);
            v=uint16_t((raw&1) | (((raw>>8)&7)<<1) | (((raw>>16)&15)<<4) | (((raw>>24)&15)<<8));
        }
        break;
    case 138:
        if (key==16 && type==0) v=uint16_t(value&1);
        break;
    case 145:
        if (key==19 && type==1) v=uint16_t(value>0);
        break;
    }
}

MobVariant visible_mob(int type, MobVariant meta, bool baby) {
    if (baby && (type==139 || type==153)) meta.profession=meta.level=0;
    return meta;
}
const uint16_t* mob_texture(int type, int animal, const MobVariant& meta) {
    if (animal<0) return nullptr;
    const auto* fallback=animal_texture(type,animal,meta.variant);
    return variant_texture(type,animal,meta,fallback);
}

// The legacy horse neck reused the entire body UV, including blank
// margins. When neither full mesh is available, fill only those holes with
// the coat sampled from that same bank. Full ALY1/AVL1 stays alpha cut.
uint16_t horse_coat(const uint16_t* bank) {
    unsigned r=0,g=0,b=0,n=0;
    if (bank) for (int i=0;i<384;++i) {
        const uint16_t c=bank[i];
        if (!c) continue;
        r+=c>>11; g+=(c>>5)&63; b+=c&31;
        ++n;
    }
    if (!n) return 0x9ac8;
    return uint16_t(((r+n/2)/n<<11)|((g+n/2)/n<<5)|((b+n/2)/n));
}
} // namespace
