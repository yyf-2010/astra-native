// Visual-only models inside spawners and moving blocks share the ordinary
// actor depth buffer. They have no server entity ID and own no ray target.
void draw_decorations(Raster& r,const BlockDecorations& blocks,float camera_yaw,uint32_t ms) {
    using Kind=BlockDecorations::Kind;
    const auto& view=r.view;
    const ObjectBasis basis{camera_axes(view,{1,0,0}),camera_axes(view,{0,1,0}),camera_axes(view,{0,0,1})};
    for (unsigned i=0;i<blocks.count;++i) {
        const auto& b=blocks.items[i];
        const float right=-view.cy*b.x-view.sy*b.z,forward=-view.sy*b.x+view.cy*b.z;
        const Vec center=camera_point(view,right,b.y,forward);
        if (b.kind==Kind::beacon) {
            if (r.filter_pass) continue;
            // Only server-confirmed active beacons. A slim core is depth
            // tested against the real terrain and existing actor geometry.
            const Vec beam=basis.y*far_clip;
            const Vec width{.065f,0,0};
            object_quad(r,center-width*.5f,width,beam,{nullptr,0,nullptr,0xcfff},-1);
            continue;
        }
        if (center.z+1<near_clip || center.z-1>far_clip ||
            std::abs(center.x)>1+(center.z+1)*width/(2*focal) ||
            std::abs(center.y)>1+(center.z+1)*height/(2*focal)) continue;
        if (b.kind==Kind::piston) {
            block_object(r,b.id,center-(basis.x+basis.y+basis.z)*.5f,basis,-1);
            continue;
        }
        if (r.filter_pass || b.id>=model_count) continue;
        auto shape=form(uint8_t(b.id),0,0,2);
        if (!(shape.height>0 && shape.radius>0)) continue;
        const float factor=.49f/std::max(shape.height,2*shape.radius);
        shape.height*=factor;
        shape.radius*=factor;
        const float foot=b.y-shape.height*.5f;
        const float yaw=float(ms%7200)*.05f;
        const int animal=species(b.id);
        MobVariant meta{};
        if (b.id==139 || b.id==153) meta.type=2;
        const auto layer=variant_layer(b.id,meta,preview_layers[b.id]);
        const OutfitColors dye(0);
        const auto emit=[&](const Piece& p) { r.piece(p,-1,dye); };
        if (use_imported(layer,b.id,animal,meta)) {
            draw_layer(layer,view,camera_yaw,right,foot,forward,shape.height,yaw,yaw,0,emit);
        } else if (animal>=0) {
            outfit(view,camera_yaw,right,foot,forward,shape,yaw,yaw,0,animal,emit,
                   nullptr,mob_texture(b.id,animal,meta));
        }
    }
}
