#pragma once
#include "scoreboard.hpp"
#include "scene.hpp"
#include <cmath>
#include <cstring>

namespace astra::hud {

// Owned by the simulation thread. No background web polling is needed to
// retain a scoreboard or boss bars while the viewer is closed.
class Panel {
    struct Bar {
        std::array<uint8_t,16> id{};
        Label title;
        int32_t color=0, divisions=0;
        float progress=0;
    };
    Board board_;
    std::vector<Bar> bars_;
    Label action_,title_,subtitle_,header_,footer_;
    uint64_t action_end_=0, title_end_=0;
    std::array<int32_t,3> timing_={10,70,20};
    size_t full_board_size_=0; // Zero invalidates the one cached representation.
    std::string board_json_;
    static constexpr size_t max_bars=8, max_status=32768;
    static int permille(float x) { return int(std::round(std::clamp(x,0.f,1.f)*1000)); }
    bool bar(In r) {
        std::array<uint8_t,16> key{};
        if (r.n<17) return false;
        std::memcpy(key.data(),r.p,16);
        int32_t op;
        if (!r.skip(16) || !r.count(op,5)) return false;
        Bar data;
        if ((op==0 || op==3) && !Component::read(r,data.title)) return false;
        if ((op==0 || op==2) && !r.real(data.progress)) return false;
        if ((op==0 || op==4) && (!r.count(data.color,6) || !r.count(data.divisions,4))) return false;
        if ((op==0 || op==5) && !r.skip(1)) return false;
        if (r.n) return false;
        auto it=std::find_if(bars_.begin(),bars_.end(),[&](const auto& b){return b.id==key;});
        if (op==0) {
            data.id=key;
            if (it!=bars_.end()) *it=std::move(data);
            else {
                if (bars_.size()==max_bars) {
                    // Prefer an empty bar, then the oldest full bar. Keep the
                    // newest updates when all eight bars are in progress.
                    auto priority=[](const Bar& b) {
                        return b.progress<=0 ? 0 : b.progress>=1 ? 1 : 2;
                    };
                    auto victim=std::min_element(bars_.begin(),bars_.end(),
                        [&](const Bar& a,const Bar& b){return priority(a)<priority(b);});
                    if (priority(data)<priority(*victim)) return true;
                    bars_.erase(victim);
                }
                bars_.push_back(std::move(data));
            }
        } else if (it!=bars_.end()) {
            if (op==1) bars_.erase(it);
            else if (op==2) it->progress=data.progress;
            else if (op==3) it->title=std::move(data.title);
            else if (op==4) { it->color=data.color; it->divisions=data.divisions; }
        }
        return true;
    }
    uint64_t duration() const {return 50ull*(timing_[0]+timing_[1]+timing_[2]);}
    bool message(int id, In r, uint64_t now) {
        if (id==0x0e) {
            bool reset;
            if (!r.flag(reset) || r.n) return false;
            title_={}; subtitle_={}; title_end_=0;
            if (reset) timing_={10,70,20};
        } else if (id==0x71) {
            auto next=timing_;
            for (auto& time:next) {
                int32_t t;
                if (!r.fixed(t)) return false;
                if (t>=0) time=std::min(t,1200);
            }
            if (r.n) return false;
            timing_=next;
            if (title_end_>now) title_end_=now+duration();
        } else {
            if (id==0x77 && (!r.n || r.p[r.n-1]!=1)) return false;
            Label label;
            if (!Component::read(r,label)) return false;
            if (id==0x78) {
                Label footer;
                if (!Component::read(r,footer) || r.n) return false;
                header_=std::move(label); footer_=std::move(footer);
            } else {
                bool action=false;
                if (id==0x77 && (!r.flag(action) || !action)) return false;
                if (r.n) return false;
                if (id==0x6e) {
                    if (now>=title_end_) title_end_=0;
                    subtitle_=std::move(label);
                }
                else if (id==0x70) {
                    if (title_end_ && now>=title_end_) subtitle_={};
                    title_=std::move(label);
                    // An empty title can start a subtitle-only presentation.
                    title_end_=now+duration();
                    if (title_end_==now) subtitle_={};
                } else {
                    action_=std::move(label);
                    action_end_=action_.bytes ? now+3000 : 0;
                }
            }
        }
        return true;
    }
  public:
    explicit Panel(std::string name) : board_(std::move(name)) {}
    void clear(bool respawn=false) {
        if (!respawn) {
            board_.clear(); board_json_.clear(); full_board_size_=0;
            header_={}; footer_={}; bars_.clear();
        }
        timing_={10,70,20};
        title_end_=action_end_=0;
        action_={}; title_={}; subtitle_={};
    }
    bool receive(int id, In r, uint64_t now) {
        if (r.n>65536) return false;
        switch (id) {
        case 0x09: if (!bar(r)) return false; break;
        case 0x0e: case 0x55: case 0x6e: case 0x70: case 0x71: case 0x77: case 0x78:
            if (!message(id,r,now)) return false;
            break;
        case 0x4d: case 0x60: case 0x68: case 0x6b: case 0x6c:
            if (!board_.receive(id,r)) return false;
            full_board_size_=0;
            break;
        default: return false;
        }
        return true;
    }
  private:
    std::string overlays(uint64_t now, size_t budget) const {
        std::string result=",\"bars\":[";
        const char* sep="";
        for (const auto& b:bars_) {
            result+=sep; sep=",";
            result+="["+b.title.json(budget)+","+std::to_string(permille(b.progress))+","+
                    std::to_string(b.color)+","+std::to_string(b.divisions)+"]";
        }
        result+="],\"header\":"+header_.json(budget)+",\"footer\":"+footer_.json(budget);
        if (action_end_>now)
            result+=",\"action\":["+action_.json(budget)+","+std::to_string(action_end_-now)+"]";
        if (title_end_>now && (title_.bytes || subtitle_.bytes))
            result+=",\"title\":["+title_.json(budget)+","+subtitle_.json(budget)+","+
                    std::to_string(title_end_-now)+","+std::to_string(duration())+","+
                    std::to_string(timing_[0]*50)+","+std::to_string(timing_[2]*50)+"]";
        return result+"}";
    }
  public:
    std::string server(uint64_t now) {
        constexpr SV start="{\"board\":";
        auto rest=overlays(now,SV::npos);
        auto fits=[&](size_t n) {return start.size()+n+rest.size()<=max_status;};
        // A temporary title or bar may have forced compaction. Restore the
        // original styles when it disappears, without retaining a second copy.
        if (!full_board_size_ || (board_json_.size()!=full_board_size_ && fits(full_board_size_))) {
            board_json_=board_.json();
            full_board_size_=board_json_.size();
        }
        // Leave 24 KiB for the board and 8 KiB for 13 labels plus framing.
        if (!fits(board_json_.size()) && board_json_.size()>24576) board_json_=board_.json(true);
        if (!fits(board_json_.size())) rest=overlays(now,576);
        return std::string(start)+board_json_+rest;
    }
    // Called only for an active, negotiated preview. Limit the expensive item
    // lookup and serialization to five samples/s, independent of the FPS clock.
    std::string sample(uint64_t now,const mc::Inventory& inv,const mc::live::View& v,bool map) {
        if (action_end_ && action_end_<=now) {action_end_=0;action_={};}
        if (title_end_ && title_end_<=now) {title_end_=0;title_={};subtitle_={};}
        auto status=server(now);
        const int hp=std::isfinite(v.health) ? int(std::round(std::clamp(v.health,0.f,10000.f)*10)) : 0;
        std::string value="{\"server\":"+status+",\"hp10\":"+std::to_string(hp)+
                 ",\"air\":"+std::to_string(v.air)+",\"submerged\":"+(v.submerged?"true":"false")+
                 ",\"food\":"+std::to_string(v.food)+",\"xp\":"+(v.experience_known ? std::to_string(permille(v.experience)) : "null")+
                 ",\"level\":"+(v.experience_known ? std::to_string(v.level) : "null")+",\"mode\":"+std::to_string(v.mode)+
                 ",\"water\":"+(v.water?"true":"false")+",\"swimming\":"+(v.swimming?"true":"false")+
                 ",\"map\":"+(map?"true":"false")+",\"slots\":[";
        for (int i=0;i<9;i++) {
            if (i) value+=',';
            const auto& s=inv.hotbar(i);
            if (s.empty()) {value+="null";continue;}
            char name[96]{};
            mc::Inventory::item_name(s.id,name,sizeof(name));
            Label label;
            label.text(s.name[0] ? s.name : name);
            value+="["+std::to_string(s.id)+","+std::to_string(s.count)+","+label.json()+","+
                   std::to_string(s.damage)+","+std::to_string(s.max_damage)+","+(s.enchanted?"true":"false")+"]";
        }
        return value+"]}";
    }
};
} // namespace astra::hud
