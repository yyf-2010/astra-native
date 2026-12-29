#pragma once
#include "block_actors.hpp"
#include "world.hpp"
#include <cmath>

namespace mc {
// The preview owns the resource index. No NBT parsing or ID lookup mutates
// world data, physics, the entity table or the server's interaction targets.
struct BlockActorIndex {
    const void* data=nullptr;
    int (*lookup)(const void*,uint64_t,bool)=nullptr;
};
inline BlockActorIndex preview_actor_index{};

struct BlockDecorations {
    using Kind=live::BlockActorKind;
    struct Instance {
        float x,y,z,distance;
        uint16_t id;
        Kind kind;
    };
    static constexpr unsigned limit=32;
    Instance items[limit]{};
    unsigned count=0;

    void collect(const live::BlockActors& source,const World& world,
                 double x,double y,double z,BlockActorIndex index=preview_actor_index) {
        count=0;
        for (const auto& actor:source) {
            if (actor.kind!=Kind::beacon && (!index.data || !index.lookup)) continue;
            float dx=float(actor.x+.5-x),dy=float(actor.y+.5-y),dz=float(actor.z+.5-z);
            const float distance=dx*dx+dy*dy+dz*dz;
            if (!(distance<=32*32) || (count==limit && distance>=items[limit-1].distance))
                continue;
            // A delayed update or old dimension must not paint an actor
            // over another block occupying the same coordinates.
            const auto state=world.block(actor.x,actor.y,actor.z);
            const bool moving=actor.kind==Kind::piston;
            int id=0;
            if (moving) {
                if (state<2109 || state>2120 || !actor.has_extending ||
                    !(actor.progress>=0 && actor.progress<=1) || actor.facing>=6) continue;
                id=index.lookup(index.data,actor.key,true);
                if (id<=0 || id>29670 || (id>=2109 && id<=2120)) continue;
                const float shift=(actor.extending ? 1.f : -1.f)*(actor.progress-1);
                constexpr int delta[6][3]={{0,-1,0},{0,1,0},{0,0,-1},{0,0,1},{-1,0,0},{1,0,0}};
                dx+=shift*delta[actor.facing][0];
                dy+=shift*delta[actor.facing][1];
                dz+=shift*delta[actor.facing][2];
            } else if (actor.kind==Kind::beacon) {
                if (state!=9779 || !actor.levels || actor.levels>4) continue;
                id=actor.levels;
            } else {
                if (!((actor.kind==Kind::spawner && state==3687) ||
                      (actor.kind==Kind::trial_spawner && state>=29455 && state<=29466))) continue;
                id=index.lookup(index.data,actor.key,false);
                if (id<0 || id>=157) continue;
            }
            unsigned slot=count<limit ? count++ : limit-1;
            while (slot && distance<items[slot-1].distance) {
                items[slot]=items[slot-1];
                --slot;
            }
            items[slot]={dx,dy,dz,distance,uint16_t(id),actor.kind};
        }
    }
};
} // namespace mc
