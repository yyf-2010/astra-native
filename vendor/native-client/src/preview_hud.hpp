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
    void meters(const View& v) const {
        constexpr auto red=rgb(0xff727b), amber=rgb(0xffbd61), green=rgb(0x80eabb);
        rect(0,608,960,32,rgb(0x0c1723));
        // Ten units with an independent half fill. The number in the middle
        // is personal experience, never a guessed server rank.
        for (int i=0;i<20;++i) {
            const int x=48+i*14+i/2*4;
            rect(x,618,14,12,v.health>i ? red : rgb(0x422f3e));
            rect(960-x-14,618,14,12,v.food>i ? amber : rgb(0x453a33));
            if (v.health>i) rect(x,618,14,2,rgb(0xffafaa));
            if (v.food>i) rect(960-x-14,618,14,2,rgb(0xffde87));
        }
        rect(18,622,18,6,red);
        rect(24,616,6,18,red);
        for (int j=0;j<5;++j) rect(924+2*j,618+2*j,12,2,amber);
        rect(936,628,4,4,amber);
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
