#include "status_panel.hpp"
#include "preview_hud.hpp"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

namespace {
using namespace astra::hud;
using Bytes=std::string;
Bytes byte(int n) { return Bytes(1,char(n)); }
Bytes var(int n) {
    uint8_t b[5]; size_t len=mc::encode(n,b);
    return Bytes(reinterpret_cast<char*>(b),len);
}
Bytes str(const Bytes& s) { return var(int(s.size()))+s; }
Bytes u16(const Bytes& s) { return byte(s.size()>>8)+byte(s.size())+s; }
Bytes fixed(uint32_t n) { return byte(n>>24)+byte(n>>16)+byte(n>>8)+byte(n); }
Bytes tag(const Bytes& s) { return byte(8)+u16(s); }
Bytes text(const Bytes& name,const Bytes& value) {return tag(name)+u16(value);}
In span(const Bytes& b) {return {reinterpret_cast<const uint8_t*>(b.data()),b.size()};}
Bytes objective(const Bytes& id,const Bytes& title,int action=0) {
    return str(id)+byte(action)+tag(title)+var(0)+byte(1)+var(0);
}
Bytes score(const Bytes& holder,int n,const Bytes& format=byte(0),const Bytes& id="m") {
    return str(holder)+str(id)+var(n)+byte(0)+format;
}
Bytes team(const Bytes& id,const Bytes& prefix,const Bytes& suffix,const Bytes& member,int mode=0) {
    auto data=str(id)+byte(mode);
    if (mode==0 || mode==2) data+=tag("Team")+byte(0)+var(0)+var(0)+var(3)+tag(prefix)+tag(suffix);
    if (mode==0 || mode==3 || mode==4) data+=var(1)+str(member);
    return data;
}
Bytes gradient(int runs) {
    Bytes value;
    for (int i=0;i<runs;++i) value+=(i%2 ? "§a字" : "§b字");
    return value;
}
Bytes plain(const Label& label) {
    Bytes value;
    for (const auto& run:label.runs) value+=run.text;
    return value;
}
Label decode(const Bytes& bytes) {
    auto r=span(bytes);
    Label label;
    assert(Component::read(r,label) && !r.n);
    return label;
}
void components() {
    Bytes extra=byte(9)+u16("extra")+byte(10)+fixed(2)+
         text("text","名称")+byte(0)+text("text"," 42")+text("color","gold")+byte(0);
    Bytes ignored=byte(10)+u16("click_event")+text("command","NO_EXECUTION")+byte(0);
    Bytes payload=byte(10)+extra+ignored+text("text","等级")+text("font","realm:marks")+
        text("color","#12aBc9")+byte(1)+u16("bold")+byte(1)+byte(0);
    In r=span(payload);
    Label label;
    assert(Component::read(r,label) && !r.n);
    assert(label.runs.size()==2 && label.runs[0].text=="等级名称");
    assert(label.runs[0].style.color=="12aBc9" && label.runs[1].style.color=="ffaa00");
    assert(label.runs[1].style.font=="realm:marks" && label.runs[1].style.flags==1);
    assert(label.json().find("NO_EXECUTION")==Bytes::npos);
    for (size_t n=0;n<payload.size();++n) {
        Label truncated;
        In bad{r.p-payload.size(),n};
        assert(!Component::read(bad,truncated));
    }
    Label old;
    old.text("§a绿§l粗§r无§x§1§2§3§4§5§6色");
    assert(old.runs.size()==4 && old.runs[1].style.flags==1 && old.runs[2].style.color.empty());
    assert(old.runs[3].style.color=="123456");
    assert(clean("\xed\xae\x80\xed\xb0\x81")=="\xf3\xb0\x80\x81");
    assert(clean("a\x01\xf8\xed\xa0\x80中")=="a中");
    assert(clean("A中",2)=="A");
    Label limited;
    for (unsigned i=0;i<500;i++) limited.text("§f一§1二");
    assert(limited.runs.size()<=Label::max_runs && limited.bytes<=Label::max_bytes);
    Style badfont;
    badfont.face("../font");
    assert(badfont.font.empty());
}
void rich_text() {
    const auto mixed=byte(10)+fixed(3)+text("","金币")+byte(0)+
        text("text","7")+text("color","gold")+byte(0)+
        text("","ignore")+text("text","分")+byte(0);
    auto label=decode(byte(10)+byte(9)+u16("extra")+mixed+text("font","demo:icon")+byte(0));
    assert(plain(label)=="金币7分" && label.runs.size()==3);
    assert(label.runs[0].style.font=="demo:icon" && label.runs[1].style.color=="ffaa00");
    Bytes many=byte(9)+byte(10)+fixed(192);
    for (int i=0;i<192;++i) many+=text("","x")+byte(0);
    assert(plain(decode(many))==Bytes(192,'x'));
    auto translated=[&](const Bytes& pattern,const Bytes& args) {
        return byte(10)+text("translate","demo.score")+byte(9)+u16("with")+args+
               text("fallback",pattern)+text("color","blue")+byte(0);
    };
    const auto packet=translated("%2$s / %s = %2$s%% %3$s",mixed);
    label=decode(packet);
    assert(plain(label)=="7 / 金币 = 7% 分");
    assert(label.runs.front().style.color=="ffaa00" && label.runs.back().style.color=="5555ff");
    assert(plain(decode(translated("积分 %s",byte(8)+fixed(1)+u16("7"))))=="积分 7");
    assert(plain(decode(translated("%s %2$s",byte(3)+fixed(1)+fixed(-5))))=="-5 %2$s");
    assert(plain(decode(translated("%% %0$s %999999999999999999999$s",mixed)))==
           "% %0$s %999999999999999999999$s");
    assert(plain(decode(translated("无参数",mixed)))=="无参数");
    label=decode(translated("§a前%s后§r尾",mixed));
    assert(label.runs.size()==2 && label.runs[0].text=="前金币后" && label.runs[0].style.color=="55ff55");
    for (size_t n=0;n<packet.size();++n) {
        In r{reinterpret_cast<const uint8_t*>(packet.data()),n};
        Label partial;
        assert(!Component::read(r,partial));
    }
    Label long_text;
    long_text.text(gradient(64)+"尾");
    assert(long_text.runs.size()<=Label::max_runs && long_text.bytes==65*3);
    assert(plain(long_text).ends_with("尾"));
    Label icons;
    for (int i=0;i<30;++i) {
        Style st;
        st.face(i%2 ? "demo:a" : "demo:b");
        icons.append("图",st);
    }
    assert(icons.runs.size()==Label::max_runs && icons.bytes==90);
    assert(icons.json(128).size()<=128 && icons.json(128).find("图")!=Bytes::npos);
    Label escapes;
    escapes.text("\"\\\n字尾");
    assert(escapes.json(14)=="[[\"\\\"\\\\\\n\"]]");
    assert(escapes.json(15)=="[[\"\\\"\\\\\\n字\"]]");
}
void scoreboard() {
    Board a("A"),b("B");
    const Bytes owner="§1";
    for (auto* p:{&a,&b}) {
        assert(p->receive(0x60,span(var(1)+str("m"))));
        assert(p->receive(0x6c,span(score(owner,8))));
        assert(p->json()=="null");
        assert(p->receive(0x68,span(objective("m","岛屿"))));
        assert(p->receive(0x6b,span(team("r","等级","35",owner))));
        assert(p->receive(0x6c,span(score("余额",15,byte(1)+var(2)+tag("200")))));
        assert(p->receive(0x6c,span(score("#hide",60))));
        auto val=p->json();
        assert(val.find("余额")<val.find("等级") && val.find("35")!=Bytes::npos);
        assert(val.find("200")!=Bytes::npos && val.find("#hide")==Bytes::npos);
        assert(val.find("\"8\"")==Bytes::npos && val.find(owner)==Bytes::npos);
    }
    auto before=b.json();
    assert(a.receive(0x6b,span(team("r","等级","36",owner,2))));
    assert(a.json().find("36")!=Bytes::npos && b.json()==before);
    assert(a.receive(0x68,span(objective("m","空岛",2))));
    assert(a.json().find("空岛")!=Bytes::npos);
    assert(a.receive(0x6b,span(team("g","战队","", "A"))));
    assert(a.receive(0x60,span(var(6)+str("color"))));
    assert(a.receive(0x68,span(objective("color","队伍"))));
    assert(a.json().find("队伍")!=Bytes::npos && a.json().find("空岛")==Bytes::npos);
    assert(a.receive(0x6b,span(team("g","","","A",4))));
    assert(a.json().find("空岛")!=Bytes::npos);
    assert(a.receive(0x6b,span(team("g","","",owner,3))));
    assert(a.json().find("战队")!=Bytes::npos);
    assert(a.receive(0x6b,span(str("g")+byte(1))));
    assert(a.json().find("战队")==Bytes::npos);
    assert(a.receive(0x4d,span(str("余额")+byte(1)+str("m"))));
    assert(a.json().find("余额")==Bytes::npos);
    assert(a.receive(0x4d,span(str(owner)+byte(0))));
    assert(a.json().find("\"rows\":[]")!=Bytes::npos);
    for (int i=0;i<24;i++)
        assert(a.receive(0x6c,span(score("item"+std::to_string(i),i-23))));
    assert(a.json().find("item23")<a.json().find("item9") && a.json().find("item8")==Bytes::npos);
    assert(a.receive(0x6c,span(str("item23")+str("m")+var(4)+byte(1)+tag("四")+
                   byte(1)+var(1)+byte(10)+text("color","yellow")+byte(0))));
    assert(a.json().find("四")!=Bytes::npos && a.json().find("ffff55")!=Bytes::npos);
    auto snapshot=a.json();
    const auto packet=team("eg","broken","","item22");
    for (size_t n=0;n<packet.size();n++) {
        assert(!a.receive(0x6b,span(packet.substr(0,n))));
        assert(a.json()==snapshot);
    }
    assert(!a.receive(0x60,span(var(40)+str("x"))));
    assert(!a.receive(0x68,span(str("m")+byte(1)+byte(0))));
    assert(!a.receive(0x6c,span(score("bad",5,byte(1)+var(8)))));
    assert(a.json()==snapshot);
    assert(a.receive(0x68,span(str("m")+byte(1))));
    assert(a.json()=="null");
    b.clear(); assert(b.json()=="null");
}
void board_limits() {
    Board board("A");
    assert(board.receive(0x68,span(objective("list","list"))));
    assert(board.receive(0x60,span(var(0)+str("list"))));
    for (int i=0;i<512;++i)
        assert(board.receive(0x6c,span(score("user"+std::to_string(i),i,byte(0),"list"))));
    assert(board.receive(0x6c,span(score("top",1000,byte(0),"list"))));
    assert(board.receive(0x60,span(var(1)+str("list"))));
    assert(board.json().find("top")!=Bytes::npos);
    // Both holders arrive after the player-list flood, before slot binding.
    assert(board.receive(0x6c,span(score("name",50))));
    assert(board.receive(0x6c,span(score("other",45))));
    // A low-priority list update must not evict a pending sidebar row.
    assert(!board.receive(0x6c,span(score("late",-100,byte(0),"list"))));
    assert(board.receive(0x68,span(objective("m","board"))));
    assert(board.receive(0x60,span(var(1)+str("m"))));
    assert(board.receive(0x6b,span(team("crowd","","","A"))));
    Bytes members=str("crowd")+byte(3)+var(767);
    for (int i=0;i<767;++i) members+=str("user"+std::to_string(i));
    assert(board.receive(0x6b,span(members)));
    assert(board.receive(0x6b,span(team("first",gradient(24),"§c后缀","name"))));
    assert(board.receive(0x6b,span(team("second",Bytes(512,'a'),"数值","other"))));
    auto view=board.json();
    assert(view.find("[\"name\",\"00aaaa\"]")!=Bytes::npos && view.find("后缀")!=Bytes::npos);
    assert(view.find("other")!=Bytes::npos && view.find("数值")!=Bytes::npos);
    for (int i=0;i<192;++i) {
        auto id="dummy"+std::to_string(i);
        assert(board.receive(0x6b,span(team(id,"","",id))));
    }
    assert(board.json()==view);
    assert(board.receive(0x68,span(objective("color","colored"))));
    assert(board.receive(0x60,span(var(6)+str("color"))));
    assert(board.json().find("colored")!=Bytes::npos);
    assert(board.receive(0x6c,span(score("active",1,byte(0),"color"))));
    assert(board.receive(0x6b,span(team("extra","前缀","","active"))));
    assert(board.json().find("前缀")!=Bytes::npos);
    assert(board.receive(0x60,span(var(6)+str(""))));
    assert(board.json()==view);

    Board crowded("viewer");
    assert(crowded.receive(0x68,span(objective("m","board"))));
    assert(crowded.receive(0x60,span(var(1)+str("m"))));
    for (int i=0;i<192;++i) {
        auto id="r"+std::to_string(i);
        assert(crowded.receive(0x6c,span(score(id,192-i))));
        assert(crowded.receive(0x6b,span(team(id,"prefix","",id))));
    }
    const auto top=crowded.json();
    assert(crowded.receive(0x6b,span(team("local","","","viewer"))));
    assert(crowded.json()==top);
    assert(crowded.receive(0x68,span(objective("t","team board"))));
    assert(crowded.receive(0x60,span(var(6)+str("t"))));
    assert(crowded.json().find("team board")!=Bytes::npos);
}
void breathing() {
    mc::Entities own, other;
    own.reset(0);
    other.reset(17);
    const auto metadata=[](int entity,int air) {
        return var(0x61)+var(entity)+byte(0)+var(0)+byte(0)+byte(1)+var(1)+var(air)+byte(255);
    };
    const auto read=[](mc::Entities& target,const Bytes& b) {
        return target.ingest(reinterpret_cast<const uint8_t*>(b.data()),b.size());
    };
    const auto changed=metadata(0,113);
    assert(read(own,changed) && read(other,changed));
    assert(own.self_air()==113 && other.self_air()==300);
    assert(read(own,metadata(17,7)) && own.self_air()==113);
    assert(!read(own,metadata(0,1)+byte(0)) && own.self_air()==113);
    assert(!read(own,metadata(0,0).substr(0,7)) && own.self_air()==113);
    assert(read(own,metadata(0,-19)) && own.self_air()==0);
    assert(read(own,metadata(0,400)) && own.self_air()==300);
    assert(read(own,changed));
    own.reset(1);
    assert(own.self_air()==300);

    using Hud=mc::live::PreviewHud;
    mc::live::View v;
    mc::Inventory inv;
    inv.reset();
    Panel panel("A");
    std::vector<uint16_t> pixels(mc::Renderer::width*mc::Renderer::height);
    const auto paint=[&] {
        std::fill(pixels.begin(),pixels.end(),0);
        Hud{pixels.data()}.meters(v);
        return pixels;
    };
    v.water=true; // wet feet alone do not obstruct breathing
    const auto dry=paint();
    v.submerged=true;
    const auto full=paint();
    assert(dry!=full);
    v.air=151;
    const auto half=paint();
    assert(half!=full && half!=dry);
    const auto sample=panel.sample(1,inv,v,false);
    assert(sample.find("\"air\":151,\"submerged\":true")!=Bytes::npos);
    v.air=0;
    const auto empty=paint();
    assert(empty!=half && empty!=dry && empty!=full);
    v.submerged=false;
    v.air=151;
    assert(paint()==half);
    v.air=300;
    assert(paint()==dry);
}
void panel() {
    Panel panel("A");
    assert(!panel.receive(0x77,span(tag("regular")+byte(0)),1));
    assert(panel.receive(0x77,span(tag("cooldown")+byte(1)),1));
    assert(panel.receive(0x71,span(fixed(2)+fixed(5)+fixed(3)),1));
    assert(panel.receive(0x6e,span(tag("sub")),1));
    assert(panel.receive(0x70,span(tag("main")),1));
    assert(panel.receive(0x78,span(tag("head")+tag("footer")),1));
    auto a=panel.server(501);
    assert(a.find("cooldown")!=Bytes::npos && a.find("main")==Bytes::npos && a.find("sub")==Bytes::npos);
    assert(panel.server(11).find("490,500,100,150")!=Bytes::npos);
    assert(panel.receive(0x0e,span(byte(1)),1000));
    assert(panel.server(3002).find("cooldown")==Bytes::npos);
    assert(panel.receive(0x70,span(tag("main")),3010));
    assert(panel.server(3011).find("4999,5000,500,1000")!=Bytes::npos);
    Bytes key(16,'u');
    auto add=key+var(0)+tag("raid")+fixed(0x3f000000)+var(3)+var(2)+byte(0);
    assert(panel.receive(0x09,span(add),1));
    assert(panel.server(1).find("500,3,2")!=Bytes::npos);
    assert(panel.receive(0x09,span(key+var(2)+fixed(0x3f800000)),1));
    assert(panel.receive(0x09,span(key+var(3)+tag("updated")),1));
    assert(!panel.receive(0x09,span(key+var(2)+fixed(0x7f800000)),1));
    assert(panel.server(1).find("updated")!=Bytes::npos);
    assert(panel.server(1).find("1000,3,2")!=Bytes::npos);
    assert(panel.receive(0x09,span(key+var(1)),1));
    assert(panel.server(1).find("updated")==Bytes::npos);
    panel.clear();
    assert(panel.server(1).find("\"footer\":[]")!=Bytes::npos);
}
void panel_limits() {
    Panel panel("A");
    assert(panel.receive(0x6e,span(tag("only-sub")),1));
    assert(panel.receive(0x70,span(tag("")),2));
    assert(panel.server(3).find("\"title\":[[],[[\"only-sub\"]],4999")!=Bytes::npos);
    assert(panel.server(5002).find("only-sub")==Bytes::npos);
    assert(panel.receive(0x70,span(tag("next")),5010));
    assert(panel.server(5011).find("only-sub")==Bytes::npos);
    assert(panel.receive(0x70,span(tag("")),6000));
    assert(panel.server(6000).find("\"title\"")==Bytes::npos);
    assert(panel.receive(0x6e,span(tag("late-sub")),6001));
    assert(panel.server(6002).find("late-sub")!=Bytes::npos);
    assert(panel.receive(0x0e,span(byte(0)),6003));
    assert(panel.server(6004).find("late-sub")==Bytes::npos);

    const Bytes font="hud:"+Bytes(68,'x');
    auto rich=[&](const Bytes& token) {
        return byte(10)+text("text",gradient(24)+token)+text("font",font)+byte(0);
    };
    // The full board fits by itself, but not alongside two temporary labels.
    assert(panel.receive(0x68,span(objective("m","temporary")),6100));
    assert(panel.receive(0x60,span(var(1)+str("m")),6100));
    for (int i=0;i<13;++i) {
        auto row=str(std::to_string(i))+str("m")+var(i)+byte(1)+rich("row")+byte(0);
        assert(panel.receive(0x6c,span(row),6100));
    }
    auto original=panel.server(6100);
    assert(original.size()>24576 && original.size()<32768);
    assert(panel.receive(0x6e,span(rich("temporary-sub")),6101));
    assert(panel.receive(0x70,span(rich("temporary-main")),6101));
    auto compressed=panel.server(6102);
    assert(compressed.size()<=32768 && compressed.find("temporary-sub")!=Bytes::npos);
    assert(panel.server(11101)==original);
    panel.clear();
    auto add=[&](int i,uint32_t progress) {
        Bytes key(16,char('a'+i));
        auto data=key+var(0)+rich("bar"+std::to_string(i))+fixed(progress)+var(3)+var(2)+byte(0);
        assert(panel.receive(0x09,span(data),7000));
    };
    for (int i=0;i<9;++i) add(i,i==2 ? 0 : 0x3f000000);
    auto view=panel.server(7000);
    assert(view.find("bar2")==Bytes::npos && view.find("bar8")!=Bytes::npos);
    assert(view.find("bar0")!=Bytes::npos && view.find("bar7")!=Bytes::npos);
    assert(panel.receive(0x09,span(Bytes(16,'i')+var(2)+fixed(0x3f400000)),7001));
    assert(panel.receive(0x68,span(objective("m","sidebar")),7001));
    assert(panel.receive(0x60,span(var(1)+str("m")),7001));
    for (int i=0;i<15;++i) {
        const auto id=std::to_string(i);
        auto row=str(id)+str("m")+var(i)+byte(1)+rich("row-"+id+"!")+
                 byte(1)+var(2)+rich("score-"+id+"!");
        assert(panel.receive(0x6c,span(row),7001));
    }
    assert(panel.receive(0x78,span(rich("header!")+rich("footer!")),7001));
    assert(panel.receive(0x55,span(rich("action!")),7002));
    assert(panel.receive(0x6e,span(rich("subtitle!")),7002));
    assert(panel.receive(0x70,span(rich("title!")),7002));
    view=panel.server(7003);
    assert(view.size()<=32768 && view.find(font)!=Bytes::npos);
    for (int i=0;i<15;++i) {
        const auto id=std::to_string(i);
        assert(view.find("row-"+id+"!")!=Bytes::npos);
        assert(view.find("score-"+id+"!")!=Bytes::npos);
    }
    for (auto marker:{"sidebar","header!","footer!","action!","subtitle!","字title!","bar8","750,3,2"})
        assert(view.find(marker)!=Bytes::npos);
    assert(panel.server(7003)==view);
    panel.clear();
    assert(panel.server(7004)=="{\"board\":null,\"bars\":[],\"header\":[],\"footer\":[]}");
}
} // namespace
int main() {
    components();
    rich_text();
    scoreboard();
    board_limits();
    breathing();
    panel();
    panel_limits();
    std::puts("HUD text + scoreboard OK");
}
