#pragma once

#include "hud_text.hpp"
#include "scene.hpp"
#include <map>

namespace astra {
// Protocol-thread state. A profile can arrive long before a viewer opens,
// and even before UPDATE_LISTED. Keep it separate from entities and skins.
class PlayerRoster {
    using Id = std::array<uint8_t,16>;
    struct Player {
        std::string name, display;
        int32_t latency=-1, order=0;
        bool listed=false;
    };
    static constexpr size_t max_profiles=1024, budget=48*1024-256;
    std::map<Id,Player> players_;
    bool known_=false, incomplete_=false, dirty_=false;
    unsigned view_=0;
    uint64_t next_=0;
    static Id key(const uint8_t* uuid) {
        Id id;
        std::copy_n(uuid,id.size(),id.begin());
        return id;
    }
    static std::string display(mc::live::In input) {
        hud::Label label;
        if (!input.n || !hud::Component::read(input,label) || input.n) return {};
        std::string text;
        for (const auto& run:label.runs) text+=run.text;
        text.resize(hud::Label::prefix(text,96).size());
        std::replace(text.begin(),text.end(),'\n',' ');
        return text;
    }
  public:
    void clear() { *this=PlayerRoster{}; }
    void update(const mc::live::PlayerInfo& info) {
        const auto flags=info.actions;
        if (!(flags & (1|8|16|32|64))) return;
        const Id id=key(info.uuid);
        auto it=players_.find(id);
        if (it==players_.end()) {
            // A late latency/listed delta must never resurrect a removal.
            if (!(flags & 1)) return;
            if (players_.size()>=max_profiles) {
                if (!incomplete_) dirty_=incomplete_=true;
                return;
            }
            it=players_.try_emplace(id).first;
        }
        Player& p=it->second;
        const bool was_listed=p.listed;
        bool changed=false;
        auto assign=[&](auto& field,auto value) {
            if (field!=value) { field=std::move(value); changed=true; }
        };
        if (flags & 1) assign(p.name,hud::clean(info.name,64));
        if (flags & 8) {
            if (!known_) dirty_=known_=true;
            assign(p.listed,info.listed);
        }
        if (flags & 16) assign(p.latency,std::max(-1,info.latency));
        if (flags & 32) assign(p.display,display(info.display));
        if (flags & 64) assign(p.order,info.order);
        if (changed && (was_listed || p.listed)) dirty_=true;
    }
    void remove(const uint8_t* uuid) {
        auto it=players_.find(key(uuid));
        if (it==players_.end()) return;
        if (it->second.listed) dirty_=true;
        players_.erase(it);
    }
    // Only called on active HUD samples. A fresh lease needs one complete
    // snapshot. Coalesce bursts independently from the faster HUD updates.
    std::string sample(unsigned view,uint64_t now) {
        if (!view || (view==view_ && (!dirty_ || now<next_))) return {};
        view_=view;
        next_=now+750;
        dirty_=false;
        std::vector<const Player*> rows;
        for (const auto& [id,p]:players_) if (p.listed) rows.push_back(&p);
        std::stable_sort(rows.begin(),rows.end(),[](const Player* a,const Player* b) {
            return a->order!=b->order ? a->order>b->order : a->name<b->name;
        });
        std::string out="{\"type\":\"roster\",\"view\":"+std::to_string(view)+
            ",\"known\":"+(known_?"true":"false")+",\"incomplete\":"+(incomplete_?"true":"false")+
            ",\"total\":"+std::to_string(rows.size())+",\"rows\":[";
        // Keep every account name and latency before spending spare bytes
        // on display labels. Never split a row, JSON escape or UTF-8 scalar.
        size_t spare=budget;
        for (const auto* p:rows) {
            const auto bytes=json_string(p->name).size()+18;
            spare-=std::min(spare,bytes);
        }
        for (const auto* p:rows) {
            std::string alias="\"\"";
            if (!p->display.empty() && p->display!=p->name) {
                auto label=json_string(p->display);
                if (label.size()<=spare) {
                    spare-=label.size();
                    alias=std::move(label);
                }
            }
            auto row="["+json_string(p->name)+","+alias+","+
                (p->latency<0 ? "null" : std::to_string(p->latency))+"]";
            if (out.size()+row.size()+3>48*1024-1) break;
            if (out.back()!='[') out+=',';
            out+=row;
        }
        return out+"]}";
    }
};
} // namespace astra
