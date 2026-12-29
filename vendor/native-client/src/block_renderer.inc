// Included in renderer.cpp after Renderer::Data. Model faces are visual
// geometry, independent of collision boxes and the navigation surface.
void Renderer::Data::draw_model(const Voxel& b,const BlockAtlas::State& model,unsigned exposed) {
    const auto& atlas=*preview_blocks;
    unsigned checked=model.opaque() ? 63 : 0;
    for (unsigned i=0;i<model.count;++i) {
        const auto& m=atlas.models[atlas.refs[model.first+i]];
        const auto* faces=atlas.faces+m.first();
        for (unsigned j=0;j<m.count;++j) {
            const auto& q=faces[j];
            if (q.cull) {
                const unsigned d=q.cull-1u, bit=1u<<d;
                if (!(checked&bit)) {
                    checked|=bit;
                    const uint16_t neighbor=state(b.cell.step(d>>1,(d&1) ? 1 : -1));
                    if (neighbor && neighbor!=UINT16_MAX && (info(neighbor).opaque ||
                        (b.visual.material==Material::Glass && full_cube(b.visual) &&
                         block_model(neighbor)==&model))) exposed&=~bit;
                }
                if (!(exposed&bit)) continue;
            }
            model_face(b,q);
        }
    }
}

void Renderer::Data::model_face(const Voxel& b,const BlockAtlas::Quad& q) {
    const auto xyz=[](const BlockAtlas::Vertex& p) {
        return Vec{float(p.x),float(p.y),float(p.z)}*(1.f/256);
    };
    const Vec start=xyz(q.p[0]);
    const Vec a=xyz(q.p[1])-start, d=xyz(q.p[3])-start;
    const Vec n{a.y*d.z-a.z*d.y,a.z*d.x-a.x*d.z,a.x*d.y-a.y*d.x};
    const Vec p=b.origin+start;
    const float plane=n.dot(p);
    if (plane>=0 && (!q.double_sided() || plane==0)) return;
    const float det=n.dot(n);
    if (!(det>0)) return;
    // Reconstruct the fourth corner on the face plane. This keeps near
    // clipping convex even when independent vertex rounding differed by 1.
    const Vec quad[]={cam.turn(p),cam.turn(p+a),cam.turn(p+(a+d)),cam.turn(p+d)};
    if (!scan.project(quad)) return;

    const float dn=n.dot(cam.dx);
    const float distance=std::abs(plane);
    // Do not sample any texture or light data for an entirely covered face.
    // Equality is important for coplanar overlays such as the grassy side.
    for (;scan.first<scan.last;++scan.first) {
        const int y=scan.first;
        const int l=scan.edge[0][y],r=scan.edge[1][y];
        int x=std::min(l,r);
        const int last=std::max(l,r);
        const float* depths=zbuf+y*w;
        const float initial=n.dot(cam.row[y]);
        while (x<last && std::abs(initial+dn*x)*depths[x]<distance) ++x;
        if (x<last) { scan.edge[l>r][y]=uint16_t(x); break; }
    }
    if (scan.first==scan.last) return;

    // Dual tangents map a point on the plane to texture space, including
    // rotated and rescaled elements, UV-lock, mirrored and cropped faces.
    const float ab=a.dot(d);
    const Vec ga=(a*d.dot(d)-d*ab)*(1.f/(16*det));
    const Vec gd=(d*a.dot(a)-a*ab)*(1.f/(16*det));
    const Vec u=ga*float(q.p[1].u-q.p[0].u)+gd*float(q.p[3].u-q.p[0].u);
    const Vec v=ga*float(q.p[1].v-q.p[0].v)+gd*float(q.p[3].v-q.p[0].v);
    const float ou=q.p[0].u/16.f-u.dot(p), ov=q.p[0].v/16.f-v.dot(p);
    const float du=u.dot(cam.dx), dv=v.dot(cam.dx);
    bool repeat=false;
    for (const auto& t:q.p) repeat|=unsigned(t.u)>256 || unsigned(t.v)>256;
    const auto* motion=moving_tile(q.tile);
    const auto& tile=motion ? *motion : preview_blocks->tiles[q.tile];

    const Vec center=p+(a+d)*.5f;
    const float dist2=center.dot(center);
    int axis=std::abs(n.x)>std::abs(n.z) ? 0 : 2;
    if (std::abs(n.y)>std::abs(n[axis])) axis=1;
    const int sign=(plane<0 ? n[axis] : -n[axis])>0 ? 1 : -1;
    const bool boundary=std::abs(n[axis])==n.extent() && start[axis]==(sign>0 ? 1 : 0);
    const Cell light_cell=boundary ? b.cell.step(axis,sign) : b.cell;
    int light=std::max(b.visual.emission,world->light(light_cell.x,light_cell.y,light_cell.z));
    if (light<14 && local_light && local_light->active)
        light=std::max(light,int(local_light->at(light_cell)));
    const int slope=!q.shaded() ? 32 : axis==1 ? (sign>0 ? 32 : 17) :
        axis==0 ? (sign<0 ? 29 : 23) : (sign>0 ? 27 : 24);
    constexpr int ambient=Renderer::scale==1 ? 9 : 13;
    const unsigned shine=unsigned(std::max({ambient*2/3,int(b.visual.emission)*2,
        (slope*(ambient+(light*(32-ambient)+7)/15))>>5}));
    unsigned fog=0;
    if (submerged) fog=unsigned(std::min(32.f,std::sqrt(dist2)*2.6f));
    else if (Renderer::scale>1 && light>6 && b.visual.emission<9 && dist2>324)
        fog=unsigned(std::min(1.f,(dist2-324)/(64*64-324))*(light-6)+.5f);
    const Wide haze=expand(submerged ? deep : mist)*fog;

    // AO belongs to the world-space edge, even when the UVs have rotated.
    const int side=axis==0 ? 2 : 0, up=axis==1 ? 2 : 1;
    unsigned ao=0;
    if (boundary && q.shaded() && !q.translucent() && b.visual.emission<9 && dist2<81) {
        ao=unsigned(closed(light_cell.step(side,-1))) |
           (unsigned(closed(light_cell.step(side,1)))<<1) |
           (unsigned(closed(light_cell.step(up,-1)))<<2) |
           (unsigned(closed(light_cell.step(up,1)))<<3);
    }
    const auto edge=[](float delta,unsigned mask) {
        constexpr uint8_t levels[]={5,3,2,1};
        const int pos=texture_coordinate(delta*16,15);
        return pos<4 && (mask&1) ? levels[pos] : pos>=12 && (mask&2) ? levels[15-pos] : 0;
    };
    // fmod is needed only for exceptional packs with out-of-tile UVs.
    const auto wrap=[](float coord) {
        const float value=std::fmod(coord,16.f);
        return texture_coordinate(value<0 ? value+16 : value,15);
    };
    const auto spans=[&](auto fast,auto fixed) {
        constexpr bool simple=decltype(fast)::value, flat=decltype(fixed)::value;
        for (int y=scan.first;y<scan.last;++y) {
            const int l=scan.edge[0][y],r=scan.edge[1][y];
            if (l==r) continue;
            const int left=std::min(l,r),right=std::max(l,r);
            const Vec ray=cam.row[y];
            const float denominator=n.dot(ray), ru=u.dot(ray), rv=v.dot(ray);
            float z=0;
            if constexpr (flat) {
                if (denominator==0) continue;
                z=plane/denominator;
                if (!(z>=near_z && z<=far_z)) continue;
            }
            float* depths=zbuf+y*w;
            uint16_t* colors=out+y*w;
            for (int x=left;x<right;++x) {
                if constexpr (!flat) {
                    const float den=denominator+x*dn;
                    if (den==0) continue;
                    z=plane/den;
                    if (!(z>=near_z && z<=far_z)) continue;
                }
                const float old=depths[x];
                if (z>old) continue;
                const float tx=ou+(ru+x*du)*z, ty=ov+(rv+x*dv)*z;
                const int sx=simple || !repeat ? texture_coordinate(tx,15) : wrap(tx);
                const int sy=simple || !repeat ? texture_coordinate(ty,15) : wrap(ty);
                const int index=sy*16+sx;
                const unsigned alpha=simple ? 255 : tile.alpha[index];
                if (!alpha) continue;
                unsigned level=shine;
                if constexpr (!simple) {
                    if (ao) {
                        const int shade=edge((ray[side]+x*cam.dx[side])*z-b.origin[side],ao)+
                            edge((ray[up]+x*cam.dx[up])*z-b.origin[up],ao>>2);
                        level-=std::min(level/2,unsigned(shade));
                    }
                }
                uint16_t color=narrow(expand(tile.pixels[index])*level);
                if constexpr (!simple) {
                    if (fog) color=narrow(expand(color)*(32-fog)+haze);
                    if (alpha<255) {
                        const int i=y*w+x;
                        const uint32_t bit=uint32_t(1)<<(i&31);
                        if (!(filter_mask[i>>5]&bit) || z<filters[i].depth) {
                            const unsigned weight=std::clamp((alpha*32+127)/255,1u,31u);
                            filters[i]={z,color,uint8_t(weight)};
                            filter_mask[i>>5]|=bit;
                            filtered=true;
                        }
                        continue;
                    }
                }
                if (old==infinity) {
                    ++covered[y>>2][x>>2];
                    --remaining;
                }
                depths[x]=z;
                colors[x]=color;
            }
        }
    };
    if (!q.cutout() && !repeat && !ao && !fog && !motion) {
        if (dn==0) spans(std::true_type{},std::true_type{});
        else spans(std::true_type{},std::false_type{});
    } else {
        if (dn==0) spans(std::false_type{},std::true_type{});
        else spans(std::false_type{},std::false_type{});
    }
}
