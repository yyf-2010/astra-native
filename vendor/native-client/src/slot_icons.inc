// Included in inventory.cpp so the original P4 sprite and palette stay the
// single source for objects without a texture. Render directly in output
// pixels, after the HUD background has been scaled. Never scale hit boxes.
PreviewSlots::Bounds PreviewSlots::bounds(const Inventory& inv,int index) {
    if (index<0 || index>=inv.slot_count()) return {};
    const auto rect=cell(inv,index,true);
    return {rect.x,rect.y,rect.w,rect.h};
}

const uint16_t* PreviewSlots::texture(const Inventory::Slot& item,uint16_t (&fallback)[49],int& width) {
    const uint16_t* detail=nullptr;
    const auto* tile=preview_icon(item,&detail);
    width=detail ? 16 : tile ? 8 : 7;
    if (detail) return detail;
    if (tile) return tile->texels;
    const auto art=icon_of(item.id);
    const auto& colors=pigments[art.palette];
    for (int row=0;row<7;++row) {
        auto source=sprites[art.shape].row[row];
        for (int col=0;col<7;++col,source>>=2) {
            const unsigned shade=source&3;
            fallback[row*7+col]=shade ? colors[shade-1] : 0;
        }
    }
    return fallback;
}

void PreviewSlots::paint(uint16_t* pixels,int scale) const {
    if (!pixels || scale<1 || scale>ASTRA_RENDER_SCALE) return;
    const int stride=ASTRA_FRAME_WIDTH*scale;
    const int size=(8*scale*6+2)/5; // 120% of the old eight-pixel footprint
    for (size_t i=0;i<count;++i) {
        const auto& c=slots[i];
        const auto& item=*c.item;
        const bool side=c.w==32;
        const int n=side ? c.w*scale : size;
        // Lower resolution streams sample the top left of each block. Align
        // the origin to that grid so a 1x or 2x stream retains the first edge.
        const auto centre=[=](int cells) { return ((cells*scale-n+scale)/(2*scale))*scale; };
        int x=centre(c.w),y=centre(c.h);
        if (!side) {
            // Reserve the stack count, durability, enchantment and key labels.
            if (item.count>1 && c.h==18) y=scale;
            if (item.count>1 && c.h==14) x=scale;
            if (item.enchanted) x=std::min(x,(c.w-5-(n+scale-1)/scale)*scale);
        }
        x+=c.x*scale;
        y+=c.y*scale;
        if (x<0 || y<0 || x+n>stride || y+n>ASTRA_FRAME_HEIGHT*scale) continue;
        uint16_t fallback[49];
        int width;
        const auto* src=texture(item,fallback,width);
        // Point sampling keeps pixel art sharp. Pixel centres are symmetric
        // at every scale, even when 16 source texels map to 38 screen pixels.
        uint8_t sample[32*ASTRA_RENDER_SCALE];
        for (int j=0;j<n;++j) sample[j]=uint8_t((2*j+1)*width/(2*n));
        for (int j=0;j<n;++j) {
            auto* out=pixels+(y+j)*stride+x;
            const auto* row=src+sample[j]*width;
            for (int k=0;k<n;++k)
                if (const uint16_t color=row[sample[k]]) out[k]=color;
        }
    }
}
