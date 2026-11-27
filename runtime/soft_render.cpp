// Native-resolution software rasterizer. Used headless and as the reference
// implementation for the hardware renderer.
#include "rt.h"
#include "render.h"
#include <algorithm>
#include <cmath>

namespace {

class SoftRenderer final : public Renderer {
public:
    uint16_t vr[1024 * 512] = {};
    DisplayInfo last{};

    uint16_t* vram() override { return vr; }

    inline uint16_t& px(int x, int y) { return vr[(y & 511) * 1024 + (x & 1023)]; }

    uint16_t texel(const RState& s, int u, int v) {
        u = (u & ~(int)s.tw_mask_x) | ((int)s.tw_off_x & (int)s.tw_mask_x);
        v = (v & ~(int)s.tw_mask_y) | ((int)s.tw_off_y & (int)s.tw_mask_y);
        u &= 0xFF; v &= 0xFF;
        int ty = (int)s.tpy + v;
        switch (s.tex_depth) {
        case 0: {
            uint16_t w = px((int)s.tpx + u / 4, ty);
            int idx = (w >> ((u & 3) * 4)) & 0xF;
            return px((int)s.clut_x + idx, (int)s.clut_y);
        }
        case 1: {
            uint16_t w = px((int)s.tpx + u / 2, ty);
            int idx = (w >> ((u & 1) * 8)) & 0xFF;
            return px((int)s.clut_x + idx, (int)s.clut_y);
        }
        default: return px((int)s.tpx + u, ty);
        }
    }

    static inline uint16_t blend(uint16_t b, uint16_t f, uint32_t mode) {
        int br = b & 31, bg = (b >> 5) & 31, bb = (b >> 10) & 31;
        int fr = f & 31, fg = (f >> 5) & 31, fb = (f >> 10) & 31;
        int r, g, bl;
        switch (mode) {
        case 0: r = (br + fr) >> 1; g = (bg + fg) >> 1; bl = (bb + fb) >> 1; break;
        case 1: r = br + fr; g = bg + fg; bl = bb + fb; break;
        case 2: r = br - fr; g = bg - fg; bl = bb - fb; break;
        default: r = br + fr / 4; g = bg + fg / 4; bl = bb + fb / 4; break;
        }
        r = std::clamp(r, 0, 31); g = std::clamp(g, 0, 31); bl = std::clamp(bl, 0, 31);
        return (uint16_t)(r | (g << 5) | (bl << 10));
    }

    inline void plot(int x, int y, int r, int g, int b, int u, int v, const RState& s) {
        uint16_t& d = px(x, y);
        if (s.check_mask && (d & 0x8000)) return;
        uint16_t out;
        bool semi = s.semi;
        if (s.textured) {
            uint16_t t = texel(s, u, v);
            if (t == 0) return;
            if (!(t & 0x8000)) semi = false;
            if (s.raw) out = t;
            else {
                int tr = ((t & 31) * r) >> 7, tg = (((t >> 5) & 31) * g) >> 7, tb = (((t >> 10) & 31) * b) >> 7;
                out = (uint16_t)(std::min(tr, 31) | (std::min(tg, 31) << 5) | (std::min(tb, 31) << 10) | (t & 0x8000));
            }
        } else {
            out = (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
        }
        if (semi) out = (uint16_t)(blend(d, out, s.semi_mode) | (out & 0x8000));
        if (s.set_mask) out |= 0x8000;
        d = out;
    }

    void triangle(const RVtx vin[3], const RState& s) override {
        RVtx v[3] = {vin[0], vin[1], vin[2]};
        auto area = [&](int ax, int ay, int bx, int by, int cx, int cy) {
            return (int64_t)(bx - ax) * (cy - ay) - (int64_t)(by - ay) * (cx - ax);
        };
        int64_t A = area(v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y);
        if (A == 0) return;
        if (A < 0) { std::swap(v[1], v[2]); A = -A; }
        int minx = std::max<int>({std::min({v[0].x, v[1].x, v[2].x}), s.clip_x0});
        int maxx = std::min<int>({std::max({v[0].x, v[1].x, v[2].x}) - 1, s.clip_x1});
        int miny = std::max<int>({std::min({v[0].y, v[1].y, v[2].y}), s.clip_y0});
        int maxy = std::min<int>({std::max({v[0].y, v[1].y, v[2].y}) - 1, s.clip_y1});
        if (minx > maxx || miny > maxy) return;
        // top-left rule bias
        auto bias = [](const RVtx& a, const RVtx& b) {
            int dy = b.y - a.y, dx = b.x - a.x;
            return (dy < 0 || (dy == 0 && dx > 0)) ? 0 : -1;
        };
        int b0 = bias(v[1], v[2]), b1 = bias(v[2], v[0]), b2 = bias(v[0], v[1]);
        double inv = 1.0 / (double)A;
        for (int y = miny; y <= maxy; y++) {
            for (int x = minx; x <= maxx; x++) {
                int64_t w0 = area(v[1].x, v[1].y, v[2].x, v[2].y, x, y) + b0;
                int64_t w1 = area(v[2].x, v[2].y, v[0].x, v[0].y, x, y) + b1;
                int64_t w2 = area(v[0].x, v[0].y, v[1].x, v[1].y, x, y) + b2;
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                double l0 = (w0 - b0) * inv, l1 = (w1 - b1) * inv, l2 = 1.0 - l0 - l1;
                int r, g, b;
                if (s.gouraud) {
                    r = (int)(v[0].r * l0 + v[1].r * l1 + v[2].r * l2);
                    g = (int)(v[0].g * l0 + v[1].g * l1 + v[2].g * l2);
                    b = (int)(v[0].b * l0 + v[1].b * l1 + v[2].b * l2);
                } else { r = v[0].r; g = v[0].g; b = v[0].b; }
                int u = (int)(v[0].u * l0 + v[1].u * l1 + v[2].u * l2 + 0.5);
                int tv = (int)(v[0].v * l0 + v[1].v * l1 + v[2].v * l2 + 0.5);
                plot(x, y, r, g, b, u, tv, s);
            }
        }
    }

    void rect(int x, int y, int w, int h, const RVtx& c, const RState& s, bool fx, bool fy) override {
        for (int j = 0; j < h; j++) {
            int yy = y + j;
            if (yy < s.clip_y0 || yy > s.clip_y1) continue;
            for (int i = 0; i < w; i++) {
                int xx = x + i;
                if (xx < s.clip_x0 || xx > s.clip_x1) continue;
                int u = fx ? c.u - i : c.u + i;
                int v = fy ? c.v - j : c.v + j;
                plot(xx, yy, c.r, c.g, c.b, u, v, s);
            }
        }
    }

    void line(const RVtx& a, const RVtx& b, const RState& s) override {
        int dx = b.x - a.x, dy = b.y - a.y;
        int n = std::max(std::abs(dx), std::abs(dy));
        if (n >= 1024) return;
        for (int i = 0; i <= n; i++) {
            double t = n ? (double)i / n : 0;
            int x = a.x + (int)std::lround(dx * t), y = a.y + (int)std::lround(dy * t);
            if (x < s.clip_x0 || x > s.clip_x1 || y < s.clip_y0 || y > s.clip_y1) continue;
            int r = s.gouraud ? (int)(a.r + (b.r - a.r) * t) : a.r;
            int g = s.gouraud ? (int)(a.g + (b.g - a.g) * t) : a.g;
            int bb = s.gouraud ? (int)(a.b + (b.b - a.b) * t) : a.b;
            RState ls = s;
            ls.textured = false;
            plot(x, y, r, g, bb, 0, 0, ls);
        }
    }

    void fill(int x, int y, int w, int h, uint32_t c) override {
        uint16_t v = (uint16_t)(((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10));
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) px(x + i, y + j) = v;
    }

    void vram_write(int x, int y, int w, int h, const uint16_t* d, bool sm, bool cm) override {
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                uint16_t& p = px(x + i, y + j);
                if (cm && (p & 0x8000)) continue;
                p = d[j * w + i] | (sm ? 0x8000 : 0);
            }
    }

    void vram_read(int x, int y, int w, int h, uint16_t* out) override {
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) out[j * w + i] = px(x + i, y + j);
    }

    void vram_copy(int sx, int sy, int dx, int dy, int w, int h, bool sm, bool cm) override {
        std::vector<uint16_t> tmp((size_t)w * h);
        vram_read(sx, sy, w, h, tmp.data());
        vram_write(dx, dy, w, h, tmp.data(), sm, cm);
    }

    void present(const DisplayInfo& d) override { last = d; }
};

}  // namespace

Renderer* make_soft_renderer() { return new SoftRenderer(); }

// Write the current display area (or whole VRAM) as a 24-bit BMP.
void soft_dump_bmp(const char* path, bool whole_vram) {
    if (!g_renderer) return;
    uint16_t* v = g_renderer->vram();
    extern DisplayInfo g_last_display;
    int x0 = 0, y0 = 0, w = 1024, h = 512;
    if (!whole_vram) { x0 = (int)g_last_display.x; y0 = (int)g_last_display.y; w = (int)g_last_display.w; h = (int)g_last_display.h; }
    if (w <= 0 || h <= 0) return;
    FILE* f = fopen(path, "wb");
    if (!f) return;
    int stride = (w * 3 + 3) & ~3;
    uint32_t size = 54 + stride * h;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int o, uint32_t x) { memcpy(hdr + o, &x, 4); };
    put32(2, size); put32(10, 54); put32(14, 40); put32(18, (uint32_t)w); put32(22, (uint32_t)h);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> row(stride);
    for (int j = h - 1; j >= 0; j--) {
        for (int i = 0; i < w; i++) {
            uint8_t r, g, b;
            if (!whole_vram && g_last_display.depth24) {
                const uint8_t* bytes = (const uint8_t*)&v[((y0 + j) & 511) * 1024];
                int o = (x0 * 2 + i * 3);
                r = bytes[o % 2048]; g = bytes[(o + 1) % 2048]; b = bytes[(o + 2) % 2048];
            } else {
                uint16_t p = v[((y0 + j) & 511) * 1024 + ((x0 + i) & 1023)];
                r = (uint8_t)((p & 31) << 3); g = (uint8_t)(((p >> 5) & 31) << 3); b = (uint8_t)(((p >> 10) & 31) << 3);
            }
            row[i * 3] = b; row[i * 3 + 1] = g; row[i * 3 + 2] = r;
        }
        fwrite(row.data(), 1, stride, f);
    }
    fclose(f);
}
