// In the P4 entity implementation's private namespace, so imported parts
// use exactly the same near clip, depth, hit flash and texture sampler.
template<class Submit>
void draw_layer(const EntityLayer& layer, const View& view, float camera_yaw,
                float x, float y, float z, float height, float body_yaw,
                float head_yaw, float pitch, Submit submit) {
    const Vec feet{x,-z*view.sp-y*view.cp,z*view.cp-y*view.sp};
    auto orient=[&](float yaw) {
        const float a=(yaw-camera_yaw)*radians, c=std::cos(a), s=std::sin(a);
        return BodyAxes{{{c,s*view.sp,-s*view.cp},{0,-view.cp,-view.sp},{s,-c*view.sp,c*view.cp}}};
    };
    const auto body=orient(body_yaw);
    auto head=orient(head_yaw);
    const float p=std::clamp(pitch,-70.f,70.f)*radians;
    const Vec up=head.basis[1], forward=head.basis[2];
    head.basis[1]=up*std::cos(p)+forward*std::sin(p);
    head.basis[2]=forward*std::cos(p)-up*std::sin(p);
    auto transform=[](const BodyAxes& a, Vec v) {
        return a.basis[0]*v.x+a.basis[1]*v.y+a.basis[2]*v.z;
    };
    for (unsigned i=0; i<layer.count; ++i) {
        const auto& part=layer.part(i);
        const auto& axes=part.head ? head : body;
        const Vec local=transform(body,part.pivot)+transform(axes,part.center-part.pivot);
        const BodyAxes basis{{transform(axes,part.axes[0]),transform(axes,part.axes[1]),
                              transform(axes,part.axes[2])}};
        // P4's open panel convention reserves zero for transparent texels.
        submit(Piece{basis,feet+local*height,part.extent*height,Panel::robe,part.pixels,0xffff});
    }
}
