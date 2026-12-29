#pragma once

#include "live_wire.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace astra {
inline std::string json_string(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 2);
    result.push_back('"');
    for (unsigned char c : value) {
        switch (c) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\b': result += "\\b"; break;
        case '\f': result += "\\f"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (c < 0x20) {
                char escaped[7];
                std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                result += escaped;
            } else {
                result.push_back(char(c));
            }
        }
    }
    result.push_back('"');
    return result;
}

namespace hud {
using mc::live::In;
using SV = std::string_view;
constexpr std::array<SV,16> dyes{
    "000000","0000aa","00aa00","00aaaa","aa0000","aa00aa","ffaa00","aaaaaa",
    "555555","5555ff","55ff55","55ffff","ff5555","ff55ff","ffff55","ffffff"};
constexpr std::array<SV,16> names{
    "black","dark_blue","dark_green","dark_aqua","dark_red","dark_purple","gold","gray",
    "dark_gray","blue","green","aqua","red","light_purple","yellow","white"};
inline int digit(char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}

struct Style {
    std::string color, font;
    unsigned flags=0;
    bool operator==(const Style&) const = default;
    void tint(SV value) {
        if (value=="reset") { color.clear(); return; }
        if (value.size()==7 && value.front()=='#' &&
            std::all_of(value.begin()+1,value.end(),[](char c){return digit(c)>=0;})) {
            color=value.substr(1); return;
        }
        for (size_t i=0;i<names.size();++i) if (names[i]==value) { color=dyes[i]; return; }
    }
    void face(SV name) {
        if (name.empty() || name.size()>72 || name.find("..")!=SV::npos ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_:/.-")!=SV::npos) return;
        font=name.find(':')==SV::npos ? "minecraft:"+std::string(name) : std::string(name);
        if (font=="minecraft:default") font.clear();
    }
};
struct Run { std::string text; Style style; };

// Decode both ordinary UTF-8 and the paired UTF-16 surrogates used in Java
// NBT strings. Omit invalid bytes, control characters and bidi overrides.
inline uint32_t scalar(SV s, size_t& i) {
    const uint8_t c=s[i++];
    if (c<128) return c;
    int n=c<194 ? 0 : c<224 ? 1 : c<240 ? 2 : c<245 ? 3 : 0;
    if (!n || size_t(n)>s.size()-i) return 0;
    uint32_t u=c & (0x7f>>(n+1));
    for (int j=0;j<n;++j) {
        const uint8_t b=s[i];
        if ((b&0xc0)!=0x80) return 0;
        u=u*64+(b&63); ++i;
    }
    if ((n==2 && u<0x800) || (n==3 && u<0x10000) || u>0x10ffff) return 0;
    return u;
}
inline std::string clean(SV value, size_t limit=512) {
    std::string out;
    out.reserve(std::min(value.size(),limit));
    for (size_t i=0; i<value.size() && out.size()<limit;) {
        const size_t start=i;
        uint32_t u=scalar(value,i);
        if (u>=0xd800 && u<=0xdbff && i<value.size()) {
            size_t j=i;
            const uint32_t low=scalar(value,j);
            if (low>=0xdc00 && low<=0xdfff) {
                if (out.size()+4>limit) break;
                u=0x10000+((u-0xd800)<<10)+low-0xdc00;
                out+=char(240|(u>>18)); out+=char(128|((u>>12)&63));
                out+=char(128|((u>>6)&63)); out+=char(128|(u&63));
                i=j; continue;
            }
        }
        if (u==10) { out+='\n'; continue; }
        if (u==9 || u==13) { out+=' '; continue; }
        if (u<32 || (u>=127 && u<=159) || (u>=0xd800 && u<=0xdfff) ||
            (u>=0x2028 && u<=0x202e) || (u>=0x2066 && u<=0x2069) || u==0xfeff) continue;
        if (out.size()+i-start>limit) break;
        out.append(value.substr(start,i-start));
    }
    return out;
}

// Run arrays contain only visible text, validated colors, style bits and a
// font identifier. No component can send a command, URL or hover payload.
struct Label {
    static constexpr size_t max_runs=24, max_bytes=512;
    std::vector<Run> runs;
    size_t bytes=0;
    static SV prefix(SV s, size_t n) {
        if (n>=s.size()) return s;
        while (n && (uint8_t(s[n])&192)==128) --n;
        return s.substr(0,n);
    }
    void append(SV s, const Style& style) {
        s=prefix(s,max_bytes-bytes);
        if (s.empty()) return;
        if (runs.size()==max_runs && !(runs.back().style==style)) {
            // Sacrifice one gradient step before losing a name, glyph or suffix.
            size_t merge=max_runs;
            for (size_t i=runs.size()-1;i>0;--i) {
                if (runs[i-1].style.font!=runs[i].style.font) continue;
                merge=i;
                if (i+1<max_runs && runs[i-1].style.flags==runs[i].style.flags) break;
            }
            if (merge<max_runs) {
                runs[merge-1].text+=runs[merge].text;
                runs.erase(runs.begin()+merge);
            }
        }
        if (runs.size()<max_runs && (runs.empty() || !(runs.back().style==style)))
            runs.push_back({{},style});
        runs.back().text+=s; bytes+=s.size();
    }
    void join(const Label& label, SV tint={}, size_t limit=max_bytes) {
        for (const auto& r:label.runs) {
            if (bytes>=limit) break;
            Style st=r.style;
            if (st.color.empty()) st.color=tint;
            auto s=prefix(r.text,limit-bytes);
            append(s,st);
            if (s.size()<r.text.size()) break;
        }
    }
    void text(SV in, const Style& base={}, Style* carry=nullptr) {
        const auto valid=clean(in,max_bytes*2);
        SV value=valid;
        Style style=carry ? *carry : base;
        constexpr SV mark="\xc2\xa7";
        while (!value.empty() && bytes<max_bytes) {
            auto n=value.find(mark);
            append(value.substr(0,n),style);
            if (n==SV::npos || n+3>value.size()) break;
            value.remove_prefix(n+2);
            if (uint8_t(value[0])>=128) continue;
            const char c=char(value[0]|32);
            value.remove_prefix(1);
            int idx=digit(c);
            if (idx>=0) { style.color=dyes[idx]; style.flags=0; }
            else if (c=='x' && value.size()>=18) {
                std::string hex;
                for (size_t k=0;k<18;k+=3) {
                    if (value.substr(k,2)!=mark || digit(value[k+2])<0) break;
                    hex+=value[k+2];
                }
                if (hex.size()==6) { style.color=hex; style.flags=0; value.remove_prefix(18); }
            } else if (c=='l') style.flags|=1;
            else if (c=='o') style.flags|=2;
            else if (c=='n') style.flags|=4;
            else if (c=='m') style.flags|=8;
            else if (c=='r') style=base;
        }
        if (carry) *carry=style;
    }
    std::string json(size_t budget=SV::npos) const {
        std::string out="[";
        for (const auto& r:runs) {
            if (out.size()>1) out+=',';
            out+='['; out+=json_string(r.text);
            if (!r.style.color.empty() || r.style.flags || !r.style.font.empty()) {
                out+=','; out+=json_string(r.style.color);
                if (r.style.flags || !r.style.font.empty()) {
                    out+=','; out+=std::to_string(r.style.flags);
                    if (!r.style.font.empty()) { out+=','; out+=json_string(r.style.font); }
                }
            }
            out+=']';
        }
        out+=']';
        if (out.size()<=budget) return out;
        if (budget<6) return "[]";
        // Only oversized samples need this path. Preserve custom glyph fonts
        // across color gradients before resorting to bounded plain text.
        Label compact;
        for (const auto& r:runs) {
            Style st;
            st.font=r.style.font;
            compact.append(r.text,st);
        }
        out=compact.json();
        if (out.size()<=budget) return out;
        std::string plain;
        for (const auto& r:runs) plain+=r.text;
        // Reserve the brackets and quotes, then fit whole UTF-8 scalars.
        size_t room=budget-6, n=0;
        for (unsigned char c:plain) {
            const size_t cost=(c=='"' || c=='\\' || c=='\n') ? 2 : c<32 ? 6 : 1;
            if (cost>room) break;
            room-=cost; ++n;
        }
        return "[["+json_string(prefix(plain,n))+"]]";
    }
};

// Read components without depending on compound field order. Capture only
// bounded sub-spans of the packet, then visit the visible children with the
// parent's final style. Unknown metadata is skipped by the P4 NBT scanner.
struct Component {
    struct Part { uint8_t type=0; In input{nullptr,0}; };
    static constexpr int32_t max_list=192;
    unsigned nodes=0;

    static bool face_field(In& r, Style& st) {
        for (;;) {
            uint8_t kind;
            if (!r.byte(kind)) return false;
            if (!kind) return true;
            SV k,val;
            if (!r.tag_string(k)) return false;
            if (kind==8 && (k=="id" || k=="font")) {
                if (!r.tag_string(val)) return false;
                st.face(val);
            } else if (!r.payload(kind)) return false;
        }
    }
    static bool list_header(In& r, uint8_t& sub, int32_t& n) {
        return r.byte(sub) && sub<=12 && r.fixed(n) && n>=0 && n<=max_list && (sub || !n);
    }
    bool format(SV pattern, Part args, const Style& base, Label& out, unsigned depth) {
        // Keep spans, not a separate rich label for every argument. All visits
        // including repeated indices share the component's node/depth limits.
        std::vector<In> values;
        uint8_t sub=0;
        if (args.type) {
            int32_t n;
            auto& r=args.input;
            if (args.type!=9 || !list_header(r,sub,n)) return false;
            values.reserve(n);
            for (int i=0;i<n;++i) {
                const auto before=r;
                if (!r.payload(sub)) return false;
                values.push_back({before.p,before.n-r.n});
            }
        }
        Style current=base;
        size_t start=0,next=0;
        for (size_t i=0;i<pattern.size() && out.bytes<Label::max_bytes;++i) {
            if (pattern[i]!='%' || i+1==pattern.size()) continue;
            size_t end=i+1, index=next;
            const bool percent=pattern[end]=='%';
            if (!percent) {
                if (pattern[end]>='0' && pattern[end]<='9') {
                    size_t number=0;
                    while (end<pattern.size() && pattern[end]>='0' && pattern[end]<='9') {
                        number=std::min<size_t>(max_list+1,number*10+size_t(pattern[end]-'0'));
                        ++end;
                    }
                    if (!number || end>=pattern.size() || pattern[end++]!='$') continue;
                    index=number-1;
                }
                if (end>=pattern.size() || pattern[end]!='s' || index>=values.size()) continue;
                if (end==i+1) ++next;
            }
            out.text(pattern.substr(start,i-start),base,&current);
            if (percent) out.append("%",current);
            else {
                auto arg=values[index];
                if (!visit(arg,sub,current,out,depth+2,nullptr,true) || arg.n) return false;
            }
            i=end;
            start=end+1;
        }
        out.text(pattern.substr(start),base,&current);
        return true;
    }
    bool visit(In& r, uint8_t kind, Style st, Label& out, unsigned depth, Style* style_out=nullptr,
               bool list_item=false) {
        if (depth>=12 || ++nodes>384) return false;
        if (list_item && kind==3) {
            int32_t value;
            if (!r.fixed(value)) return false;
            out.text(std::to_string(value),st);
            return true;
        }
        if (kind==8) {
            SV text;
            if (!r.tag_string(text)) return false;
            out.text(text,st);
            return true;
        }
        if (kind==9) {
            uint8_t sub; int32_t n;
            if (!list_header(r,sub,n)) return false;
            for (int i=0;i<n;i++) {
                if (!visit(r,sub,st,out,depth+1,nullptr,true)) return false;
            }
            return true;
        }
        if (kind!=10) return false;
        SV text,translation,fallback,keybind;
        Part extra,arguments;
        bool first=list_item;
        for (;;) {
            uint8_t type;
            if (!r.byte(type)) return false;
            if (!type) break;
            SV name,value;
            if (!r.tag_string(name)) return false;
            // A heterogeneous NBT list wraps scalars and nested lists in a
            // singleton compound with an empty key. Never expose metadata.
            const bool wrapper=first && name.empty();
            first=false;
            if (wrapper && (type==9 || type==10 || type==3)) {
                auto wrapped=r;
                if (!r.payload(type)) return false;
                if (r.n && *r.p==0) {
                    return r.skip(1) && visit(wrapped,type,st,out,depth+1,nullptr,true);
                }
            } else if (type==8) {
                if (!r.tag_string(value)) return false;
                if (name=="text" || (wrapper && r.n && *r.p==0)) text=value;
                else if (name=="color") st.tint(value);
                else if (name=="font") st.face(value);
                else if (name=="translate") translation=value;
                else if (name=="fallback") fallback=value;
                else if (name=="keybind") keybind=value;
            } else if (type==1) {
                uint8_t on;
                if (!r.byte(on)) return false;
                unsigned flag=name=="bold"?1:name=="italic"?2:name=="underlined"?4:name=="strikethrough"?8:0;
                if (on) st.flags|=flag; else st.flags&=~flag;
            } else if (type==10 && name=="font") {
                if (!face_field(r,st)) return false;
            } else {
                const auto before=r;
                if (type>12 || !r.payload(type)) return false;
                if (name=="extra" || name=="with") {
                    Part& part=name=="extra" ? extra : arguments;
                    part={type,{before.p,before.n-r.n}};
                }
            }
        }
        if (style_out) *style_out=st;
        if (!text.empty()) out.text(text,st);
        else if (!translation.empty()) {
            if (fallback.empty() && arguments.type && translation.find('%')==SV::npos) {
                if (!visit(arguments.input,arguments.type,st,out,depth+1)) return false;
            } else if (!format(fallback.empty()?translation:fallback,arguments,st,out,depth)) return false;
        } else if (!keybind.empty()) out.text(keybind,st);
        return !extra.type || visit(extra.input,extra.type,st,out,depth+1);
    }
    static bool read(In& r, Label& out, Style* style=nullptr) {
        uint8_t type;
        return r.byte(type) && Component{}.visit(r,type,{},out,0,style);
    }
};
} // namespace hud
} // namespace astra
