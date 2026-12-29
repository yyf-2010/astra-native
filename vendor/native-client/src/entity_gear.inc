// Visual attachments only. Pose and gear never enlarge the interaction shape.
bool has_gear(const EntityVisual& art) {
    const auto* g=std::get_if<EntityVisual::Gear>(&art.pose);
    if (!g) return false;
    if (g->hand[0].id || g->hand[1].id) return true;
    for (const auto& slot:g->worn) if (slot.id) return true;
    return false;
}

float gear_height(int kind,uint8_t pose,uint8_t scale,const EntityVisual& art) {
    if (!scale && kind==5) scale=std::get<EntityVisual::Gear>(art.pose).small ? 1 : 2;
    return form(uint8_t(kind),0,pose,scale).height;
}

ObjectBasis actor_axes(const View& view,float yaw,float pitch=0) {
    auto axes=oriented(view,yaw,pitch);
    axes.x=axes.x*-1; // +X is the actor's right arm.
    return axes;
}

ObjectBasis posed(const ObjectBasis& b,Vec angles) {
    if (!angles.extent()) return b;
    const float x=wrap(angles.x)*radians, y=wrap(angles.y)*radians, z=wrap(angles.z)*radians;
    const Vec right=b.x*std::cos(z)+b.y*std::sin(z), up=b.y*std::cos(z)-b.x*std::sin(z);
    const Vec forward=b.z*std::cos(y)+right*std::sin(y);
    return {right*std::cos(y)-b.z*std::sin(y),
            up*std::cos(x)+forward*std::sin(x),forward*std::cos(x)-up*std::sin(x)};
}

// The stand packs share the same normalized skeleton. Older caches omit
// the arms, so classify its sticks by location instead of part numbers.
void stand_layer(Raster& r,const EntityLayer& layer,const EntityVisual& art,Vec feet,
                 float h,float yaw,int id) {
    static const EntityVisual::Gear neutral{};
    const auto* state=std::get_if<EntityVisual::Gear>(&art.pose);
    const auto& gear=state ? *state : neutral;
    const auto root=actor_axes(r.view,yaw);
    const OutfitColors colors(id);
    for (unsigned i=0;i<layer.count;++i) {
        const auto& p=layer.part(i);
        const bool left=p.center.x<0;
        const float x=std::abs(p.center.x), side=left ? -1.f : 1.f;
        Vec pivot{},angles{};
        if (p.center.y<.1f && x<.03f) {
            if (gear.hide_base) continue;
        } else if (p.center.y>.8f || p.head) {
            pivot={0,23.f/30,0};
            angles=gear.head_pose;
        } else if (x>.14f && p.center.y>.4f) {
            if (!gear.show_arms) continue;
            pivot={side/6,22.f/30,0};
            angles=gear.arm[left];
        } else if (p.center.y<.36f && x>.03f) {
            pivot={side*.06333f,.4f,0};
            angles=gear.leg[left];
        } else {
            pivot={0,23.f/30,0};
            angles=gear.body_pose;
        }
        const auto local=posed(root,angles);
        const Vec center=feet+(root.map(pivot)+local.map(p.center-pivot))*h;
        const BodyAxes axes{{local.map(p.axes[0]),local.map(p.axes[1]),local.map(p.axes[2])}};
        r.piece({axes,center,p.extent*h,Panel::robe,p.pixels,0xffff},id,colors);
    }
}

// The 0.6 high box is a movement constraint, not the size of the model.
// Rotate a full-length skeleton about its waist. Keep all attachments on
// the same joints as the skin, including during entry and exit from water.
struct Swimmer {
    static constexpr float height=1.8f;
    float model_scale;
    Vec root;
    ObjectBasis body,head,arm[2],leg[2];
    bool slim;
    Vec shoulder(bool left) const {
        return {(left ? -1.f : 1.f)*(slim ? .76f : .81f)/6,.727f,0};
    }
    static Vec hip(bool left) { return {left ? -.0575f : .0575f,.35f,0}; }
    Swimmer(const View& view,Vec feet,float yaw,float head_yaw,float pitch,float amount,
            int id,uint32_t ms,bool narrow,float scale) : model_scale(scale),slim(narrow) {
        const float mix=amount*amount*(3.f-2.f*amount);
        const float phase=float((ms+uint32_t(id)*137u)&1023u)*(360.f*radians/1024);
        const float sweep=std::cos(phase);
        const float kick=std::sin(2*phase);
        const float tilt=(81.f+.86f*std::clamp(pitch,-80.f,80.f)+2.f*kick)*mix;
        body=actor_axes(view,yaw,tilt);
        head=actor_axes(view,head_yaw,std::clamp(pitch+12.f*mix,-55.f-25.f*mix,55.f+33.f*mix));
        const Vec up{0,-view.cp,-view.sp};
        root=feet+up*((.9f-.6f*mix)*scale)-body.y*(.9f*scale);
        for (int i=0;i<2;++i) {
            const float sign=i ? -1.f : 1.f;
            // Reach, sweep outwards and recover under the shoulders.
            arm[i]=posed(body,{(4.f-19.f*std::sin(phase))*mix,0,sign*(96.f+66.f*sweep)*mix});
            leg[i]=posed(body,{sign*13.f*kick*mix,0,sign*3.f*mix});
        }
    }
    void draw(Raster& r,int id,const PlayerSkin* skin) const {
        const OutfitColors colors(id);
        auto part=[&](const ObjectBasis& joint,Vec pivot,float offset,Vec extent,Panel panel,int tile) {
            const BodyAxes axes{{joint.x,joint.y,joint.z}};
            const Vec center=root+(body.map(pivot)+joint.y*offset)*(height*model_scale);
            r.piece({axes,center,extent*model_scale,panel,skin ? skin->pixels+tile*384 : nullptr,
                     uint16_t(skin ? 0xffff : 0)},id,colors);
        };
        part(head,{0,.87f,0},0,{.24f,.234f,.24f},Panel::hood,0);
        part(body,{0,.545f,0},0,{.186f,.351f,.216f},Panel::jacket,1);
        for (int i=0;i<2;++i) {
            part(arm[i],shoulder(i),-.177f,{slim ? .04275f : .057f,.3186f,.171f},Panel::sleeve,i ? 2 : 4);
            part(leg[i],hip(i),-.175f,{.1035f,.315f,.183f},Panel::boot,i ? 3 : 5);
        }
    }
};

struct HeldItem { Vec center,right,down; };
HeldItem held_item(const View& view,const EntityVisual::Gear& gear,Vec feet,float h,
                   float yaw,int kind,int slot,const Swimmer* swimmer=nullptr) {
    const auto body=swimmer ? swimmer->body : actor_axes(view,yaw);
    const bool left=gear.left_handed!=bool(slot);
    const auto hand=swimmer ? swimmer->arm[left] : posed(body,gear.arm[left]);
    Vec center=feet+(body.x*(left ? -.20f : .20f)+body.y*.72f-hand.y*.33f+body.z*.16f)*h;
    if (swimmer) center=feet+(body.map(swimmer->shoulder(left))-hand.y*.33f+hand.z*.10f)*h;
    if (kind==54) center=feet+(body.y*.65f+body.z*.65f)*h; // fox muzzle
    const float size=std::clamp(.28f*h,.18f,.65f);
    return {center,hand.x*(left ? -size : size),hand.y*-size};
}

// 774 third-person display transforms are relative to the grip. A server
// can use the off hand to place an entire model behind the shoulders.
DisplayObject hand_object(const View& view,const EntityVisual::Gear& gear,Vec feet,
                          float h,float yaw,int kind,int slot,float size,bool crouching,
                          bool slim,const Swimmer* swimmer=nullptr) {
    if (!gear.hand[slot].id) return {};
    const auto record=mesh_for(gear.hand[slot]);
    const bool left=gear.left_handed!=bool(slot);
    const auto body=swimmer ? swimmer->body : actor_axes(view,yaw);
    const unsigned context=left ? 1 : 2;
    if (!record || (kind!=5 && kind!=83 && kind!=155)) {
        const auto hand=held_item(view,gear,feet,h,yaw,kind,slot,swimmer);
        if (!record) return {hand.center,{hand.right,hand.down*-1,{}},true};
        const auto arm=swimmer ? swimmer->arm[left] : posed(body,gear.arm[left]);
        const ObjectBasis axes{arm.x*-1,arm.y,arm.z};
        return item_pose(record,context,hand.center,axes.scaled(h/1.8f));
    }
    const float side=left ? -1.f : 1.f;
    const float scale=size*(kind==5 ? (gear.small ? .5f : 1.f) : .9375f);
    Vec shoulder;
    ObjectBasis arm;
    if (swimmer) {
        shoulder=feet+body.map(swimmer->shoulder(left))*h;
        arm=swimmer->arm[left];
    } else if (kind==5) {
        shoulder=feet+body.x*(side*5*scale/16)+
                 body.y*(1.501f*size-(gear.small ? 26 : 2)*scale/16);
        arm=posed(body,gear.arm[left]);
    } else {
        const float y=1.501f-(crouching ? 3.2f : 2.f)/16;
        shoulder=feet+body.x*(side*(slim ? 4.5f : 5.f)*scale/16)+
                 body.y*(y*scale-(crouching ? size*.125f : 0));
        // Resting item pose, without idle arm bob. Keep the pack's own
        // rotation separate from the arm or a back piece tilts to the floor.
        arm=posed(body,{(crouching ? .4f/radians : 0.f)-18.f,0,0});
    }
    // Model axes point left, down, back. Applying X(-90) then Y(180)
    // leaves right, forward, up in our basis. Left transforms were already
    // mirrored by the cache compiler. Only the grip translation changes side.
    const ObjectBasis grip{arm.x*scale,arm.z*scale,arm.y*scale};
    return item_pose(record,context,shoulder+grip.map({side/16,.125f,-.625f}),grip);
}

EntityLayer worn_layer(const EntityVisual::Gear& gear,int slot) {
    const auto& piece=gear.worn[slot-2];
    return piece.id ? equipment_layer(piece.id,slot,piece.model) : EntityLayer{};
}

ObjectBasis head_axes(const View& view,const EntityVisual::Gear& gear,int kind,
                      float yaw,float head_yaw,float pitch) {
    // A stand supplies local XYZ joint angles, independent of its torso.
    return posed(actor_axes(view,kind==5 ? yaw : head_yaw,kind==5 ? 0 : pitch),gear.head_pose);
}

// Equipment layers (helmets) have their own geometry. A normal item in the
// same slot instead uses the pack's HEAD transform, even on invisible markers.
DisplayObject head_item(const EntityVisual::Gear& gear,Vec feet,float h,int kind,
                        const ObjectBasis& body,const ObjectBasis& head,bool swimming,bool crouching) {
    if (!gear.head.id || worn_layer(gear,5).count) return {};
    const uint16_t record=item_record(gear.head);
    if (!record) {
        const Vec pivot=swimming ? body.y*.87f : body.y*.75f+head.y*.13f;
        return {feet+(pivot+head.z*.15f)*h,head.scaled(.34f*h),true};
    }
    // Distances in blocks from the rendered root. The stand neck is one
    // model pixel lower. Its small form has a half body but a 3/4 size head.
    // Round the joint position once, after scaling. Rounding the root
    // first can put two coincident attachments on opposite pixel edges.
    constexpr double root=1.501;
    constexpr float avatar_scale=15.f/16;
    float scale=h/1.8f, lift=.25f;
    Vec neck=feet+body.y*(.75f*h);
    if (kind==5) {
        scale=gear.small ? .75f : 1.f;
        neck=feet+body.y*float(root-(gear.small ? 17.f : 1.f)*scale/16);
    } else if (kind==83 || kind==155) {
        scale=avatar_scale;
        // Sneaking lowers both the render origin and the neck joint. In
        // the swim blend, the head centre already follows the tilted spine.
        const float down=crouching ? (2.f+4.2f*scale)/16 : 0.f;
        neck=swimming ? feet+body.y*(.87f*h)-head.y*(lift*scale)
                      : feet+body.y*float(root*scale-down);
    } else if (kind==139 && h>1.f) {
        scale=avatar_scale;
        lift+=1.875f/16;
        neck=feet+body.y*float(root*scale);
    }
    // The resource coordinate system looks back along the head's forward
    // axis. In particular positive display.head Z puts a model behind it.
    const ObjectBasis axes{head.x,head.y,head.z*-1};
    return item_pose(record,5,neck+head.y*(lift*scale),axes.scaled(.625f*scale));
}

void gear_bounds(const EntityVisual::Gear& gear,float h,float half,float& radius,float& vertical) {
    for (int slot=2;slot<=5;++slot) {
        const auto layer=worn_layer(gear,slot);
        if (!layer.parts) continue;
        radius=std::max(radius,h*layer.radius);
        vertical=std::max(vertical,h*layer.vertical+std::abs(h*.5f-half));
    }
}

// Gear files use +X for the wearer's left. Convert the mesh coordinates
// once, before applying the same joint rotation as the stand or actor.
Vec gear_local(Vec v) { return {-v.x,v.y,v.z}; }

void draw_armor(Raster& r,const EntityVisual::Gear& gear,Vec feet,float h,int kind,int owner,
                const ObjectBasis& body,const ObjectBasis& head,const Swimmer* swimmer) {
    const OutfitColors colors(owner);
    uint16_t scratch[6*64];
    for (int slot=2;slot<=5;++slot) {
        const auto layer=worn_layer(gear,slot);
        if (!layer.parts || !layer.count) continue;
        for (unsigned i=0;i<layer.count;++i) {
            const auto& p=layer.part(i);
            const auto role=equipment_part(p);
            ObjectBasis joint=body;
            Vec pivot=gear_local(p.pivot);
            Vec target=pivot;
            switch (role) {
            case GearPart::head:
                joint=head;
                if (swimmer) pivot=target={0,.87f,0};
                if (kind==5 && pivot.y>0) target.y=23.f/30;
                else if (kind==153 && pivot.y>0) target.y=.77f;
                break;
            case GearPart::left_arm: case GearPart::right_arm: {
                const bool left=role==GearPart::left_arm;
                if (swimmer) {
                    joint=swimmer->arm[left];
                    target=swimmer->shoulder(left);
                    break;
                }
                if (kind==5 && pivot.y>0) target={left ? -1.f/6 : 1.f/6,22.f/30,0};
                Vec angles=gear.arm[left];
                if ((kind==38 || kind==67 || kind==150 || kind==153) && preview_layers[kind].parts)
                    angles.x-=90;
                joint=posed(body,angles);
                break;
            }
            case GearPart::left_leg: case GearPart::right_leg: {
                const bool left=role==GearPart::left_leg;
                if (swimmer) {
                    joint=swimmer->leg[left];
                    target=Swimmer::hip(left);
                    break;
                }
                if (kind==5 && pivot.y>0) target={left ? -.06333f : .06333f,.4f,0};
                joint=posed(body,gear.leg[left]);
                break;
            }
            case GearPart::body: case GearPart::left_wing: case GearPart::right_wing:
                joint=posed(body,gear.body_pose);
                break;
            }
            const auto map=[&](Vec v) { return joint.map(gear_local(v)); };
            const Vec center=feet+(body.map(target)+joint.map(gear_local(p.center)-pivot))*h;
            const BodyAxes axes{{map(p.axes[0]),map(p.axes[1]),map(p.axes[2])}};
            // The preview mapping is immutable. Consume a dyed scratch
            // tile synchronously before reusing it for the next part.
            const auto* tex=equipment_pixels(p,gear.worn[slot-2].dye,scratch);
            r.piece({axes,center,p.extent*h,Panel::robe,tex,0xffff},owner,colors,tex!=scratch);
        }
    }
}

void draw_gear(Raster& r,const EntityVisual::Gear& gear,Vec feet,float h,float yaw,
               float head_yaw,float pitch,int kind,int owner,const Swimmer* swimmer=nullptr) {
    const auto body=swimmer ? swimmer->body : actor_axes(r.view,yaw);
    const auto head=swimmer ? swimmer->head : head_axes(r.view,gear,kind,yaw,head_yaw,pitch);
    draw_armor(r,gear,feet,h,kind,owner,body,head,swimmer);
}
