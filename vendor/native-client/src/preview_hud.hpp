#pragma once
#include "item_preview.hpp"
#include "scene.hpp"
#include <algorithm>
#include <cmath>

namespace mc::live {

// Only the negotiated desktop view uses these decorations. Draw at output
// resolution and keep the P4 inventory's exact 240x180 hit targets and atlas.
struct PreviewHud {
    uint16_t* pixels;
    static constexpr int width=Renderer::width, scale=Renderer::scale;
    static constexpr uint16_t rgb(unsigned c) {
        return uint16_t(((c >> 8) & 0xf800) | ((c >> 5) & 0x7e0) | ((c >> 3) & 31));
    }
    // Coordinates are in the 960x720 design grid. Round both edges together
    // to avoid cracks at half scale. All rectangles have fixed layout bounds.
    static constexpr int px(int n) { return (n*scale+2)/4; }
    void rect(int x,int y,int w,int h,uint16_t color) const {
        const int left=px(x), right=px(x+w);
        for (int row=px(y); row<px(y+h); ++row)
            std::fill(pixels+row*width+left,pixels+row*width+right,color);
    }
    void cell(int x,int y,int w,int h,uint16_t color) const {
        rect(x+4,y,w-8,2,color);
        rect(x+2,y+2,w-4,2,color);
        rect(x,y+4,w,h-8,color);
        rect(x+2,y+h-4,w-4,2,color);
        rect(x+4,y+h-2,w-8,2,color);
    }
    void digit(int x,int y,unsigned n,uint16_t ink) const {
        // Compact 5x7 numerals plus G for the original off-hand binding.
        constexpr uint8_t strokes[][7]={
            {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
            {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
            {6,8,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
            {14,17,17,15,1,2,12}, {14,17,16,23,17,17,14}
        };
        for (int j=0;j<7;++j)
            for (int i=0;i<5;++i)
                if (strokes[n][j] & (16>>i)) rect(x+2*i,y+2*j,2,2,ink);
    }
    void number(int right,int y,unsigned n,uint16_t ink) const {
        do {
            digit(right-10,y,n%10,ink);
            right-=12;
            n/=10;
        } while (n);
    }
    void aim(const View& v) const {
        if (!v.camera) {
            constexpr auto dark=rgb(0x102434), ivory=rgb(0xf5fbff);
            for (int side:{-1,1}) {
                const int start=side<0 ? -14 : 4;
                rect(480+start-1,358,12,4,dark);
                rect(478,360+start-1,4,12,dark);
                rect(480+start,359,10,2,ivory);
                rect(479,360+start,2,10,ivory);
            }
        }
        if (v.mining) {
            rect(446,386,68,8,rgb(0x0f1e2c));
            rect(448,388,4*std::min(16,int(v.mining)),4,rgb(0xffcc69));
        }
    }
    void breath(int air) const {
        // The server owns the clock, including Respiration, bubble columns
        // and recovery. Show partial bubbles without predicting a timeout.
        constexpr auto edge=rgb(0x102331), empty=rgb(0x263a49);
        const auto water=air<=60 ? rgb(0xff9067) : rgb(0x42c8ff);
        const auto light=air<=60 ? rgb(0xffdfac) : rgb(0xb9f3ff);
        for (int i=0;i<10;++i) {
            const int x=886-32*i;
            const int n=std::clamp(air-30*i,0,30);
            cell(x,576,24,24,edge);
            cell(x+2,578,20,20,n ? light : air<=0 ? water : rgb(0x688298));
            for (int line=0;line<8;++line) {
                const int dx=line==0 || line==7 ? 4 : line==1 || line==6 ? 2 : 0;
                rect(x+4+dx,580+line*2,16-2*dx,2,n*8>30*(7-line) ? water : empty);
            }
            if (n) {
                rect(x+8,582,4,2,rgb(0xf1feff));
                rect(x+6,584,2,4,light);
            }
        }
    }
    // The local desktop preview and older viewers use RGB565. Rasterize the
    // curved icons once, then blit them without evaluating paths per frame.
    // The browser-drawn hotbar bypasses this function entirely.
    struct Vitals {
        static constexpr int side=8*scale;
        struct Tile {
            uint16_t pixels[side][side];
        };
        Tile hearts[3], meals[3], gold;
        uint8_t phase[side][side];
        static unsigned heart(float x,float y,bool lit) {
            const float u=std::abs(x);
            auto inside=[&](float r) {
                const float dx=u-5.4f,dy=y+3.4f;
                return dx*dx+dy*dy<r*r ||
                    (y>=-3.4f && dy>=dx && u+y<2.f+1.4142f*r);
            };
            if (!inside(7.2f)) return 0x0c1723;
            if (!inside(5.9f)) return lit ? 0xff9098 : 0x865362;
            if (!lit) return 0x442c40;
            if ((x+6)*(x+6)+(y+6)*(y+6)<3.7f) return 0xffefea;
            return y>4 ? 0xc82550 : y>-2 ? 0xf83f61 : 0xff6878;
        }
        static unsigned meal(float x,float y,bool lit) {
            // Local coordinates along the bone and across the roast.
            const float u=(x-y)*.7071f, v=(x+y)*.7071f;
            const float a=u-3.2f, b=u+8, c=std::abs(v)-1.6f;
            const float meat=a*a/53+v*v/39;
            if (meat<1 || (u>=-6 && u<0 && std::abs(v)<4+.35f*u)) {
                if (!lit) return 0x785645;
                if (v< -2 && u>1 && u<6 && meat<.7f) return 0xffedb5;
                if (v>2 || u< -3) return 0xbb5028;
                return v> -1 ? 0xed732c : 0xffaa41;
            }
            if ((u>=-8 && u<0 && std::abs(v)<1.6f) || b*b+c*c<4.5f)
                return lit ? 0xffecd1 : 0x877267;
            return 0x0c1723;
        }
        Vitals() {
            for (int j=0;j<side;++j) for (int i=0;i<side;++i) {
                const float angle=std::atan2(i+.5f-side/2,side/2-j-.5f);
                phase[j][i]=uint8_t((angle<0 ? angle+6.2831853f : angle)*(20/6.2831853f));
                auto sample=[&](auto paint) {
                    unsigned r=0,g=0,b=0;
                    for (int sy=0;sy<4;++sy) for (int sx=0;sx<4;++sx) {
                        const float x=(4*i+sx+.5f)/scale-16, y=(4*j+sy+.5f)/scale-16;
                        const unsigned col=paint(x,y);
                        r+=col>>16; g+=(col>>8)&255; b+=col&255;
                    }
                    return rgb((r/16)<<16 | (g/16)<<8 | b/16);
                };
                for (int k=0;k<3;++k) {
                    hearts[k].pixels[j][i]=sample([&](float x,float y){return heart(x,y,k==2 || (k==1 && x<0));});
                    meals[k].pixels[j][i]=sample([&](float x,float y){return meal(x,y,k==2 || (k==1 && x>=0));});
                }
                gold.pixels[j][i]=sample([](float x,float y) {
                    const float d=x*x+y*y;
                    return d>=144 && d<=210.25f ? (y<0 ? 0xffea85u : 0xffb62fu) : 0x0c1723u;
                });
            }
        }
    };
    void vitals(const View& v) const {
        static const Vitals art;
        const int hp=std::isfinite(v.health) ? int(std::ceil(std::clamp(v.health,0.f,20.f))) : 0;
        const int food=std::clamp(v.food,0,20);
        number(hp>=10 ? 36 : 30,617,hp,rgb(0xff9ca5));
        number(food>=10 ? 946 : 940,617,food,rgb(0xffcc82));
        for (int i=0;i<10;++i) {
            const auto& heart=art.hearts[std::clamp(hp-2*i,0,2)];
            const auto& meal=art.meals[std::clamp(food-2*i,0,2)];
            const int fill=std::clamp(v.saturation10,0,10*food)-20*i;
            for (int j=0;j<Vitals::side;++j) {
                auto* row=pixels+(px(608)+j)*width;
                std::copy_n(heart.pixels[j],Vitals::side,row+px(44+32*i));
                auto* dst=row+px(884-32*i);
                std::copy_n(meal.pixels[j],Vitals::side,dst);
                if (fill>0) for (int k=0;k<Vitals::side;++k) {
                    const auto color=art.gold.pixels[j][k];
                    if (color!=rgb(0x0c1723) && art.phase[j][k]<fill) dst[k]=color;
                }
            }
        }
    }
    void meters(const View& v) const {
        constexpr auto green=rgb(0x80eabb);
        rect(0,608,960,32,rgb(0x0c1723));
        vitals(v);
        if (v.show_air()) breath(v.air);
        if (!v.experience_known) return;
        const unsigned level=unsigned(std::max(0,v.level));
        int digits=1;
        for (auto n=level;n>=10;n/=10) ++digits;
        number(479+6*digits,612,level,green);
        const float xp=std::isfinite(v.experience) ? std::clamp(v.experience,0.f,1.f) : 0;
        rect(394,630,172,4,rgb(0x244145));
        rect(394,630,int(172*xp),4,green);
    }
    void draw(const Inventory& inv,const View& v,bool survival,PreviewSlots& icons) const {
        aim(v);
        if (survival) meters(v);
        constexpr auto mint=rgb(0x72e6c1), gold=rgb(0xffcb74);
        rect(0,640,960,80,rgb(0x0c1723));
        for (int i=-1;i<9;++i) {
            const int left=i<0 ? 2 : 25+i*23, x=4*left, w=i<0 ? 84 : 88;
            const auto& item=i<0 ? inv.slot(45) : inv.hotbar(i);
            const bool selected=i>=0 && inv.selected()==i;
            const uint16_t edge=selected ? gold : i<0 ? rgb(0x398976) : rgb(0x34495c);
            cell(x,644,w,72,edge);
            const int rim=selected ? 3 : 2;
            cell(x+rim,644+rim,w-2*rim,72-2*rim,selected ? rgb(0x353331) :
                 i<0 ? rgb(0x183638) : rgb(0x182838));
            // The stacked-item crop starts at y=648 (logical row 162).
            if (selected) rect(x+w/2-12,644,24,4,gold);
            digit(x+8,692,i<0 ? 10u : unsigned(i+1),selected ? gold : i<0 ? mint : rgb(0x9eb0c3));
            if (item.empty()) continue;
            icons.add(item,left,161,w/4,18);
            if (item.enchanted) {
                rect(x+w-14,650,3,11,rgb(0xd899ff));
                rect(x+w-18,654,11,3,rgb(0xe4b4ff));
            }
            if (item.max_damage>0 && item.damage>0) {
                const auto remaining=std::max(0,item.max_damage-item.damage);
                const int fill=int(int64_t(w-16)*remaining/item.max_damage);
                rect(x+8,708,w-16,3,rgb(0x743f45));
                rect(x+8,708,fill,3,fill<16 ? rgb(0xff846e) : mint);
            }
        }
        icons.paint(pixels,scale);
        for (size_t j=0;j<icons.count;++j) {
            const auto& c=icons.slots[j];
            if (c.item->count<2) continue;
            const unsigned n=unsigned(std::min(999,c.item->count));
            const int right=(c.x+c.w)*4-8;
            number(right+2,694,n,rgb(0x0c1723));
            number(right,692,n,0xffff);
        }
    }
};
} // namespace mc::live
