#pragma once
#include "hud_text.hpp"
#include <map>
#include <optional>
#include <utility>

namespace astra::hud {

// Protocol 774. A sidebar is assembled from several packets in any order.
// A malformed optional packet must not invalidate a previously good board.
class Board {
    struct Number {
        int32_t kind=-1;
        Style style;
        Label fixed;
        bool read(In& r) {
            bool present;
            if (!r.flag(present)) return false;
            if (!present) return true;
            if (!r.count(kind,2)) return false;
            if (!kind) return true;
            return Component::read(r,fixed,kind==1 ? &style : nullptr);
        }
        Label render(int32_t value) const {
            if (kind==2) return fixed;
            Label out;
            if (kind!=0) out.text(std::to_string(value),style);
            return out;
        }
    };
    struct Objective { Label title; Number format; };
    struct Team { Label prefix,suffix; int32_t color=-1; };
    struct Score { int32_t value; std::optional<Label> label; Number format; };
    using Key=std::pair<std::string,std::string>;
    using Scores=std::map<Key,Score>;
    using Entry=const Scores::value_type*;
    static constexpr size_t max_rows=15, max_teams=192, max_members=768, max_scores=512;
    static_assert(max_members>max_scores+1);
    std::array<std::string,19> slots_{};
    std::map<std::string,Objective> objectives_;
    std::map<std::string,Team> teams_;
    std::map<std::string,std::string> membership_;
    Scores scores_;
    std::string player_;

    static bool name(In& r, std::string& out, size_t max=128) {
        SV bytes;
        if (!r.string(bytes,int(max))) return false;
        out=clean(bytes,max);
        return out==bytes && bytes.find('\n')==SV::npos;
    }
    void forget_members(const std::string& team) {
        std::erase_if(membership_,[&](const auto& e){return e.second==team;});
    }
    bool team(In& r) {
        std::string id;
        uint8_t mode;
        if (!name(r,id) || id.empty() || !r.byte(mode) || mode>4) return false;
        Team t;
        if (mode==0 || mode==2) {
            Label unused;
            int32_t tag,collision;
            if (!Component::read(r,unused) || !r.skip(1) || !r.count(tag,3) ||
                !r.count(collision,3) || !r.var(t.color) ||
                !Component::read(r,t.prefix) || !Component::read(r,t.suffix)) return false;
        }
        std::vector<std::string> members;
        if (mode==0 || mode==3 || mode==4) {
            int32_t count;
            if (!r.count(count,2048)) return false;
            members.resize(count);
            for (auto& member:members) if (!name(r,member,256)) return false;
        }
        if (r.n) return false;
        if (mode==1) {
            forget_members(id);
            teams_.erase(id); return true;
        }
        // Build a temporary index only under pressure. Keep the local player
        // and score holders even if their display slot has not arrived yet.
        const bool full=teams_.size()>=max_teams && !teams_.contains(id);
        std::vector<SV> keep;
        if (full || (mode!=4 && membership_.size()+members.size()>max_members)) {
            keep.reserve(scores_.size()+1);
            keep.push_back(player_);
            const auto& current=active();
            for (const auto& entry:scores_) {
                const auto& [objective,holder]=entry.first;
                // A player-list or below-name score alone should not pin a team.
                if (objective!=current && objective!=slots_[1] &&
                    (objective==slots_[0] || objective==slots_[2])) continue;
                keep.push_back(holder);
            }
            std::sort(keep.begin(),keep.end());
        }
        auto important=[&](SV member) {return std::binary_search(keep.begin(),keep.end(),member);};
        if (full) {
            if (mode!=0 && mode!=2) return false;
            std::vector<SV> used;
            for (const auto& [holder,team]:membership_) if (important(holder)) used.push_back(team);
            auto unused=[&] {
                std::sort(used.begin(),used.end());
                return std::find_if(teams_.begin(),teams_.end(),[&](const auto& e) {
                    return !std::binary_search(used.begin(),used.end(),SV(e.first));
                });
            };
            auto victim=unused();
            if (victim==teams_.end() && std::any_of(members.begin(),members.end(),important)) {
                // Even if every team has scores, prioritize the viewer and
                // teams actually visible in the two applicable sidebars.
                used.clear();
                auto protect=[&](const std::string& holder) {
                    auto it=membership_.find(holder);
                    if (it!=membership_.end()) used.push_back(it->second);
                };
                protect(player_);
                const auto& current=active();
                for (auto row:visible(current)) protect(row->first.second);
                if (current!=slots_[1])
                    for (auto row:visible(slots_[1])) protect(row->first.second);
                victim=unused();
            }
            if (victim==teams_.end()) return false;
            forget_members(victim->first);
            teams_.erase(victim);
        }
        if (mode==0) forget_members(id);
        if (mode==0 || mode==2) teams_[id]=std::move(t);
        auto victim=membership_.begin();
        for (const auto& member:members) {
            auto old=membership_.find(member);
            if (mode==4) {
                if (old!=membership_.end() && old->second==id) membership_.erase(old);
            } else {
                if (old==membership_.end() && membership_.size()>=max_members) {
                    // At most max_scores + one player can be protected.
                    if (victim==membership_.end()) victim=membership_.begin();
                    while (important(victim->first)) {
                        if (++victim==membership_.end()) victim=membership_.begin();
                    }
                    victim=membership_.erase(victim);
                }
                membership_[member]=id;
            }
        }
        return true;
    }
    bool objective(In& r) {
        std::string id;
        uint8_t op;
        if (!name(r,id) || id.empty() || !r.byte(op) || op>2) return false;
        if (op==1) {
            if (r.n) return false;
            objectives_.erase(id);
            std::erase_if(scores_,[&](const auto& e){return e.first.first==id;});
            for (auto& s:slots_) if (s==id) s.clear();
            return true;
        }
        Objective obj;
        int32_t display;
        if (!Component::read(r,obj.title) || !r.count(display,1) ||
            !obj.format.read(r) || r.n || (!objectives_.contains(id) && objectives_.size()>=32)) return false;
        objectives_[id]=std::move(obj);
        return true;
    }
    static bool higher(int32_t a, SV holder_a, int32_t b, SV holder_b) {
        return a!=b ? a>b : holder_a<holder_b;
    }
    std::vector<Entry> visible(const std::string& id) const {
        std::vector<Entry> rows;
        for (auto i=scores_.lower_bound({id,{}});i!=scores_.end() && i->first.first==id;++i)
            rows.push_back(&*i);
        const size_t count=std::min(rows.size(),max_rows);
        std::partial_sort(rows.begin(),rows.begin()+count,rows.end(),[](Entry a,Entry b){
            return higher(a->second.value,a->first.second,b->second.value,b->first.second);
        });
        rows.resize(count);
        return rows;
    }
    bool make_room(const Key& key, int32_t value) {
        // Prefer a surplus row over losing an incoming, possibly unbound,
        // objective. Entries are contiguous by objective in the score map.
        auto victim=scores_.end();
        for (auto i=scores_.begin();i!=scores_.end();) {
            auto worst=i;
            size_t count=0;
            do {
                if (higher(worst->second.value,worst->first.second,i->second.value,i->first.second))
                    worst=i;
                // The worst of any sixteen cannot be a visible row.
                if (++count>max_rows && worst->first.first!=key.first) {
                    scores_.erase(worst);
                    return true;
                }
                ++i;
            } while (i!=scores_.end() && i->first.first==worst->first.first);
            if (count<=max_rows) continue;
            if (!higher(value,key.second,worst->second.value,worst->first.second)) return false;
            victim=worst;
        }
        if (victim==scores_.end()) {
            const auto& current=active();
            if (key.first!=current && key.first!=slots_[1]) return false;
            victim=std::find_if(scores_.begin(),scores_.end(),[&](const auto& e) {
                return e.first.first!=current && e.first.first!=slots_[1];
            });
            if (victim==scores_.end()) return false;
        }
        scores_.erase(victim);
        return true;
    }
    bool score(In& r) {
        std::string holder,id;
        Score s{};
        bool has;
        if (!name(r,holder,256) || !name(r,id) || id.empty() ||
            !r.var(s.value) || !r.flag(has)) return false;
        if (has && !Component::read(r,s.label.emplace())) return false;
        if (!s.format.read(r) || r.n) return false;
        if (holder.starts_with("#")) return true;
        Key key{id,holder};
        if (scores_.size()>=max_scores && !scores_.contains(key) && !make_room(key,s.value)) return false;
        scores_.insert_or_assign(std::move(key),std::move(s));
        return true;
    }
    const Team* for_member(const std::string& name) const {
        auto m=membership_.find(name);
        if (m==membership_.end()) return nullptr;
        auto it=teams_.find(m->second);
        return it==teams_.end() ? nullptr : &it->second;
    }
    const std::string& active() const {
        const auto* t=for_member(player_);
        if (t && t->color>=0 && t->color<16 && objectives_.contains(slots_[3+t->color]))
            return slots_[3+t->color];
        return slots_[1];
    }
    Label row(const Scores::value_type& item) const {
        const auto& holder=item.first.second;
        const auto* t=for_member(holder);
        SV color;
        if (t && t->color>=0 && t->color<16) color=dyes[t->color];
        Label name;
        if (!item.second.label) name.text(holder);
        if (!t) {
            if (item.second.label) return *item.second.label;
            return name;
        }
        const auto& middle=item.second.label ? *item.second.label : name;
        Label line;
        // A very long prefix must leave space for both later fields.
        constexpr size_t share=Label::max_bytes/3;
        const size_t end=Label::max_bytes-std::min(share,t->suffix.bytes);
        line.join(t->prefix,color,end-std::min(share,middle.bytes));
        line.join(middle,color,end);
        line.join(t->suffix,color);
        return line;
    }
  public:
    explicit Board(std::string player={}) : player_(std::move(player)) {}
    void clear() { *this=Board(player_); }
    bool receive(int id, In r) {
        if (r.n>65536) return false;
        switch (id) {
        case 0x60: {
            int32_t slot;
            std::string objective_id;
            if (!r.count(slot,18) || !name(r,objective_id) || r.n) return false;
            slots_[slot]=std::move(objective_id);
            return true;
        }
        case 0x68: return objective(r);
        case 0x6b: return team(r);
        case 0x6c: return score(r);
        case 0x4d: {
            std::string holder,objective_id;
            bool one;
            if (!name(r,holder,256) || !r.flag(one) || (one && !name(r,objective_id)) || r.n) return false;
            if (one) scores_.erase(Key{objective_id,holder});
            else std::erase_if(scores_,[&](const auto& e){return e.first.second==holder;});
            return true;
        }
        default:return false;
        }
    }
    std::string json(bool compact=false) const {
        const auto& id=active();
        auto it=objectives_.find(id);
        if (it==objectives_.end()) return "null";
        const auto& obj=it->second;
        const auto rows=visible(id);
        // Compact mode stays below 24 KiB including all fifteen score columns.
        const size_t name_budget=compact ? 1024 : SV::npos;
        const size_t number_budget=compact ? 512 : SV::npos;
        std::string result="{\"title\":"+obj.title.json(name_budget)+",\"rows\":[";
        for (size_t i=0;i<rows.size();++i) {
            const auto& s=rows[i]->second;
            const auto& fmt=s.format.kind<0 ? obj.format : s.format;
            if (i) result+=',';
            result+="["+row(*rows[i]).json(name_budget)+","+fmt.render(s.value).json(number_budget)+"]";
        }
        return result+"]}";
    }
};
} // namespace astra::hud
