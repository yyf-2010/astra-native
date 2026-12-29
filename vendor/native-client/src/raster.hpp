#pragma once

#include "renderer.hpp"
#include <algorithm>
#include <cmath>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#endif

// Pixel-center and clipping conventions shared by the terrain and the
// articulated actor pass. Vectors are in right, down, forward coordinates.
namespace mc::raster {
constexpr int w = Renderer::width, h = Renderer::height;
constexpr float focal = Renderer::focal, near_z = Renderer::near_clip;

struct Vec {
    float x, y, z;
    float operator[](int i) const { return i == 0 ? x : (i == 1 ? y : z); }
    Vec operator+(Vec b) const { return {x + b.x, y + b.y, z + b.z}; }
    Vec operator-(Vec b) const { return {x - b.x, y - b.y, z - b.z}; }
    Vec operator*(float k) const { return {x * k, y * k, z * k}; }
    float dot(Vec b) const { return x * b.x + y * b.y + z * b.z; }
    float extent() const { return std::abs(x) + std::abs(y) + std::abs(z); }
};

// Projected coordinates are finite: the near plane bounds divisions, and
// empty/horizontal edges are removed before evaluating their slope. P4 can
// saturate negative values and select the rounding mode in one instruction.
inline int limit_ceil(double x, int limit) {
#if defined(ESP_PLATFORM) && defined(__riscv_flen)
    unsigned i;
    asm("fcvt.wu.s %0,%1,rup" : "=r"(i) : "f"(float(x)));
    return int(std::min(i, unsigned(limit)));
#else
    if (!(x > 0)) return 0;
    if (x >= limit) return limit;
    const int i = int(x);
    return i + (x > i);
#endif
}

inline int texture_coordinate(float x, int last) {
#if defined(ESP_PLATFORM) && defined(__riscv_flen)
    unsigned i;
    asm("fcvt.wu.s %0,%1,rtz" : "=r"(i) : "f"(x));
    return int(std::min(i, unsigned(last)));
#else
    if (!(x > 0)) return 0;
    if (x >= last) return last;
    return int(x);
#endif
}

struct Scan {
    // Two monotone chains of a projected convex polygon, in pixel centers.
    uint16_t edge[2][h];
    int first, last, top, bottom;
    bool project(const Vec (&quad)[4]);
};

#ifdef ESP_PLATFORM
IRAM_ATTR
#endif
inline bool Scan::project(const Vec (&quad)[4]) {
    // One near plane can add at most one vertex to the quad. Clip before
    // dividing by z, including for faces that straddle the camera position.
    // Keep the subpixel offset through the final ceil. At 960x720 a float
    // projection can round a near-corner crossing onto the wrong pixel.
    struct Vertex { double x, y; int row; } poly[5];
    first = h;
    last = 0;
    int count = 0;
    auto append = [&](Vec p) {
        const double scale = double(focal) / p.z;
        const double y = h / 2 - 0.5 + p.y * scale;
        const int row = limit_ceil(y, h);
        poly[count++] = {w / 2 - 0.5f + p.x * scale, y, row};
        first = std::min(first, row);
        last = std::max(last, row);
    };
    // Almost every terrain face is entirely in front of the near plane.
    // Keep the four divisions independent on the P4's in-order cores.
    if (std::min(std::min(quad[0].z, quad[1].z), std::min(quad[2].z, quad[3].z)) >= near_z) {
        append(quad[0]);
        append(quad[1]);
        append(quad[2]);
        append(quad[3]);
    } else {
        Vec prev = quad[3];
        for (Vec curr : quad) {
            if ((prev.z >= near_z) != (curr.z >= near_z)) {
                // Use the same order on shared edges, regardless of winding.
                const Vec a = prev.z < near_z ? prev : curr;
                const Vec b = prev.z < near_z ? curr : prev;
                Vec p = a + (b - a) * ((near_z - a.z) / (b.z - a.z));
                p.z = near_z;
                append(p);
            }
            if (curr.z >= near_z) append(curr);
            prev = curr;
        }
    }
    first = std::max(first, top);
    last = std::min(last, bottom);
    if (first >= last) return false;
    // Convex polygon. Only scan for an empty horizontal range when the
    // first projected point itself lies outside it.
    if (poly[0].x < -0.002f || poly[0].x > w + 0.002f) {
        bool on_left = true, on_right = true;
        for (int i = 0; i < count; ++i) {
            on_left &= poly[i].x < -0.002f;
            on_right &= poly[i].x > w + 0.002f;
        }
        if (on_left || on_right) return false;
    }

    for (int i = 0, j = count - 1; i < count; j = i++) {
        Vertex a = poly[j], b = poly[i];
        if (a.row == b.row) continue;
        const bool reverse = a.row > b.row;
        if (reverse) std::swap(a, b);
        const int begin = std::max(a.row, first), end = std::min(b.row, last);
        if (begin >= end) continue;
        const double slope = (b.x - a.x) / (b.y - a.y);
        uint16_t* chain = edge[reverse];
        for (int y = begin; y < end; ++y) {
            chain[y] = uint16_t(limit_ceil(a.x + (y - a.y) * slope, w));
        }
    }
    return true;
}

}  // namespace mc::raster
