// Render-only primitives. No layer, texture or view transform enters form()
// or ray_target(). Coordinates below are camera right, down and forward.
struct ObjectTexture {
    const uint16_t* pixels=nullptr;
    int edge=16;
    const uint8_t* alpha=nullptr;
    uint16_t flat=0;
    unsigned opacity=255;
};

ObjectTexture icon_texture(const EntityVisual::Icon& item,bool still=false) {
    if (!item.id) return {};
    const uint16_t* hd=nullptr;
    const auto* small=preview_icon(item,&hd,nullptr,still);
    if (hd) return {hd,16};
    return small ? ObjectTexture{small->texels,8} : ObjectTexture{};
}

Vec cross(Vec a,Vec b) {
    return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
}
Vec camera_point(const View& view,float x,float y,float z) {
    return {x,-z*view.sp-y*view.cp,z*view.cp-y*view.sp};
}
Vec camera_axes(const View& view,Vec world) {
    return camera_point(view,-view.cy*world.x-view.sy*world.z,world.y,
                        -view.sy*world.x+view.cy*world.z);
}
Vec rotate(const EntityVisual::Quaternion& q,Vec p) {
    const Vec axis{q.x,q.y,q.z};
    const Vec t=cross(axis,p)*2.f;
    return p+t*q.w+cross(axis,t);
}
struct ObjectBasis {
    Vec x,y,z;
    Vec map(Vec v) const { return x*v.x+y*v.y+z*v.z; }
    ObjectBasis scaled(float s) const { return {x*s,y*s,z*s}; }
};
ObjectBasis oriented(const View& view,float yaw,float pitch) {
    const float a=wrap(yaw)*radians, b=wrap(pitch)*radians;
    const float s=std::sin(a), c=std::cos(a), p=std::sin(b), q=std::cos(b);
    return {camera_axes(view,{c,0,s}),camera_axes(view,{-s*p,q,c*p}),
            camera_axes(view,{-s*q,-p,c*q})};
}

struct DisplayObject {
    Vec origin;
    ObjectBasis axes;
    bool visible;
    uint16_t record=0;
};
uint16_t item_record(const EntityVisual::Icon& item) {
    if (!item.id || !preview_objects.geometry) return 0;
    uint16_t record=0;
    preview_icon(item,nullptr,&record);
    return record;
}
bool has_mesh(uint16_t record) {
    if (!record) return false;
    const auto* mesh=preview_objects.geometry->find(record);
    return mesh && mesh->count;
}
uint16_t mesh_for(const EntityVisual::Icon& item) {
    const auto record=item_record(item);
    return has_mesh(record) ? record : 0;
}
// Pose about an item's geometric centre, then apply the entity transform.
// The box renderer itself expects the lower corner as its origin.
DisplayObject item_pose(uint16_t record,unsigned context,Vec center,const ObjectBasis& basis) {
    const auto* pose=preview_objects.pose(record,context);
    if (!pose) return {};
    const auto column=[&](int i) {
        return basis.map({pose->v[i],pose->v[i+1],pose->v[i+2]});
    };
    ObjectBasis axes{column(0),column(3),column(6)};
    const Vec pivot=center+column(9);
    // Generated sprites also have profiles. They are drawn about their
    // centre; only the block-mesh rasterizer needs a lower-corner origin.
    if (!has_mesh(record)) return {pivot,axes,true};
    return {pivot-(axes.x+axes.y+axes.z)*.5f,axes,true,record};
}
DisplayObject loose_item(uint16_t record,Vec feet,const View& view,int id,uint32_t ms) {
    const float phase=(uint32_t(id)*2654435761u>>24)*(360.f/256);
    const float yaw=(ms%6400)*(360.f/6400)+phase;
    const float lift=.105f+.055f*std::sin((ms%3200)*(360.f/3200)*radians+phase*radians);
    return item_pose(record,7,feet+camera_axes(view,{0,lift,0}),oriented(view,yaw,0));
}
DisplayObject display_object(const EntityVisual& art,Vec anchor,const View& view,
                             float yaw,float pitch,float camera_yaw,float camera_pitch) {
    static constexpr EntityVisual::Display identity{};
    const auto* ptr=std::get_if<EntityVisual::Display>(&art.pose);
    const auto& d=ptr ? *ptr : identity;
    if (!(d.view_range>0) || d.scale.extent()>4096.f ||
        d.translation.extent()>33554432.f) return {};
    const float range=std::min(1.f,d.view_range)*64.f;
    if (range<far_clip && anchor.dot(anchor)>range*range) return {};
    const auto basis=oriented(view,(d.billboard&1) ? camera_yaw+180 : yaw,
                              (d.billboard&2) ? -camera_pitch : pitch);
    // Vanilla display transforms are T * left rotation * scale * right
    // rotation. The result need not be orthogonal, even with unit quaternions.
    const auto transform=[&](Vec p) {
        const auto r=rotate(d.right,p);
        return basis.map(rotate(d.left,{r.x*d.scale.x,r.y*d.scale.y,r.z*d.scale.z}));
    };
    DisplayObject result{anchor+basis.map(d.translation),
                         {transform({1,0,0}),transform({0,1,0}),transform({0,0,1})},true};
    if (!art.item.id) return result; // block displays use the entity axes unchanged
    // Item displays turn the item 180 degrees about its own Y *after*
    // composing the entity transform. Do not rotate the server's translation
    // or interchange the nonuniform scale and either quaternion.
    auto& axes=result.axes;
    if (auto record=item_record(art.item)) {
        const ObjectBasis item{axes.x*-1,axes.y,axes.z*-1};
        return item_pose(record,d.context,result.origin,item);
    }
    // Approximate poses only for legacy sprites with no baked profile.
    switch (d.context) {
    case 1: case 2: // third-person hand
        result.origin=result.origin+(axes.y*3+axes.z)*(1.f/16);
        axes=axes.scaled(.55f);
        break;
    case 5: // head
        result.origin=result.origin+(axes.y*13+axes.z*7)*(1.f/16);
        [[fallthrough]];
    case 8: // fixed
        axes.x=axes.x*-1;
        break;
    case 7: // ground
        result.origin=result.origin+axes.y*.125f;
        axes=axes.scaled(.5f);
        break;
    }
    return result;
}

struct UV {
    float u=0, v=0, du=1, dv=0, eu=0, ev=1;
    bool repeat=false;
    int sample(float t,int edge) const {
        if (repeat) t-=std::floor(t);
        return raster::texture_coordinate(t*edge,edge-1);
    }
};
uint16_t composite565(uint16_t below,uint16_t above,unsigned alpha) {
    const auto channel=[&](unsigned shift,unsigned mask) {
        const auto a=(above>>shift)&mask, b=(below>>shift)&mask;
        return ((a*alpha+b*(255-alpha)+127)/255)<<shift;
    };
    return uint16_t(channel(11,31)|channel(5,63)|channel(0,31));
}

// Perspective-correct textured parallelogram. Reciprocal basis vectors give
// correct UVs for nonuniformly scaled and sheared displays. A transparent
// sample writes neither depth nor the crosshair owner.
void object_quad(Raster& r,Vec start,Vec u,Vec v,ObjectTexture tex,int owner,
                 UV uv={},bool dim=false,int winding=0) {
    const Vec normal=cross(u,v);
    const float plane=start.dot(normal), norm=normal.dot(normal);
    if (!(norm>1e-18f) || !plane || (winding && plane*winding<=0)) return;
    const Vec corners[]={start,start+v,start+v+u,start+u};
    raster::Scan scan;
    scan.top=0;
    scan.bottom=r.rows;
    if (!scan.project(corners)) return;
    const Vec a=cross(v,normal)*(1.f/norm), b=cross(normal,u)*(1.f/norm);
    const float ca=start.dot(a),cb=start.dot(b);
    r.spans(scan,normal,plane,[&](int y,int left,int right) {
        const float down=(y+.5f-height/2)*(1.f/focal);
        const float nz=normal.z+normal.y*down, az=a.z+a.y*down, bz=b.z+b.y*down;
        r.plane_row(y,left,right,normal.x,nz,plane,owner,[&](int k,float side,float t) {
            uint16_t color=tex.flat;
            unsigned alpha=255;
            if (tex.pixels) {
                const float s=(az+a.x*side)*t-ca, f=(bz+b.x*side)*t-cb;
                const int tx=uv.sample(uv.u+s*uv.du+f*uv.eu,tex.edge);
                const int ty=uv.sample(uv.v+s*uv.dv+f*uv.ev,tex.edge);
                const int index=ty*tex.edge+tx;
                color=tex.pixels[index];
                alpha=tex.alpha ? tex.alpha[index] : color ? 255 : 0;
                if (!alpha) return false;
            }
            alpha=std::min(alpha,tex.opacity);
            if (alpha<255 && r.defer_filters) { r.needs_filter=true; return false; }
            if (r.filter_pass || alpha<255) {
                if (alpha<255) r.pixels[k]=composite565(r.pixels[k],r.shade(color,dim),alpha);
                return false;
            }
            r.pixels[k]=r.shade(color,dim);
            return true;
        },[&](int k,Float4 side,Float4 t) {
            if (r.filter_pass || tex.opacity!=255 || uv.repeat) return false;
            Color4 color;
            if (tex.pixels) {
                const Float4 s=(az+a.x*side)*t-ca, f=(bz+b.x*side)*t-cb;
                const Int4 tx=coordinate((uv.u+s*uv.du+f*uv.eu)*float(tex.edge),tex.edge-1);
                const Int4 ty=coordinate((uv.v+s*uv.dv+f*uv.ev)*float(tex.edge),tex.edge-1);
                const Int4 index=ty*tex.edge+tx;
                if (tex.alpha) {
                    for (int i=0;i<4;++i) if (tex.alpha[index[i]]!=255) return false;
                }
                color=colors4(tex.pixels,index);
                if (!tex.alpha && std::bit_cast<uint64_t>(color==0)) return false;
            } else color=Color4{}+tex.flat;
            color=r.shade(color,dim);
            std::memcpy(r.pixels+k,&color,sizeof(color));
            return true;
        });
    });
}

void panel(Raster& r,Vec center,Vec right,Vec down,ObjectTexture texture,int owner) {
    object_quad(r,center-(right+down)*.5f,right,down,texture,owner);
}

ObjectBasis hanging_axes(const View& view,unsigned facing) {
    constexpr Vec normal[]={{0,-1,0},{0,1,0},{0,0,-1},{0,0,1},{-1,0,0},{1,0,0}};
    const Vec n=normal[facing];
    const Vec right=facing<2 ? Vec{-1,0,0} : cross({0,1,0},n);
    return {camera_axes(view,right),camera_axes(view,cross(n,right)),camera_axes(view,n)};
}

void rigid_layer(Raster& r,const EntityLayer& layer,const ObjectBasis& basis,Vec center,float h,int id) {
    const OutfitColors colors(id);
    for (unsigned i=0;i<layer.count;++i) {
        const auto& p=layer.part(i);
        const BodyAxes axes{{basis.map(p.axes[0]),basis.map(p.axes[1]),basis.map(p.axes[2])}};
        r.piece({axes,center+basis.map(p.center)*h,p.extent*h,Panel::robe,p.pixels,0xffff},id,colors);
    }
}

void block_object(Raster&,uint16_t,Vec,const ObjectBasis&,int,const BlockAtlas* =preview_blocks,bool=false);
void mesh_object(Raster& r,const DisplayObject& d,int owner,bool still=false) {
    if (d.visible && d.record)
        block_object(r,d.record,d.origin,d.axes,owner,preview_objects.geometry,still);
}
void frame(Raster& r,const EntityVisual& art,Vec center,bool glow,bool invisible,int id) {
    const auto wall=hanging_axes(r.view,art.facing);
    const Vec face=wall.z, u=wall.x, v=wall.y*-1;
    // Invisible frames hide the backing, not their contents. Do not turn
    // the remaining server decoration into a new selectable entity.
    if (!invisible && !r.filter_pass) {
        EntityVisual::Icon backing;
        backing.id=glow ? 1225 : 1224;
        const auto texture=icon_texture(backing);
        if (texture.pixels) panel(r,center,u*.75f,v*.75f,texture,id);
        else {
            panel(r,center,u*.75f,v*.75f,{nullptr,0,nullptr,uint16_t(glow ? 0xfec2 : 0xab67)},id);
            panel(r,center+face*.002f,u*.625f,v*.625f,{nullptr,0,nullptr,0x7a67},id);
        }
    }
    const auto item=icon_texture(art.item);
    if (!item.pixels) return;
    const float angle=art.rotation*(45.f*radians), c=std::cos(angle),s=std::sin(angle);
    if (auto record=mesh_for(art.item)) {
        const ObjectBasis basis{u*c+v*s,u*s-v*c,face};
        auto d=item_pose(record,8,center+face*.05f,basis.scaled(.5f));
        // A custom plane can lie entirely behind the frame backing. Move
        // only these planes forward, preserving the normal cube's inset.
        const auto& bank=*preview_objects.geometry;
        const auto& state=bank.states[record];
        float front=-1.e6f;
        for (unsigned i=0;i<state.count && front<.007f;++i) {
            const auto& m=bank.models[bank.refs[state.first+i]];
            for (unsigned j=0;j<m.count && front<.007f;++j)
                for (const auto& p:bank.faces[m.first()+j].p)
                    front=std::max(front,(d.origin-center+d.axes.map(
                        {p.x/256.f,p.y/256.f,p.z/256.f})).dot(face));
        }
        if (front<.007f) d.origin=d.origin+face*(.007f-front);
        mesh_object(r,d,invisible ? -1 : id);
        return;
    }
    panel(r,center+face*.007f,(u*c+v*s)*.5f,(v*c-u*s)*.5f,item,invisible ? -1 : id);
}

const BlockAtlas::State* object_mesh(uint16_t state,const BlockAtlas* bank) {
    const auto* model=bank ? bank->find(state) : nullptr;
    if (!model || model->hidden()) return model;
    // A flat atlas entry can carry a valid tile but only collapsed vertices.
    // Use the directional fallback for both its bounds and its rasterization.
    const auto& atlas=*bank;
    for (unsigned i=0;i<model->count;++i) {
        const auto& m=atlas.models[atlas.refs[model->first+i]];
        for (unsigned j=0;j<m.count;++j) {
            const auto& p=atlas.faces[m.first()+j].p;
            const auto edge=[&](int k) {
                return Vec{float(p[k].x-p[0].x),float(p[k].y-p[0].y),float(p[k].z-p[0].z)};
            };
            if (cross(edge(1),edge(3)).extent()>0) return model;
        }
    }
    return nullptr;
}

void block_object(Raster& r,uint16_t state,Vec origin,const ObjectBasis& axes,int owner,
                  const BlockAtlas* bank,bool still) {
    if (!state) return;
    const auto* model=object_mesh(state,bank);
    if (!model && bank!=preview_blocks) return;
    if (model && model->hidden()) return;
    const float determinant=cross(axes.x,axes.y).dot(axes.z);
    const int winding=determinant<0 ? -1 : 1;
    if (model) {
        // ABQ1 position and UV quanta are both 1/256. Preserve rotated and
        // partial faces instead of stretching every state over a solid box.
        const auto& atlas=*bank;
        const auto point=[&](const BlockAtlas::Vertex& p) {
            return axes.map({p.x/256.f,p.y/256.f,p.z/256.f});
        };
        for (unsigned i=0;i<model->count;++i) {
            const auto& m=atlas.models[atlas.refs[model->first+i]];
            for (unsigned j=0;j<m.count;++j) {
                const auto& q=atlas.faces[m.first()+j];
                const auto* motion=bank==preview_blocks ? moving_tile(q.tile) : moving_object(q.tile,still);
                if (r.filter_pass && !motion && !q.translucent()) continue;
                const auto& tile=motion ? *motion : atlas.tiles[q.tile];
                const auto& a=q.p[0];
                const auto& b=q.p[3];
                const auto& c=q.p[1];
                const Vec base=point(a);
                UV uv{a.u/256.f,a.v/256.f,(b.u-a.u)/256.f,(b.v-a.v)/256.f,
                      (c.u-a.u)/256.f,(c.v-a.v)/256.f};
                for (const auto& p:q.p) uv.repeat|=unsigned(p.u)>256 || unsigned(p.v)>256;
                const bool dim=q.shaded() && (q.cull==1 || q.cull==2 || q.cull==3);
                object_quad(r,origin+base,point(b)-base,point(c)-base,
                            {tile.pixels,16,tile.alpha},owner,uv,dim,q.double_sided() ? 0 : winding);
            }
        }
        return;
    }
    // No baked mesh: retain a directional texture if supplied by a flat
    // atlas, then the existing state pigment. Air and hidden states stay clear.
    const auto visual=block_visual(state);
    const bool water=visual.material==Material::Water, lava=visual.material==Material::Lava;
    const unsigned opacity=water ? 159u : 255u;
    const auto side=[&](int direction,Vec a,Vec u,Vec v) {
        if (water || lava) {
            const bool flow=visual.detail || (direction!=3 && direction!=4);
            if (const auto* fluid=fluid_tile(lava,flow)) {
                object_quad(r,origin+a,u,v,{fluid->pixels,16,fluid->alpha,0,opacity},owner,{},direction<=3,winding);
                return;
            }
        }
        const auto* tile=block_sprite(state,direction);
        const uint16_t fallback=visual.color;
        if (tile || fallback)
            object_quad(r,origin+a,u,v,{tile,16,nullptr,fallback,opacity},owner,{},direction<=3,winding);
    };
    const Vec x=axes.x,z=axes.z;
    const int level=visual.detail<8 ? visual.detail : 0;
    const Vec y=(water || lava) ? axes.y*(float(((8-level)*32+4)/9)/32) : axes.y;
    side(1,y,z,y*-1);
    side(2,x+y+z,z*-1,y*-1);
    side(3,z,x,z*-1);
    side(4,y,x,z);
    side(5,x+y,x*-1,y*-1);
    side(6,y+z,x,y*-1);
}

struct ObjectBounds {
    Vec center, extent;
};
Vec magnitude(Vec v) { return {std::abs(v.x),std::abs(v.y),std::abs(v.z)}; }

DisplayObject falling_object(Vec anchor,const View& view) {
    const auto axes=oriented(view,0,0).scaled(.98f);
    return {anchor-(axes.x+axes.z)*.5f,axes,true};
}

ObjectBounds object_bounds(const DisplayObject& d,uint16_t block) {
    const auto& [x,y,z]=d.axes;
    const auto* bank=d.record ? preview_objects.geometry : preview_blocks;
    if (d.record) block=d.record;
    if (!block) return {d.origin,(magnitude(x)+magnitude(y))*.5f};
    // Quantized multipart models can extend outside the unit block. Include
    // their transformed bounds in both culling and the overlay split.
    if (const auto* state=object_mesh(block,bank); state && state->count && !state->opaque()) {
        const auto& a=*bank;
        if (d.record && preview_objects.bounds) {
            // Transform the validated model boxes without revisiting every
            // face before frustum rejection. Mirroring and shear are allowed.
            Vec lo{},hi{};
            for (unsigned i=0;i<state->count;++i) {
                const auto& b=preview_objects.bounds[a.refs[state->first+i]];
                const Vec c=d.axes.map({float(b.x0+b.x1),float(b.y0+b.y1),float(b.z0+b.z1)});
                const Vec r=magnitude(x)*(b.x1-b.x0)+magnitude(y)*(b.y1-b.y0)+magnitude(z)*(b.z1-b.z0);
                const auto l=c-r,u=c+r;
                lo={std::min(lo.x,l.x),std::min(lo.y,l.y),std::min(lo.z,l.z)};
                hi={std::max(hi.x,u.x),std::max(hi.y,u.y),std::max(hi.z,u.z)};
            }
            return {d.origin+(lo+hi)*(1.f/1024),(hi-lo)*(1.f/1024)};
        }
        Vec lo{},hi{};
        for (unsigned i=0;i<state->count;++i) {
            const auto& m=a.models[a.refs[state->first+i]];
            for (unsigned j=0;j<m.count;++j) {
                for (const auto& p:a.faces[m.first()+j].p) {
                    const Vec c=d.axes.map({p.x/256.f,p.y/256.f,p.z/256.f});
                    lo={std::min(lo.x,c.x),std::min(lo.y,c.y),std::min(lo.z,c.z)};
                    hi={std::max(hi.x,c.x),std::max(hi.y,c.y),std::max(hi.z,c.z)};
                }
            }
        }
        return {d.origin+(lo+hi)*.5f,(hi-lo)*.5f};
    }
    return {d.origin+(x+y+z)*.5f,(magnitude(x)+magnitude(y)+magnitude(z))*.5f};
}

// Clip in camera space, then bound each projected segment by the viewport
// and interpolate reciprocal depth. Lines have no pick volume.
void line_segment(Raster& r,Vec a,Vec b,uint16_t color=0x1082,int stroke=width>=960 ? 2 : 1) {
    if (a.z>b.z) std::swap(a,b);
    if (b.z<near_clip || a.z>far_clip) return;
    if (a.z<near_clip) {
        a=a+(b-a)*((near_clip-a.z)/(b.z-a.z));
        a.z=near_clip;
    }
    if (b.z>far_clip) {
        b=a+(b-a)*((far_clip-a.z)/(b.z-a.z));
        b.z=far_clip;
    }
    const float ax=width*.5f+focal*a.x/a.z, ay=height*.5f+focal*a.y/a.z;
    const float bx=width*.5f+focal*b.x/b.z, by=height*.5f+focal*b.y/b.z;
    const bool horizontal=std::abs(bx-ax)>=std::abs(by-ay);
    const float u=horizontal ? ax : ay, v=horizontal ? bx : by;
    const int limit=horizontal ? r.last_column : r.rows;
    const int first=std::max(horizontal ? r.first_column : 0,
                             raster::limit_ceil(std::min(u,v)-.5f,limit));
    const int end=raster::limit_ceil(std::max(u,v)-.5f,limit);
    for (int i=first;i<end;++i) {
        const float t=(i+.5f-u)/(v-u);
        const float other=horizontal ? ay+(by-ay)*t : ax+(bx-ax)*t;
        if (!(other>=0 && other<(horizontal ? r.rows : width))) continue;
        const float depth=1.f/((1.f-t)/a.z+t/b.z);
        for (int j=0;j<stroke;++j) {
            const int x=horizontal ? i : int(other)+j;
            const int y=horizontal ? int(other)+j : i;
            if (x<r.first_column || x>=r.last_column || y>=r.rows) continue;
            const int k=y*width+x;
            const uint16_t bit=uint16_t(1u<<(k&15));
            if (depth+.0001f>=r.terrain[k] || ((r.written[k>>4]&bit) && depth>=r.depth[k])) continue;
            r.written[k>>4]|=bit;
            r.depth[k]=depth;
            r.pixels[k]=color;
        }
    }
}

// Axis aligned in world space. In particular, an extended swimming arm or a
// raised weapon does not enlarge this box. Keep the terrain depth test even
// for the near-plane crossing edges of large actors.
void collision_box(Raster& r,Vec feet,Form shape,bool local,int stroke) {
    const Vec x=camera_axes(r.view,{shape.radius,0,0});
    const Vec z=camera_axes(r.view,{0,0,shape.radius});
    const Vec rise=camera_axes(r.view,{0,shape.height,0});
    const Vec base[]={feet-x-z,feet+x-z,feet+x+z,feet-x+z};
    const uint16_t color=local ? 0x57db : 0xffff;
    for (int i=0;i<4;++i) {
        const Vec a=base[i],b=base[(i+1)%4];
        line_segment(r,a,b,color,stroke);
        line_segment(r,a+rise,b+rise,color,stroke);
        line_segment(r,a,a+rise,color,stroke);
    }
}

void fishing_line(Raster& r,Vec hook,Vec rod) {
    const Vec delta=rod-hook, up=camera_axes(r.view,{0,1,0});
    const float sag=std::min(.75f,.035f*std::sqrt(delta.dot(delta)));
    Vec last=hook;
    for (int i=1;i<=16;++i) {
        const float t=i*(1.f/16);
        const Vec point=hook+delta*t-up*(4*sag*t*(1-t));
        line_segment(r,last,point);
        last=point;
    }
}

constexpr uint16_t cart_payload(int type) {
    switch (type) {
    case 25: return 3787; // chest
    case 29: return 9773; // command block
    case 56: return 5127; // furnace
    case 65: return 11111; // hopper
    case 122: return 3687; // spawner
    case 133: return tnt_state;
    default: return 0;
    }
}
void carried_block(Raster& r,int kind,uint16_t state,Vec feet,float yaw,int offset,int owner) {
    auto basis=oriented(r.view,yaw,0);
    const bool held=kind==41;
    if (!state && !held) state=cart_payload(kind);
    if (!state) return;
    const float bottom=held ? .86f : .375f+.75f*(offset-8)/16.f;
    const Vec origin=feet+basis.y*bottom+basis.z*(held ? .48f : 0.f);
    basis=basis.scaled(held ? .5f : .75f);
    block_object(r,state,origin-(basis.x+basis.z)*.5f,basis,owner);
}

// Aliases in the original fauna table share a coarse mesh. Use their
// dedicated model when present, except when it would mask a dynamic skin.
bool use_imported(const EntityLayer& layer,int type,int animal,const MobVariant& meta) {
    if (!layer.parts || !layer.count || type==83 || type==155) return false;
    if (animal<0) return true;
    switch (type) {
    case 78: case 134:
        // MOB1 already distinguishes all four coats and the trader blanket.
        return layer.parts!=preview_layers[type].parts || !animal_texture(type,animal,meta.variant);
    case 11: case 21: case 26: case 28: case 30: case 32: case 54: case 57: case 58:
    case 66: case 70: case 100: case 108: case 111: case 139: case 148: case 153:
        // Dedicated variant geometry wins. A static alias must not mask
        // the AMV1 profession, coat, oxidation or age when AVL1 is missing.
        return layer.parts!=preview_layers[type].parts ||
               mob_texture(type,animal,meta)==animal_texture(type,animal,meta.variant);
    case 22: case 38: case 61: case 67: case 91: case 110: case 128: case 146:
    case 10: case 27: case 41: case 80: case 115: case 117: case 121: case 124:
    case 127: case 141: case 150:
        return true;
    default: return false;
    }
}
