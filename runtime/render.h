// Renderer interface: the GPU front-end decodes GP0 into these calls.
#pragma once
#include <cstdint>

struct RVtx {
    int16_t x, y;          // integer position (draw offset applied)
    float fx, fy, w;       // precise position + depth (w=1 when unknown)
    bool precise;
    bool gte;              // vertex came from a GTE projection (3D geometry)
    uint8_t r, g, b;
    uint8_t u, v;
};

struct RState {
    bool textured = false, raw = false, semi = false, gouraud = false;
    bool world3d = false;         // polygon/line built from >= 2 GTE-projected vertices
    bool persp = false;           // every vertex has a depth: texture with perspective correction
    uint32_t semi_mode = 0;       // 0: B/2+F/2, 1: B+F, 2: B-F, 3: B+F/4
    uint32_t tex_depth = 0;       // 0: 4bpp, 1: 8bpp, 2: 15bpp
    uint32_t tpx = 0, tpy = 0;    // texture page base in VRAM
    uint32_t clut_x = 0, clut_y = 0;
    bool dither = false;
    bool set_mask = false, check_mask = false;
    int32_t clip_x0 = 0, clip_y0 = 0, clip_x1 = 0, clip_y1 = 0;   // inclusive
    uint32_t tw_mask_x = 0, tw_mask_y = 0, tw_off_x = 0, tw_off_y = 0;
    // texture coordinates the whole primitive spans (both triangles of a quad)
    uint8_t uv_u0 = 0, uv_v0 = 0, uv_u1 = 255, uv_v1 = 255;
};

struct DisplayInfo {
    uint32_t x, y, w, h;         // VRAM source rectangle
    bool depth24;
    bool enabled;
    bool interlaced;
};

class Renderer {
public:
    virtual ~Renderer() = default;
    virtual void triangle(const RVtx v[3], const RState& s) = 0;
    virtual void rect(int x, int y, int w, int h, const RVtx& col_uv, const RState& s, bool flip_x, bool flip_y) = 0;
    virtual void line(const RVtx& a, const RVtx& b, const RState& s) = 0;
    virtual void fill(int x, int y, int w, int h, uint32_t rgb24) = 0;
    virtual void vram_write(int x, int y, int w, int h, const uint16_t* data, bool set_mask, bool check_mask) = 0;
    virtual void vram_read(int x, int y, int w, int h, uint16_t* out) = 0;
    virtual void vram_copy(int sx, int sy, int dx, int dy, int w, int h, bool set_mask, bool check_mask) = 0;
    virtual void present(const DisplayInfo& d) = 0;
    virtual uint16_t* vram() = 0;   // CPU-side mirror (authoritative for soft renderer)
    virtual void list_end() {}      // a GPU linked-list DMA transfer finished
};

Renderer* make_soft_renderer();
Renderer* make_d3d11_renderer(void* hwnd, int out_w, int out_h);
extern Renderer* g_renderer;
