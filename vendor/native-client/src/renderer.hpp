#pragma once
#include "frame_resolution.h"
#include <cstdint>

namespace mc {

class World;

// Call on the render thread before a frame. Defaults to animated pack water.
// True means the mode changed and any cached terrain needs invalidation.
bool set_preview_water_static(bool enabled);

class Renderer {
public:
    static constexpr int scale = ASTRA_RENDER_SCALE;
    static constexpr int width = ASTRA_FRAME_WIDTH * scale;
    static constexpr int height = ASTRA_FRAME_HEIGHT * scale;
    static constexpr int overlay_split = (width/2 + 15) & ~15;
    static constexpr float focal = 86.0f * width / 160;  // Same field of view at both resolutions.

    static constexpr float near_clip = 0.025f;
    static constexpr float far_clip = scale >= 2 ? 64.0f : 40.0f;  // Camera-forward blocks.

    Renderer() = default;
    ~Renderer();
    void release();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // A dispatcher may decline a job. An accepted job must be joined before
    // the caller can publish pixels or mutate the read-only world snapshot.
    struct DepthBuffer {
        alignas(64) float z[width * height];
    };
    struct Dispatcher {
        bool (*start)(void (*)(void*), void*);
        void (*join)();
        uint32_t (*micros)();
        // Optional exclusive storage. Must outlive this renderer.
        DepthBuffer* depth = nullptr;
    };
    bool init(const Dispatcher* dispatch = nullptr);
    int split_row() const { return boundary_; }
    uint32_t upper_us() const { return upper_; }
    uint32_t lower_us() const { return lower_; }

    // Yaw 0 looks towards +Z, 90 towards -X. Positive pitch looks down.
    // Caller owns width*height native RGB565 pixels and synchronizes World.
    // A fully opaque HUD can reserve bottom rows, in multiples of four.
    // The projection is unchanged. The caller fills the reserved rows.
    void render(const World& world, double eye_x, double eye_y, double eye_z,
                float yaw, float pitch, uint16_t* out, int rows = height);
    int visible_rows() const { return rows_; }

    // Synchronous post-pass. Both jobs may read the finished terrain, but
    // each owns only its half-open interval of columns. A declined job
    // falls back to one call, as in the terrain pass.
    template<class Paint> void overlay(bool split, const Paint& paint) const {
        struct Job {
            const Paint& action;
            static void run(void* arg) { static_cast<Job*>(arg)->action(0, overlay_split); }
        } job{paint};
        if (split && dispatch_ && dispatch_->start(&Job::run, &job)) {
            paint(overlay_split, width);
            dispatch_->join();
        } else {
            paint(0, width);
        }
    }

    bool frame_ready() const;
    // Last frame's camera-forward float32 depth in blocks (no fixed-point
    // quantization). Sky, missing chunks and out-of-bounds do not occlude
    // and return +infinity. Compare projected z with depth(x, y).
    // Right=(-cos yaw,0,-sin yaw), down=(sin yaw sin pitch,-cos pitch,
    // -cos yaw sin pitch). Geometry is clipped to [near_clip, far_clip].
    float depth(int x, int y) const;
    // Borrowed row-major image until the next render. Null before a valid frame.
    const float* depth_image() const;
    // Continuous pixel coordinates (pixel centers at i+0.5). Returns false
    // behind the near plane or without a frame. Off-screen centers are valid.
    bool project(double x, double y, double z, float& sx, float& sy, float& z_cam) const;

private:
    struct Data;
    Data* data_ = nullptr;
    Data* helper_ = nullptr;
    const Dispatcher* dispatch_ = nullptr;
    int boundary_ = (height / 2 + 4) & ~3, rows_ = height;
    uint32_t upper_ = 0, lower_ = 0;
    int balance_ = 0;
    static Data* create(Data* source, DepthBuffer* reserved = nullptr);
    static void dispose(Data* data, bool owner);
};

}  // namespace mc
