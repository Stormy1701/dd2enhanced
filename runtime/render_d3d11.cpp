// Hybrid renderer: the software rasterizer keeps authoritative native VRAM
// (readbacks, render-to-texture, 24-bit FMV frames), while every primitive is
// also drawn by D3D11 into a high-resolution VRAM-shaped render target that is
// presented at the configured output resolution and aspect ratio.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>
#include "gameplay.h"
#include "hd_assets.h"
#include "hud_hd.h"
#include "pgxp.h"
FILE* primlog_now();
#include "render.h"
#include "rt.h"
#include "ui.h"

extern "C" uint32_t gte_cfc2(CPU*, int r);   // gte.cpp: GTE control register (H, OFX, OFY for the HD sky)

int config_int(const char* key, int def);
void gte_stats_dump();
void soft_dump_bmp(const char* path, bool whole_vram);
extern bool g_capture_next;
extern std::string g_capture_path;

namespace {

const char* kShaderSrc = R"HLSL(
cbuffer Present : register(b0) {
    float4 src_rect;     // RT uv: x0, y0, x1, y1
    int4   disp;         // display x, y, w, h (native VRAM units) for 24-bit
    float4 scale;        // sx, sy, mode (0 rt, 1 24bit), unused
};
Texture2D<uint> vram : register(t0);
Texture2D<float4> rt : register(t1);
Texture2D<float> font : register(t2);     // HD text: vector font coverage atlas
Texture2D<float4> hdtex : register(t3);   // HD replacement artwork (premultiplied)
SamplerState lin : register(s0);

struct VSIn {
    float2 pos : POSITION;
    float  w   : TEXCOORD1;
    float4 col : COLOR;
    float2 uv  : TEXCOORD0;
    uint   tex : TEXCOORD2;
    uint   win : TEXCOORD3;
    uint   box : TEXCOORD4;
};
struct PSIn {
    float4 pos : SV_Position;
    float4 col : COLOR;
    float2 uv  : TEXCOORD0;
    nointerpolation uint tex : TEXCOORD2;
    nointerpolation uint win : TEXCOORD3;
    nointerpolation uint box : TEXCOORD4;
    float skyz : TEXCOORD5;   // HD sky: z of the view direction (x, y in uv)
};

PSIn vs_main(VSIn i) {
    PSIn o;
    float x = i.pos.x / 1024.0 * 2.0 - 1.0;
    float y = 1.0 - i.pos.y / 512.0 * 2.0;
    o.pos = float4(x * i.w, y * i.w, 0.0, i.w);
    o.col = i.col;
    o.uv = i.uv;
    o.tex = i.tex;
    o.win = i.win;
    o.box = i.box;
    o.skyz = asfloat(i.box);
    return o;
}

uint V(int2 p) { return vram.Load(int3(p.x & 1023, p.y & 511, 0)); }
float3 c15(uint c) { return float3(c & 31, (c >> 5) & 31, (c >> 10) & 31) / 31.0; }

// One texel of the primitive's texture (window, page and CLUT applied).
uint fetch(int2 uv, uint t, uint w) {
    uv &= 255;
    int mx = (w & 31) * 8, my = ((w >> 5) & 31) * 8, ox = ((w >> 10) & 31) * 8, oy = ((w >> 15) & 31) * 8;
    uv.x = (uv.x & ~mx) | (ox & mx);
    uv.y = (uv.y & ~my) | (oy & my);
    int tpx = (t & 15) * 64, tpy = ((t >> 4) & 1) * 256;
    uint depth = (t >> 5) & 3;
    int cx = ((t >> 7) & 63) * 16, cy = (t >> 13) & 511;
    if (depth == 0) {
        uint wd = V(int2(tpx + (uv.x >> 2), tpy + uv.y));
        return V(int2(cx + ((wd >> ((uv.x & 3) * 4)) & 15), cy));
    } else if (depth == 1) {
        uint wd = V(int2(tpx + (uv.x >> 1), tpy + uv.y));
        return V(int2(cx + ((wd >> ((uv.x & 1) * 8)) & 255), cy));
    }
    return V(int2(tpx + uv.x, tpy + uv.y));
}

// 3D primitives keep their texel inside their own uv rectangle: with sub-pixel
// positions and perspective-correct interpolation the uv at an edge (and the
// footprint averaged for a distant polygon) can reach one texel past it, and
// the neighbouring texture on the page bled in (green lines along the seams
// of distant road on Black Sail Valley, from the grass beside the road
// texture).
int2 clamp_box(int2 uv, uint box, uint flags) {
    if (!(flags & 512)) return uv;
    return clamp(uv, int2(box & 255, (box >> 8) & 255), int2((box >> 16) & 255, box >> 24));
}

// Whether a texel is drawn in this pass (0 = transparent; semi-transparent
// primitives are split into an opaque and a blended pass by the STP bit).
bool drawn(uint texel, uint pmode) {
    if (texel == 0) return false;
    bool stp = (texel >> 15) & 1;
    return !((pmode == 1 && stp) || (pmode == 2 && !stp));
}

float4 ps_main(PSIn i) : SV_Target {
    // Texture footprint of this pixel, taken before any divergent branch.
    float2 dx = ddx(i.uv), dy = ddy(i.uv);
    uint t = i.tex;
    uint flags = t >> 22;
    if (flags & 128) {
        // HD text glyph, premultiplied: win = 0 opaque, 1..4 = PS1 blend
        // modes (0: B/2+F/2 also halves the coverage; 3: B+F/4).
        float a = font.SampleGrad(lin, i.uv, dx, dy) * i.col.a;
        float k = i.win == 1 ? 0.5 : i.win == 4 ? 0.25 : 1.0;
        return float4(i.col.rgb * a * k, a * k);
    }
    if ((flags & 256) && i.win == 8) {
        // HD sky: equirectangular panorama looked up by the world direction
        // of the pixel (the camera matrix maps view y-down to world y-up), zenith at the top.
        float3 d = normalize(float3(i.uv, i.skyz));
        float2 e = float2(atan2(d.x, d.z) * 0.15915494 + 0.5, acos(clamp(d.y, -1.0, 1.0)) * 0.31830989);
        return float4(hdtex.SampleLevel(lin, e, 0).rgb, 1.0);
    }
    if (flags & 256) {
        // HD replacement artwork (premultiplied alpha): win = 0 opaque, 1..4
        // = PS1 blend modes as for HD text.
        float4 c = hdtex.SampleGrad(lin, i.uv, dx, dy);
        if (c.a < 1.0 / 255.0) discard;
        if (!(flags & 2)) c.rgb = min(c.rgb * i.col.rgb * (255.0 / 128.0), c.a);
        float k = i.win == 1 ? 0.5 : i.win == 4 ? 0.25 : 1.0;
        return c * k;
    }
    if (flags & 32) {                       // raw 15-bit blit (VRAM uploads)
        uint c = V(int2(floor(i.uv)));
        return float4(c15(c), 1.0);
    }
    if (!(flags & 1)) return float4(i.col.rgb, 1.0);
    uint pmode = (flags >> 3) & 3;
    float3 rgb;
    // Distant polygons can squeeze many texels into one output pixel (a far
    // road strip spans a whole texture in under a pixel). A single sample
    // then picks an arbitrary texel row, which shows as streaks and shimmer
    // at high resolution: average a grid of texels over the footprint instead.
    float lx = length(dx), ly = length(dy);
    if (max(lx, ly) <= 1.5 && (flags & 64)) {
        // Bilinear filtering: PS1 textures are tiny, and at high resolution
        // nearest sampling turns every texel into a hard block. The four
        // texels are clamped to the primitive's own texture rectangle so
        // neighbouring textures on the page do not bleed in; transparent
        // texels carry no weight, and a pixel stays transparent where most
        // of its weight is.
        float2 p = i.uv - 0.5;
        float2 f = frac(p);
        int2 b0 = int2(floor(p));
        int2 lo = int2(i.box & 255, (i.box >> 8) & 255), hi = int2((i.box >> 16) & 255, i.box >> 24);
        float3 sum = 0;
        float wsum = 0;
        [unroll] for (int k = 0; k < 4; k++) {
            int2 o = int2(k & 1, k >> 1);
            float w = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
            uint texel = fetch(clamp(b0 + o, lo, hi), t, i.win);
            if (drawn(texel, pmode)) { sum += w * c15(texel); wsum += w; }
        }
        if (wsum < 0.5) discard;
        rgb = sum / wsum;
    } else if (max(lx, ly) <= 1.5) {
        uint texel = fetch(clamp_box(int2(floor(i.uv)), i.box, flags), t, i.win);
        if (!drawn(texel, pmode)) discard;
        rgb = c15(texel);
    } else {
        int nx = (int)clamp(ceil(lx), 1.0, 4.0), ny = (int)clamp(ceil(ly), 1.0, 4.0);
        float3 sum = 0;
        int hit = 0;
        for (int b = 0; b < ny; b++) {
            for (int a = 0; a < nx; a++) {
                float2 uv = i.uv + dx * ((a + 0.5) / nx - 0.5) + dy * ((b + 0.5) / ny - 0.5);
                uint texel = fetch(clamp_box(int2(floor(uv)), i.box, flags), t, i.win);
                if (drawn(texel, pmode)) { sum += c15(texel); hit++; }
            }
        }
        if (hit * 2 < nx * ny) discard;
        rgb = sum / hit;
    }
    if (!(flags & 2)) rgb = saturate(rgb * i.col.rgb * (255.0 / 128.0));
    return float4(rgb, 1.0);
}

struct FSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
FSOut fs_vs(uint id : SV_VertexID) {
    FSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = p;
    return o;
}
float4 fs_ps(FSOut i) : SV_Target {
    if (scale.z > 0.5) {
        // 24-bit display: decode packed RGB888 from native VRAM
        int px = (int)(i.uv.x * disp.z), py = (int)(i.uv.y * disp.w);
        int b = disp.x * 2 + px * 3;
        int y = disp.y + py;
        uint w0 = V(int2(b >> 1, y)), w1 = V(int2((b >> 1) + 1, y));
        uint r, g, bl;
        if ((b & 1) == 0) { r = w0 & 255; g = w0 >> 8; bl = w1 & 255; }
        else { r = w0 >> 8; g = w1 & 255; bl = w1 >> 8; }
        return float4(r / 255.0, g / 255.0, bl / 255.0, 1);
    }
    float2 uv = lerp(src_rect.xy, src_rect.zw, i.uv);
    return float4(rt.SampleLevel(lin, uv, 0).rgb, 1);
}
)HLSL";

struct HwVtx {
    float x, y, w;
    uint32_t color;
    float u, v;
    uint32_t tex;
    uint32_t win;
    uint32_t box = 0;   // u0 | v0 << 8 | u1 << 16 | v1 << 24 (bilinear clamp)
};

enum Flags : uint32_t {
    F_TEXTURED = 1, F_RAW = 2, F_PASS_OPAQUE = 1 << 3, F_PASS_SEMI = 2 << 3, F_BLIT = 32, F_FILTER = 64, F_FONT = 128, F_HD = 256, F_CLAMP = 512,
};
constexpr int BLEND_PREMUL = 5;   // HD text: ONE, INV_SRC_ALPHA
constexpr float W_SCALE = 4096.0f;   // 3D w as sent to vs_main
constexpr float NEAR_W = 8.0f;       // view-space depth polygons crossing the camera plane are cut at

struct Batch {
    uint32_t start, count;
    int blend;               // 0 none, 1..4 = semi mode 0..3
    RECT scissor;
    ID3D11ShaderResourceView* hd;   // HD artwork texture (t3) or null
};

struct Rect { int x0, y0, x1, y1; };   // exclusive max

class D3D11Renderer final : public Renderer {
public:
    Renderer* soft;
    HWND hwnd;
    int sx = 8, sy = 6;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain1* swap = nullptr;
    ID3D11RenderTargetView* bb_rtv = nullptr;
    ID3D11Texture2D* rt_tex = nullptr;
    ID3D11RenderTargetView* rt_rtv = nullptr;
    ID3D11ShaderResourceView* rt_srv = nullptr;
    ID3D11Texture2D* tmp_tex = nullptr;
    ID3D11Texture2D* vram_tex = nullptr;
    ID3D11ShaderResourceView* vram_srv = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11VertexShader* fsvs = nullptr;
    ID3D11PixelShader* fsps = nullptr;
    ID3D11BlendState* blend[6] = {};
    ID3D11RasterizerState* rs = nullptr;
    ID3D11SamplerState* samp = nullptr;
    static constexpr uint32_t VB_CAP = 1u << 18;

    std::vector<HwVtx> verts;
    std::vector<Batch> batches;
    std::vector<Rect> dirty;
    int out_w, out_h;
    bool ok = false;
    // Widescreen HUD: frames containing GTE-projected geometry are "3D";
    // their 2D primitives are squeezed back to 4:3 proportions.
    int gte_prims = 0, all_prims = 0, flat_frames = 0;
    bool frame3d = false;
    // A frame without 3D can still show the last 3D image: the race loading
    // screen and the pause menu only draw a few 2D primitives over the frozen
    // (widened) frame. Only a clear, a full-screen picture / copy or a
    // full-screen 2D background replaces it; until then the frame stays 16:9.
    bool wiped = false, wiped_now = false;
    // A full-screen picture uploaded this frame (loading screen): the 3D image
    // is gone for certain, so the 4:3 presentation starts at once.
    bool picture_now = false;
    // The last two display rectangles seen (the game's two frame buffers).
    struct DispRect { int x = 0, y = 0, w = 0, h = 0; };
    DispRect disp_rect[2];
    void note_display(const DisplayInfo& d) {
        DispRect r{(int)d.x, (int)d.y, (int)d.w, (int)d.h};
        if (!r.w || !r.h) return;
        DispRect& a = disp_rect[0];
        if (a.x == r.x && a.y == r.y && a.w == r.w && a.h == r.h) return;
        disp_rect[1] = a;
        a = r;
    }
    // Does a VRAM write of x,y,w,h replace most of a frame buffer?
    bool covers_display(int x, int y, int w, int h) const {
        for (const DispRect& r : disp_rect) {
            if (!r.w) continue;
            int ix = std::min(x + w, r.x + r.w) - std::max(x, r.x), iy = std::min(y + h, r.y + r.h) - std::max(y, r.y);
            if (ix * 4 >= r.w * 3 && iy * 4 >= r.h * 3) return true;
        }
        return false;
    }
    void wipe() { wiped = wiped_now = true; }
    int hud_mode = 1;            // 0 stretch, 1 anchored squeeze
    // HD HUD: recognised HUD sprites are not drawn but collected per display
    // list and redrawn over the presented image at output resolution.
    bool hud_hd = false;
    bool menu_hd = false;        // menu / message text redrawn with the vector font
    HudOverlay overlay;
    HdAssets hd;                 // HD menu / loading screen artwork
    RECT hd_area{-1, -1, -1, -1};   // last drawing area checked against HD regions
    ID3D11ShaderResourceView* font_srv = nullptr;
    uint32_t last_glyph_pkt = 0, last_glyph_list = 0;
    // Per string object: offset of each glyph's HD ink centre from its
    // sprite's ink centre (screen px), so the string keeps the vector font's
    // own spacing, spread over the span the original string covers.
    struct TextLayout { uint32_t stamp = ~0u; int n = 0; std::string str; std::vector<float> dx; };
    TextLayout layouts[80];

    const std::vector<float>& text_layout(const TextGlyph& tg, float sxs, float cap_px) {
        TextLayout& L = layouts[tg.obj % 80];
        if (L.stamp == tg.stamp && L.n == tg.n && L.str.compare(0, std::string::npos, tg.str, tg.n) == 0) return L.dx;
        L.stamp = tg.stamp; L.n = tg.n; L.str.assign(tg.str, tg.n);
        L.dx.assign(tg.n, 0.0f);
        // natural HD layout (screen px), and the sprites' ink span
        std::vector<float> hc(tg.n, 0.0f);
        float pen = 0, hl = 0, hr = 0, ol = 0, orr = 0;
        int first = -1, last = -1;
        for (int j = 0; j < tg.n; j++) {
            FontGlyph fg;
            if (!overlay.glyph((unsigned char)tg.str[j], fg)) continue;
            bool ink = fg.ink && tg.ink_l[j] < tg.ink_r[j];
            float a = fg.adv * sxs;
            if (ink) {
                float pad = fg.pad;
                float l = pen + (fg.ink_l - pad) * sxs, r = pen + (fg.ink_r - pad) * sxs;
                hc[j] = (l + r) * 0.5f;
                if (first < 0) { first = j; hl = l; ol = tg.ink_l[j]; }
                last = j; hr = r; orr = tg.ink_r[j];
            }
            pen += a;
        }
        if (first < 0) return L.dx;
        // letter spacing that spreads the HD string over the original span
        float track = last > first ? ((orr - ol) - (hr - hl)) / (float)(last - first) : 0.0f;
        track = std::clamp(track, -0.06f * cap_px, 0.25f * cap_px);
        float shift = ((ol + orr) - (hl + hr + track * (last - first))) * 0.5f;
        for (int j = first; j <= last; j++)
            if (tg.ink_l[j] < tg.ink_r[j])
                L.dx[j] = hc[j] + track * (j - first) + shift - (tg.ink_l[j] + tg.ink_r[j]) * 0.5f;
        return L.dx;
    }
    std::vector<HudItem> hud_pending, hud_shown;
    float hud_area_w = 320, hud_area_h = 240;
    uint64_t presents = 0, hud_at = 0;

    D3D11Renderer(HWND h, int w, int hgt) : hwnd(h), out_w(w), out_h(hgt) {
        soft = make_soft_renderer();
        sx = std::clamp((int)std::lround(g_cfg.render_width / 320.0), 1, 16);
        sy = std::clamp((int)std::lround(g_cfg.render_height / 240.0), 1, 16);
        ok = init();
        hud_mode = config_int("video.hud", 1);
        bool want_hud = config_int("video.hud_style", 1) == 1, want_menu = config_int("video.menu_style", 1) == 1;
        bool font_ok = ok && (want_hud || want_menu) && overlay.init(dev);
        hud_hd = font_ok && want_hud;
        menu_hd = font_ok && want_menu;
        dirty.push_back({0, 0, 1024, 512});
        if (ok && config_int("video.menu_art", 1)) {
            char buf[MAX_PATH];
            std::string dir = "hd";
            if (GetModuleFileNameA(nullptr, buf, MAX_PATH)) {
                dir = buf;
                dir = dir.substr(0, dir.find_last_of("\\/") + 1) + "hd";
            }
            hd.init(dev, ctx, dir);
        }
    }

    uint16_t* vram() override { return soft->vram(); }

    bool init() {
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = (UINT)out_w;
        sd.Height = (UINT)out_h;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                                     &dev, nullptr, &ctx))) {
            rt_log(LOG_GPU, "D3D11CreateDevice failed");
            return false;
        }
        IDXGIDevice* dxgi_dev = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory2* factory = nullptr;
        dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_dev);
        dxgi_dev->GetAdapter(&adapter);
        adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory);
        HRESULT hr = factory->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &swap);
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        factory->Release(); adapter->Release(); dxgi_dev->Release();
        if (FAILED(hr)) { rt_log(LOG_GPU, "CreateSwapChain failed %08lx", hr); return false; }
        make_backbuffer();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1024u * (UINT)sx;
        td.Height = 512u * (UINT)sy;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt_tex))) { rt_log(LOG_GPU, "RT alloc failed"); return false; }
        dev->CreateRenderTargetView(rt_tex, nullptr, &rt_rtv);
        dev->CreateShaderResourceView(rt_tex, nullptr, &rt_srv);
        dev->CreateTexture2D(&td, nullptr, &tmp_tex);
        float black[4] = {0, 0, 0, 1};
        ctx->ClearRenderTargetView(rt_rtv, black);

        D3D11_TEXTURE2D_DESC vd{};
        vd.Width = 1024; vd.Height = 512; vd.MipLevels = 1; vd.ArraySize = 1;
        vd.Format = DXGI_FORMAT_R16_UINT; vd.SampleDesc.Count = 1;
        vd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dev->CreateTexture2D(&vd, nullptr, &vram_tex);
        dev->CreateShaderResourceView(vram_tex, nullptr, &vram_srv);

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = VB_CAP * sizeof(HwVtx);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&bd, nullptr, &vb);
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = 48;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&cbd, nullptr, &cb);

        auto compile = [&](const char* entry, const char* target, ID3DBlob** out) {
            ID3DBlob* err = nullptr;
            HRESULT h = D3DCompile(kShaderSrc, strlen(kShaderSrc), "dd2", nullptr, nullptr, entry, target,
                                   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err);
            if (FAILED(h)) {
                rt_log(LOG_GPU, "shader %s: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
                if (err) err->Release();
                return false;
            }
            return true;
        };
        ID3DBlob *vsb, *psb, *fvb, *fpb;
        if (!compile("vs_main", "vs_5_0", &vsb) || !compile("ps_main", "ps_5_0", &psb) ||
            !compile("fs_vs", "vs_5_0", &fvb) || !compile("fs_ps", "ps_5_0", &fpb))
            return false;
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        dev->CreateVertexShader(fvb->GetBufferPointer(), fvb->GetBufferSize(), nullptr, &fsvs);
        dev->CreatePixelShader(fpb->GetBufferPointer(), fpb->GetBufferSize(), nullptr, &fsps);
        D3D11_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32_UINT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 3, DXGI_FORMAT_R32_UINT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 4, DXGI_FORMAT_R32_UINT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        dev->CreateInputLayout(il, 7, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout);
        vsb->Release(); psb->Release(); fvb->Release(); fpb->Release();

        for (int i = 0; i < 6; i++) {
            D3D11_BLEND_DESC b{};
            auto& r = b.RenderTarget[0];
            r.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            r.BlendEnable = i != 0;
            r.SrcBlendAlpha = D3D11_BLEND_ONE; r.DestBlendAlpha = D3D11_BLEND_ZERO; r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            switch (i) {
            case 1: r.SrcBlend = D3D11_BLEND_BLEND_FACTOR; r.DestBlend = D3D11_BLEND_BLEND_FACTOR; r.BlendOp = D3D11_BLEND_OP_ADD; break;
            case 2: r.SrcBlend = D3D11_BLEND_ONE; r.DestBlend = D3D11_BLEND_ONE; r.BlendOp = D3D11_BLEND_OP_ADD; break;
            case 3: r.SrcBlend = D3D11_BLEND_ONE; r.DestBlend = D3D11_BLEND_ONE; r.BlendOp = D3D11_BLEND_OP_REV_SUBTRACT; break;
            case 4: r.SrcBlend = D3D11_BLEND_BLEND_FACTOR; r.DestBlend = D3D11_BLEND_ONE; r.BlendOp = D3D11_BLEND_OP_ADD; break;
            case BLEND_PREMUL: r.SrcBlend = D3D11_BLEND_ONE; r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; r.BlendOp = D3D11_BLEND_OP_ADD; break;
            default: r.SrcBlend = D3D11_BLEND_ONE; r.DestBlend = D3D11_BLEND_ZERO; r.BlendOp = D3D11_BLEND_OP_ADD; break;
            }
            dev->CreateBlendState(&b, &blend[i]);
        }
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;
        rd.DepthClipEnable = FALSE;
        dev->CreateRasterizerState(&rd, &rs);
        D3D11_SAMPLER_DESC smp{};
        smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&smp, &samp);
        rt_log(LOG_GPU, "D3D11 renderer: VRAM target %dx%d (scale %dx%d), output %dx%d", 1024 * sx, 512 * sy, sx, sy,
               out_w, out_h);
        return true;
    }

    void make_backbuffer() {
        if (bb_rtv) { bb_rtv->Release(); bb_rtv = nullptr; }
        ID3D11Texture2D* bb = nullptr;
        swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        dev->CreateRenderTargetView(bb, nullptr, &bb_rtv);
        bb->Release();
    }

    void resize(int w, int h) {
        if (!ok || w <= 0 || h <= 0) return;
        out_w = w; out_h = h;
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        if (bb_rtv) { bb_rtv->Release(); bb_rtv = nullptr; }
        swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
        make_backbuffer();
    }

    // ---- dirty tracking of native VRAM ------------------------------------
    void mark_dirty(int x, int y, int w, int h) {
        Rect r{std::max(x, 0), std::max(y, 0), std::min(x + w, 1024), std::min(y + h, 512)};
        if (r.x0 >= r.x1 || r.y0 >= r.y1) return;
        for (auto& d : dirty) {
            if (r.x0 <= d.x1 && r.x1 >= d.x0 && r.y0 <= d.y1 && r.y1 >= d.y0) {
                d = {std::min(d.x0, r.x0), std::min(d.y0, r.y0), std::max(d.x1, r.x1), std::max(d.y1, r.y1)};
                return;
            }
        }
        if (dirty.size() >= 16) { dirty.clear(); dirty.push_back({0, 0, 1024, 512}); return; }
        dirty.push_back(r);
    }
    void upload_dirty() {
        const uint16_t* v = soft->vram();
        for (auto& d : dirty) {
            D3D11_BOX box{(UINT)d.x0, (UINT)d.y0, 0, (UINT)d.x1, (UINT)d.y1, 1};
            ctx->UpdateSubresource(vram_tex, 0, &box, v + d.y0 * 1024 + d.x0, 2048, 0);
        }
        dirty.clear();
    }

    // ---- batching ----------------------------------------------------------
    RECT scissor_for(const RState& s) const {
        RECT r;
        r.left = s.clip_x0 * sx; r.top = s.clip_y0 * sy;
        r.right = (s.clip_x1 + 1) * sx; r.bottom = (s.clip_y1 + 1) * sy;
        return r;
    }
    static uint32_t pack_tex(const RState& s, uint32_t flags) {
        return (s.tpx / 64) | ((s.tpy / 256) << 4) | (s.tex_depth << 5) | ((s.clut_x / 16) << 7) |
               (s.clut_y << 13) | (flags << 22);
    }
    static uint32_t pack_win(const RState& s) {
        return (s.tw_mask_x / 8) | ((s.tw_mask_y / 8) << 5) | ((s.tw_off_x / 8) << 10) | ((s.tw_off_y / 8) << 15);
    }
    void push(const HwVtx* v, int n, int blend_mode, const RECT& sc, ID3D11ShaderResourceView* hd_srv = nullptr) {
        if (verts.size() + n > VB_CAP) flush();
        if (!batches.empty()) {
            Batch& b = batches.back();
            if (b.blend == blend_mode && b.hd == hd_srv && memcmp(&b.scissor, &sc, sizeof sc) == 0 &&
                b.start + b.count == verts.size()) {
                b.count += n;
                verts.insert(verts.end(), v, v + n);
                return;
            }
        }
        batches.push_back({(uint32_t)verts.size(), (uint32_t)n, blend_mode, sc, hd_srv});
        verts.insert(verts.end(), v, v + n);
    }
    // ---- selection ring ------------------------------------------------------
    // The menus' green selection ring (uploads 210c9f54, 64x64, and ae746176,
    // 48x48) is placed by the game a texel or two off its button, and not by
    // the same amount on every screen (one texel left of the main menu's big
    // buttons, two right of Race Mode's, three right of Configuration's
    // first). The original ring is wide enough to hide that; the HD ring sits
    // tight on the button's bezel, so the error shows. Each ring is moved so
    // its centre lands on the socket of the button drawn under it: the centre
    // of the HD button image's coverage, remembered from where the button was
    // last drawn.
    struct Socket { float x, y, w; };
    Socket sockets[64] = {};
    int socket_next = 0;
    // Screen position of a normalised HD image point, from the primitive's
    // extreme vertices (sprites and the menus' flat quads map linearly).
    static bool image_to_screen(const HwVtx* v, int n, float u, float w, float& x, float& y) {
        int ix0 = 0, ix1 = 0, iy0 = 0, iy1 = 0;
        for (int i = 1; i < n; i++) {
            if (v[i].x < v[ix0].x) ix0 = i;
            if (v[i].x > v[ix1].x) ix1 = i;
            if (v[i].y < v[iy0].y) iy0 = i;
            if (v[i].y > v[iy1].y) iy1 = i;
        }
        float du = v[ix1].u - v[ix0].u, dv = v[iy1].v - v[iy0].v;
        if (std::fabs(du) < 1e-6f || std::fabs(dv) < 1e-6f) return false;
        x = v[ix0].x + (u - v[ix0].u) / du * (v[ix1].x - v[ix0].x);
        y = v[iy0].y + (w - v[iy0].v) / dv * (v[iy1].y - v[iy0].y);
        return true;
    }
    void align_ring(HwVtx* v, int n, const HdAssets::Hit& h) {
        float x0 = v[0].x, x1 = v[0].x;
        for (int i = 1; i < n; i++) { x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x); }
        float w = x1 - x0, x, y;
        uint32_t k = (uint32_t)(h.key >> 32);
        if (k != 0x210c9f54u && k != 0xae746176u) {
            if (h.transparent && w >= 8.0f && image_to_screen(v, n, h.alpha_c[0], h.alpha_c[1], x, y)) {
                sockets[socket_next] = {x, y, w};
                socket_next = (socket_next + 1) % 64;
            }
            return;
        }
        if (!image_to_screen(v, n, h.luma_c[0], h.luma_c[1], x, y)) return;
        // the button under it: about its size, its socket within a fifth of the ring's width
        const Socket* best = nullptr;
        float bd = w * 0.2f;
        for (const Socket& s : sockets) {
            if (s.w < w * 0.6f || s.w > w * 1.4f) continue;
            float d = std::hypot(s.x - x, s.y - y);
            if (d < bd) { bd = d; best = &s; }
        }
        if (!best) return;
        for (int i = 0; i < n; i++) { v[i].x += best->x - x; v[i].y += best->y - y; }
    }

    // A textured primitive whose texels come from replaced artwork is drawn
    // from the HD image: uv becomes normalised image coordinates.
    bool push_hd(HwVtx* v, int n, const RState& s, const RECT& sc) {
        HdAssets::Hit h;
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
        for (int i = 1; i < n; i++) {
            x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
            y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
        }
        if (!hd.lookup(s, soft->vram(), h, x0, y0, x1, y1)) return false;
        if ((h.key >> 32) == 0xc7ee5904ull) pad_screen_seen = true;   // "Controller" header icon
        bool tinted = h.tint[0] != 1.0f || h.tint[1] != 1.0f || h.tint[2] != 1.0f;
        // a raw (unmodulated) sprite becomes modulated by its tint: 128 = 1.0
        uint32_t tex = pack_tex(s, F_HD | (s.raw && !tinted ? F_RAW : 0));
        uint32_t mode = s.semi ? 1 + s.semi_mode : 0;
        // The name-entry keyboard (tools/hd_art.py keyboard()) is drawn with
        // its own alpha: the PS1's B/2 + F/2 would leave it half see-through.
        if ((h.key >> 32) == 0xed42bbb4ull && mode == 1) mode = 0;
        for (int i = 0; i < n; i++) {
            if (tinted) {
                uint32_t c = s.raw ? 0x808080u : v[i].color;
                uint32_t out = 0xFF000000u;
                for (int k = 0; k < 3; k++) {
                    float ch = (float)((c >> (8 * k)) & 255) * h.tint[k];
                    out |= (uint32_t)std::clamp((int)(ch + 0.5f), 0, 255) << (8 * k);
                }
                v[i].color = out;
            }
            v[i].u = (v[i].u + h.ou) * h.ku;
            v[i].v = (v[i].v + h.ov) * h.kv;
            v[i].tex = tex;
            v[i].win = mode;
        }
        align_ring(v, n, h);
        if (h.side[0] || h.side[1]) add_sides(v, n, s, h);
        if ((h.key >> 32) == 0x462e4ff6ull) {   // the race loading bar on the menu wall
            BarRect& b = bar_rect[y0 >= 256.0f ? 1 : 0];
            b = {x0, y0, x1, y1, v[0].u, v[0].u, v[0].v, v[0].v, h.srv, true};
            for (int i = 1; i < n; i++) {
                b.u0 = std::min(b.u0, v[i].u); b.u1 = std::max(b.u1, v[i].u);
                b.v0 = std::min(b.v0, v[i].v); b.v1 = std::max(b.v1, v[i].v);
            }
        }
        push(v, n, mode <= 1 ? BLEND_PREMUL : mode == 3 ? 3 : 2, sc, h.srv);
        return true;
    }

    // ---- race loading bar ----------------------------------------------------
    // The race loading screen zooms the menu wall into the track card, whose
    // bar is a texture (upload 462e4ff6, HD art). Then the game stops drawing
    // the wall and each frame draws the bar's progress straight into the
    // frozen image: two Gouraud quads 256 px wide (x 32..288), a grey-to-black
    // used part growing from the left and a dark-to-light blue rest. They are
    // wider than the zoomed bar they cover, the flat black reads as a hole and
    // the gradient restarts at the split. With the HD art the progress is drawn
    // over the zoomed bar's own rectangle instead: a dark groove for the used
    // part, the bar's HD image for the rest (cut, not restretched).
    struct BarRect { float x0, y0, x1, y1, u0, u1, v0, v1; ID3D11ShaderResourceView* srv; bool ok; };
    BarRect bar_rect[2] = {};
    float bar_left = 32, bar_right = 288;
    uint64_t bar_drawn_at = ~0ull;
    int bar_drawn_buf = -1;
    bool loading_bar(const HwVtx* v, const RState& draw) {
        if (draw.textured || draw.semi || g_in_race) return false;
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
        bool used = true, rest = true;
        for (int i = 0; i < 3; i++) {
            x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
            y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
            uint32_t c = v[i].color & 0xFFFFFF;
            used &= c == 0x323232u || c == 0;
            rest &= c == 0x9B6636u || c == 0xDFC989u;
        }
        if ((!used && !rest) || y1 - y0 < 10 || y1 - y0 > 14 || x1 - x0 > 260) return false;
        int buf = y0 >= 256.0f ? 1 : 0;
        float pos = used ? x1 : x0;
        if (used) bar_left = x0; else bar_right = x1;
        if (bar_drawn_at == presents && bar_drawn_buf == buf) return true;   // the quad's other triangles
        BarRect r = bar_rect[buf];
        if (!r.ok && bar_rect[1 - buf].ok) {   // drawn into the other frame buffer only
            r = bar_rect[1 - buf];
            float dy = buf ? 256.0f : -256.0f;
            r.y0 += dy; r.y1 += dy;
        }
        if (!r.ok || !r.srv) return false;     // no HD bar seen: draw the game's quads
        bar_drawn_at = presents;
        bar_drawn_buf = buf;
        float w = std::max(1.0f, bar_right - bar_left);
        float t = std::clamp((pos - bar_left) / w, 0.0f, 1.0f);
        float xs = r.x0 + (r.x1 - r.x0) * t, us = r.u0 + (r.u1 - r.u0) * t;
        RECT sc = scissor_for(draw);
        auto quad = [](HwVtx* q, float qx0, float qy0, float qx1, float qy1, uint32_t ct, uint32_t cb,
                       float qu0, float qv0, float qu1, float qv1, uint32_t tex) {
            q[0] = {qx0, qy0, 1.0f, ct, qu0, qv0, tex, 0}; q[1] = {qx1, qy0, 1.0f, ct, qu1, qv0, tex, 0};
            q[2] = {qx0, qy1, 1.0f, cb, qu0, qv1, tex, 0}; q[3] = q[1];
            q[4] = {qx1, qy1, 1.0f, cb, qu1, qv1, tex, 0}; q[5] = q[2];
        };
        HwVtx q[6];
        if (t > 0) {   // used part: a recessed groove, shaded darker at the top
            quad(q, r.x0, r.y0, xs, r.y1, rgba(8, 11, 16), rgba(30, 36, 46), 0, 0, 0, 0, 0);
            push(q, 6, 0, sc);
        }
        if (t < 1) {
            quad(q, xs, r.y0, r.x1, r.y1, 0xFFFFFFFFu, 0xFFFFFFFFu, us, r.v0, r.u1, r.v1,
                 (uint32_t)(F_HD | F_RAW) << 22);
            push(q, 6, 0, sc, r.srv);
        }
        all_prims++;
        return true;
    }

    // ---- widescreen menus ----------------------------------------------------
    // 2D screens keep their 4:3 layout; the HD wall's edge tiles carry side
    // strips (the wall continued past the screen edge), drawn into the
    // pillarbox bars at present with the tile's colour and fade. The menu
    // wall is drawn through the GTE (it tilts and zooms in transitions), so a
    // strip continues its tile's projected quad: its top and bottom edges are
    // extended outward, and neighbouring rows share their corners. (A box
    // around each tile stair-stepped and left notches at the 4:3 edge.)
    struct SidePiece {
        ID3D11ShaderResourceView* srv;
        float x[4], y[4];        // draw-area pixels (may lie outside it): inner top, outer top, inner bottom, outer bottom
        float v0, v1;            // rows of the strip (normalised)
        float area_w;
        uint32_t color[4];       // per corner, as x / y
        bool raw;
        bool flat;               // a 2D sprite (squeezed with the 2D layer), not GTE-projected
        bool right;              // right-hand strip (else left)
        int ax, ay;              // VRAM origin of the draw area (frame buffer) it was drawn into
        bool operator==(const SidePiece& o) const {
            return srv == o.srv && memcmp(x, o.x, sizeof x) == 0 && memcmp(y, o.y, sizeof y) == 0;
        }
    };
    // Corners of the HD tile being drawn: its triangles arrive one by one.
    struct TileCorners { ID3D11ShaderResourceView* srv; float u0, u1, v0, v1; HwVtx c[4]; unsigned have; };
    TileCorners tile_acc{};
    // side_buf: the latest set drawn into each frame buffer. The game draws
    // into one buffer while showing the other (and now and then shows the
    // same one twice), so in a moving transition the strips to show are the
    // ones drawn into the buffer on screen, not the newest.
    std::vector<SidePiece> side_pending, side_shown;
    std::vector<std::vector<SidePiece>> side_buf;
    void sides_swap() {
        side_shown.swap(side_pending);
        if (side_shown.empty()) { side_buf.clear(); return; }
        const SidePiece& f = side_shown[0];
        for (auto& b : side_buf)
            if (b[0].ax == f.ax && b[0].ay == f.ay) { b = side_shown; return; }
        if (side_buf.size() >= 4) side_buf.erase(side_buf.begin());
        side_buf.push_back(side_shown);
    }
    // A full-screen HD picture with side strips (boot loading screen): kept
    // while that VRAM rectangle is shown, until something replaces it.
    struct UploadSides { int x, y, w, h; ID3D11ShaderResourceView* srv[2]; float texels[2]; float edge_black[2]; };
    // Share of black pixels in the outer 8 columns of a VRAM rectangle (left / right).
    void edge_black(int x, int y, int w, int h, float out[2]) {
        const uint16_t* vr = soft->vram();
        for (int k = 0; k < 2; k++) {
            int n = 0, blk = 0;
            for (int yy = y; yy < y + h; yy += 2)
                for (int c = 0; c < 8 && c < w; c++) {
                    int xx = k ? x + w - 1 - c : x + c;
                    blk += (vr[(yy & 511) * 1024 + (xx & 1023)] & 0x7FFF) == 0;
                    n++;
                }
            out[k] = n ? (float)blk / n : 0.0f;
        }
    }
    std::vector<UploadSides> upload_sides;
    void drop_upload_sides(int x, int y, int w, int h) {
        upload_sides.erase(std::remove_if(upload_sides.begin(), upload_sides.end(),
                                          [&](const UploadSides& u) {
                                              return u.x < x + w && x < u.x + u.w && u.y < y + h && y < u.y + u.h;
                                          }),
                           upload_sides.end());
    }
    // Side pieces of the upload shown by display d (draw-area relative).
    void add_upload_sides(const DisplayInfo& d, std::vector<SidePiece>& out) {
        for (const UploadSides& u : upload_sides) {
            if ((int)d.x < u.x || (int)d.y < u.y || (int)(d.x + d.w) > u.x + u.w || (int)(d.y + d.h) > u.y + u.h) continue;
            float rx0 = (float)(u.x - (int)d.x), rx1 = rx0 + (float)u.w, ry0 = (float)(u.y - (int)d.y);
            // The race loading screen paints black over the picture's edges:
            // a strip would then float beyond a black band, so leave it out.
            float now[2];
            edge_black(u.x, u.y, u.w, u.h, now);
            for (int k = 0; k < 2; k++) {
                if (!u.srv[k] || now[k] > u.edge_black[k] + 0.5f) continue;
                float w = u.texels[k], xi = k ? rx1 : rx0, xo = k ? rx1 + w : rx0 - w, yb = ry0 + (float)u.h;
                SidePiece p{u.srv[k], {xi, xo, xi, xo}, {ry0, ry0, yb, yb}, 0, 1, (float)d.w,
                            {0xFF808080u, 0xFF808080u, 0xFF808080u, 0xFF808080u}, true, false, k == 1, (int)d.x, (int)d.y};
                out.push_back(p);
            }
        }
    }

    void add_sides(const HwVtx* v, int n, const RState& s, const HdAssets::Hit& h) {
        float u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v;
        for (int i = 1; i < n; i++) {
            u0 = std::min(u0, v[i].u); u1 = std::max(u1, v[i].u);
            v0 = std::min(v0, v[i].v); v1 = std::max(v1, v[i].v);
        }
        float texels = (u1 - u0) / h.ku;
        if (texels < 1 || v1 <= v0 || side_pending.size() > 64) return;
        // Collect the tile's corners (0 = u0 v0, 1 = u1 v0, 2 = u0 v1, 3 = u1 v1)
        // over its triangles; the strips go out once all four are known.
        TileCorners& t = tile_acc;
        if (t.srv != h.srv || t.u0 != u0 || t.u1 != u1 || t.v0 != v0 || t.v1 != v1) t = {h.srv, u0, u1, v0, v1, {}, 0};
        for (int i = 0; i < n; i++) {
            bool lu = v[i].u == u0, hu = v[i].u == u1, lv = v[i].v == v0, hv = v[i].v == v1;
            if (!(lu || hu) || !(lv || hv)) continue;
            int c = (hu ? 1 : 0) | (hv ? 2 : 0);
            t.c[c] = v[i];
            t.have |= 1u << c;
        }
        if (t.have != 15) return;
        t.have = 0;
        float ox = (float)s.clip_x0, oy = (float)s.clip_y0;
        // Strips belong to the tile's screen-left / screen-right edge, top row
        // at the top, also for a tile drawn mirrored.
        bool uflip = t.c[0].x + t.c[2].x > t.c[1].x + t.c[3].x, vflip = t.c[0].y + t.c[1].y > t.c[2].y + t.c[3].y;
        auto at = [&](int right, int bottom) -> const HwVtx& {
            return t.c[((right != 0) != uflip ? 1 : 0) | ((bottom != 0) != vflip ? 2 : 0)];
        };
        for (int k = 0; k < 2; k++) {
            if (!h.side[k]) continue;
            float f = h.side_texels[k] / texels;                  // strip width as a share of the tile's
            const HwVtx &it = at(k, 0), &ot = at(!k, 0), &ib = at(k, 1), &ob = at(!k, 1);
            float xt = it.x + (it.x - ot.x) * f, yt = it.y + (it.y - ot.y) * f;   // along the top edge, outward
            float xb = ib.x + (ib.x - ob.x) * f, yb = ib.y + (ib.y - ob.y) * f;   // along the bottom edge
            SidePiece p{h.side[k], {it.x - ox, xt - ox, ib.x - ox, xb - ox}, {it.y - oy, yt - oy, ib.y - oy, yb - oy},
                        v0, v1, (float)(s.clip_x1 - s.clip_x0 + 1), {it.color, it.color, ib.color, ib.color},
                        ((v[0].tex >> 22) & F_RAW) != 0, !s.world3d, k == 1, s.clip_x0, s.clip_y0};
            if (std::find(side_pending.begin(), side_pending.end(), p) == side_pending.end()) side_pending.push_back(p);
        }
    }

    // vp: where the display is shown; ws: horizontal squeeze of its 2D layer.
    void draw_sides(const D3D11_VIEWPORT& vp, float ws, const DisplayInfo& d) {
        std::vector<SidePiece> pieces;
        add_upload_sides(d, pieces);
        const std::vector<SidePiece>* gen = &side_shown;
        for (const auto& b : side_buf)
            if (b[0].ax == (int)d.x && b[0].ay == (int)d.y) gen = &b;
        pieces.insert(pieces.end(), gen->begin(), gen->end());
        if (pieces.empty() || !g_cfg.widescreen || !hud_mode) return;
        float bw = std::min((float)out_w, (float)out_h * 16.0f / 9.0f);   // 16:9 box
        float bx0 = ((float)out_w - bw) * 0.5f, bx1 = bx0 + bw;
        std::vector<HwVtx> q;
        ID3D11ShaderResourceView* srv = nullptr;
        std::vector<std::pair<ID3D11ShaderResourceView*, uint32_t>> runs;   // texture, vertex count
        float kx = 1024.0f / (float)out_w, ky = 512.0f / (float)out_h;
        for (const SidePiece& p : pieces) {
            float W = p.area_w, sy = vp.Height / (float)std::max(1, (int)d.h);
            float k = p.flat ? ws : 1.0f;   // GTE-projected art is already laid out for the projection
            auto X = [&](float x) { return vp.TopLeftX + (W * 0.5f + (x - W * 0.5f) * k) * vp.Width / W; };
            auto Y = [&](float y) { return vp.TopLeftY + y * sy; };
            uint32_t tex = (uint32_t)(F_HD | (p.raw ? F_RAW : 0)) << 22;
            float ui = p.right ? 0.0f : 1.0f, uo = 1.0f - ui;   // strip u at the tile edge / outer end
            HwVtx c4[4];
            for (int r = 0; r < 2; r++) {   // top, bottom edge
                int i = 2 * r, o = i + 1;
                float ix = X(p.x[i]), iy = Y(p.y[i]), oxs = X(p.x[o]), oys = Y(p.y[o]);
                // overlap the tile by a few pixels: the scaled display blurs its
                // edge into the black outside, which would show as a dark seam
                float dx = ix - oxs, dy = iy - oys, len = std::max(std::sqrt(dx * dx + dy * dy), 1.0f), ov = 3.0f;
                ix += dx / len * ov; iy += dy / len * ov;
                float uin = ui + (ui - uo) * ov / len, vv = r ? p.v1 : p.v0;
                c4[i] = HwVtx{ix * kx, iy * ky, 1.0f, p.color[i], uin, vv, tex, 0};
                c4[o] = HwVtx{oxs * kx, oys * ky, 1.0f, p.color[o], uo, vv, tex, 0};
            }
            q.insert(q.end(), {c4[0], c4[1], c4[2], c4[1], c4[3], c4[2]});
            if (p.srv != srv || runs.empty()) { runs.push_back({p.srv, 0}); srv = p.srv; }
            runs.back().second += 6;
        }
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        memcpy(m.pData, q.data(), q.size() * sizeof(HwVtx));
        ctx->Unmap(vb, 0);
        UINT stride = sizeof(HwVtx), off = 0;
        ctx->IASetInputLayout(layout);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->RSSetState(rs);
        D3D11_VIEWPORT full{0, 0, (float)out_w, (float)out_h, 0, 1};
        ctx->RSSetViewports(1, &full);
        D3D11_RECT sc{(LONG)bx0, (LONG)vp.TopLeftY, (LONG)bx1, (LONG)(vp.TopLeftY + vp.Height)};
        ctx->RSSetScissorRects(1, &sc);
        ctx->OMSetBlendState(blend[BLEND_PREMUL], nullptr, 0xFFFFFFFF);
        UINT start = 0;
        for (auto& [t, cnt] : runs) {
            ctx->PSSetShaderResources(3, 1, &t);
            ctx->Draw(cnt, start);
            start += cnt;
        }
        ID3D11ShaderResourceView* none = nullptr;
        ctx->PSSetShaderResources(3, 1, &none);
        ctx->RSSetViewports(1, &vp);
    }
    // Drawing into VRAM that holds replaced artwork invalidates it.
    void hd_drawn(const RState& s) {
        if (!hd.active()) return;
        RECT a{s.clip_x0, s.clip_y0, s.clip_x1, s.clip_y1};
        if (memcmp(&a, &hd_area, sizeof a) == 0) return;
        hd_area = a;
        hd.on_overwrite(s.clip_x0, s.clip_y0, s.clip_x1 - s.clip_x0 + 1, s.clip_y1 - s.clip_y0 + 1);
    }

    void push_prim(HwVtx* v, int n, const RState& s) {
        all_prims++;
        RECT sc = scissor_for(s);
        if (s.textured && hd.active() && push_hd(v, n, s, sc)) return;
        uint32_t base = (s.textured ? F_TEXTURED : 0) | (s.raw ? F_RAW : 0);
        if (s.textured && g_cfg.texture_filter) base |= F_FILTER;   // 3D primitives only
        if (s.textured) base |= F_CLAMP;
        if (!s.semi) {
            for (int i = 0; i < n; i++) v[i].tex = pack_tex(s, base);
            push(v, n, 0, sc);
            return;
        }
        if (s.textured) {
            for (int i = 0; i < n; i++) v[i].tex = pack_tex(s, base | F_PASS_OPAQUE);
            push(v, n, 0, sc);
            for (int i = 0; i < n; i++) v[i].tex = pack_tex(s, base | F_PASS_SEMI);
            push(v, n, 1 + (int)s.semi_mode, sc);
        } else {
            for (int i = 0; i < n; i++) v[i].tex = pack_tex(s, base);
            push(v, n, 1 + (int)s.semi_mode, sc);
        }
    }
    static uint32_t rgba(int r, int g, int b) { return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | 0xFF000000u; }

    void bind_draw_state() {
        UINT stride = sizeof(HwVtx), off = 0;
        ctx->IASetInputLayout(layout);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        if (menu_hd && !font_srv) font_srv = overlay.font(ctx);
        ID3D11ShaderResourceView* srvs[3] = {vram_srv, nullptr, font_srv};
        ctx->PSSetShaderResources(0, 3, srvs);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->RSSetState(rs);
        D3D11_VIEWPORT vp{0, 0, 1024.0f * sx, 512.0f * sy, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rt_rtv, nullptr);
    }

    void flush() {
        flush_gen++;
        cands.clear();     // mid-list flush: undecided 2D primitives stay as world sprites
        if (!ok || batches.empty()) { verts.clear(); batches.clear(); return; }
        if (!dirty.empty()) upload_dirty();
        D3D11_MAPPED_SUBRESOURCE m;
        ctx->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        memcpy(m.pData, verts.data(), verts.size() * sizeof(HwVtx));
        ctx->Unmap(vb, 0);
        bind_draw_state();
        ID3D11ShaderResourceView* bound_hd = nullptr;
        for (auto& b : batches) {
            static const float f05[4] = {0.5f, 0.5f, 0.5f, 0.5f}, f025[4] = {0.25f, 0.25f, 0.25f, 0.25f};
            if (b.hd != bound_hd) { bound_hd = b.hd; ctx->PSSetShaderResources(3, 1, &bound_hd); }
            ctx->OMSetBlendState(blend[b.blend], b.blend == 4 ? f025 : f05, 0xFFFFFFFF);
            ctx->RSSetScissorRects(1, &b.scissor);
            ctx->Draw(b.count, b.start);
        }
        if (bound_hd) { ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(3, 1, &none); }
        verts.clear();
        batches.clear();
    }

    // ---- widescreen HUD ----------------------------------------------------
    // The 3D scene is widened through the GTE, so 2D primitives placed from
    // projected points (smoke, sparks, position markers) are already right.
    // Only the HUD must be pulled back to 4:3 proportions. DD2 links the HUD
    // in front of every 3D primitive of its display list, so 2D primitives
    // are kept as candidates until the list ends, and a later 3D primitive in
    // the same list demotes them to world sprites.
    struct Cand { uint32_t start, count; float x0, w; };
    std::vector<Cand> cands;
    uint32_t flush_gen = 0;

    bool hud_active() const { return hud_mode && pgxp_ws_scale() < 1.0 && (frame3d || gte_prims > 30); }

    struct Box { float x0, x1, y0, y1; };
    Box extent(const Cand& c) const {
        const HwVtx* q = &verts[c.start];
        Box b{q[0].x, q[0].x, q[0].y, q[0].y};
        for (uint32_t i = 1; i < c.count; i++) {
            b.x0 = std::min(b.x0, q[i].x); b.x1 = std::max(b.x1, q[i].x);
            b.y0 = std::min(b.y0, q[i].y); b.y1 = std::max(b.y1, q[i].y);
        }
        return b;
    }
    void squeeze_to(const Cand& c, float anchor) {
        float ws = (float)pgxp_ws_scale();
        HwVtx* q = &verts[c.start];
        for (uint32_t i = 0; i < c.count; i++) q[i].x = anchor + (q[i].x - anchor) * ws;
    }
    bool valid(const Cand& c) const { return c.w >= 64 && c.start + c.count <= verts.size(); }

    // Squeeze a set of HUD primitives. hud=1: the HUD keeps its 4:3 layout,
    // centred. hud=2: the HUD is split into blocks (primitives touching each
    // other on the same rows, e.g. "Speed 069 KPH") and each block is pulled
    // to the nearest screen edge or kept centred, so text never splits.
    void squeeze_hud(std::vector<Cand>& list) {
        std::vector<Box> box(list.size());
        std::vector<int> parent(list.size());
        for (size_t i = 0; i < list.size(); i++) {
            parent[i] = (int)i;
            if (valid(list[i])) box[i] = extent(list[i]);
        }
        auto skip = [&](size_t i) { return !valid(list[i]) || box[i].x1 - box[i].x0 > list[i].w * 0.9f; };  // full-screen overlay
        if (hud_mode != 2) {
            for (size_t i = 0; i < list.size(); i++)
                if (!skip(i)) squeeze_to(list[i], list[i].x0 + list[i].w * 0.5f);
            return;
        }
        std::function<int(int)> find = [&](int i) { return parent[i] == i ? i : parent[i] = find(parent[i]); };
        const float GAP = 8.0f;
        for (size_t i = 0; i < list.size(); i++) {
            if (skip(i)) continue;
            for (size_t j = i + 1; j < list.size(); j++) {
                if (skip(j)) continue;
                const Box &p = box[i], &q = box[j];
                bool xnear = p.x0 <= q.x1 + GAP && q.x0 <= p.x1 + GAP;
                bool ynear = p.y0 <= q.y1 + 2 && q.y0 <= p.y1 + 2;
                if (xnear && ynear) parent[find((int)i)] = find((int)j);
            }
        }
        std::vector<Box> group(list.size(), Box{1e9f, -1e9f, 0, 0});
        for (size_t i = 0; i < list.size(); i++) {
            if (skip(i)) continue;
            Box& g = group[find((int)i)];
            g.x0 = std::min(g.x0, box[i].x0);
            g.x1 = std::max(g.x1, box[i].x1);
        }
        for (size_t i = 0; i < list.size(); i++) {
            if (skip(i)) continue;
            const Box& g = group[find((int)i)];
            const Cand& c = list[i];
            float rel = ((g.x0 + g.x1) * 0.5f - c.x0) / c.w;
            float anchor = c.x0 + c.w * 0.5f;
            if (g.x1 - g.x0 < c.w * 0.5f) anchor = rel < 1.0f / 3 ? c.x0 : rel > 2.0f / 3 ? c.x0 + c.w : anchor;
            squeeze_to(c, anchor);
        }
    }
    // ---- HD menu text -------------------------------------------------------
    // A glyph of the game's text system: draw its character with the vector
    // font over the glyph's own cell (same place, size, colour and blending),
    // in place of the 320x240 sprite. v: the quad's first triangle
    // (top-left, top-right, bottom-left).
    bool push_text_glyph(HwVtx* v, std::vector<HwVtx>& out, int& blend_mode, const RState& draw) {
        if (g_dma_packet == last_glyph_pkt && g_dma_list_no == last_glyph_list) return true;   // second triangle
        TextGlyph tg;
        if (!text_glyph(g_dma_packet, tg)) return false;
        last_glyph_pkt = g_dma_packet;
        last_glyph_list = g_dma_list_no;
        float du = v[1].u - v[0].u, dv = v[2].v - v[0].v;
        if (du < 1 || dv < 1 || v[1].x <= v[0].x || v[2].y <= v[0].y) return false;   // flipped: keep the sprite
        float kx = (v[1].x - v[0].x) / du, ky = (v[2].y - v[0].y) / dv;   // screen px per texel
        int u0 = (int)v[0].u, v0 = (int)v[0].v;
        GlyphInk ink;
        FontGlyph fg;
        if (tg.c == ' ' || !glyph_ink(draw, soft->vram(), u0, v0, u0 + (int)du, v0 + (int)dv, ink) ||
            !overlay.glyph(tg.c, fg) || !fg.ink)
            return true;   // nothing visible
        FontMetrics fm = overlay.metrics();
        float top_v = tg.lower_only ? fm.x_top : fm.cap_top;
        float y_cap = v[0].y + tg.cap_v * ky, y_base = v[0].y + tg.base_v * ky;
        float s = (y_base - y_cap) / (fm.base - top_v);           // screen px per atlas px (vertical)
        float sxs = s * kx / ky;                                  // the art's own aspect
        float cx = v[0].x + kx * (ink.l + ink.r) * 0.5f;
        cx += text_layout(tg, sxs, y_base - y_cap)[tg.j];
        float x0 = cx - (fg.ink_l + fg.ink_r) * 0.5f * sxs, x1 = x0 + fg.w * sxs;
        float y0 = y_base - fm.base * s, y1 = y0 + fg.h * s;
        // colour: the glyph's fill, modulated like the sprite
        uint32_t mod = v[0].color;
        auto col = [&](uint32_t rgb) {
            int c[3];
            for (int k = 0; k < 3; k++) {
                int t = (rgb >> (8 * k)) & 255, m = (mod >> (8 * k)) & 255;
                c[k] = draw.raw ? t : std::min(255, t * m / 128);
            }
            return rgba(c[0], c[1], c[2]);
        };
        (void)x1; (void)y0; (void)y1;
        uint32_t ct = col(ink.top), cb = col(ink.bot);
        blend_mode = draw.semi && ink.stp ? 1 + (int)draw.semi_mode : 0;
        emit_glyph(out, fg, x0, y_base, sxs, s, ct, cb, (uint32_t)blend_mode);
        return true;
    }

    // One vector-font glyph: cell left edge x0, baseline y_base, scale sx/sy
    // (screen px per atlas px), vertical gradient ct -> cb between the cap
    // line and the baseline. win: blend mode (see the pixel shader).
    void emit_glyph(std::vector<HwVtx>& out, const FontGlyph& fg, float x0, float y_base, float sx, float sy,
                    uint32_t ct, uint32_t cb, uint32_t win) {
        FontMetrics fm = overlay.metrics();
        float x1 = x0 + fg.w * sx, y0 = y_base - fm.base * sy, y1 = y0 + fg.h * sy;
        uint32_t tex = F_FONT << 22;
        float ya = y0 + fm.cap_top * sy, yb = y_base;
        float fv0 = fg.v0, fv1 = fg.v1, fva = fv0 + (fv1 - fv0) * fm.cap_top / fg.h, fvb = fv0 + (fv1 - fv0) * fm.base / fg.h;
        auto vtx = [&](float x, float y, float u, float vv, uint32_t c) { return HwVtx{x, y, 1.0f, c, u, vv, tex, win, 0}; };
        auto quad = [&](float ya_, float yb_, float va_, float vb_, uint32_t c0, uint32_t c1) {
            HwVtx a = vtx(x0, ya_, fg.u0, va_, c0), b = vtx(x1, ya_, fg.u1, va_, c0);
            HwVtx c = vtx(x0, yb_, fg.u0, vb_, c1), d = vtx(x1, yb_, fg.u1, vb_, c1);
            out.insert(out.end(), {a, b, c, b, d, c});
        };
        quad(y0, ya, fv0, fva, ct, ct);
        quad(ya, yb, fva, fvb, ct, cb);
        quad(yb, y1, fvb, fv1, cb, cb);
    }

    // A word image (message, pause menu item, button label): its text in the
    // vector font, stretched over the image's ink box, in the image's colours
    // with a soft drop shadow, drawn where the sprite would have been.
    uint32_t last_word_pkt = 0, last_word_list = 0;
    void push_word(const HudItem& it, const RState& draw, const RState& clip, uint32_t mod, bool world) {
        if (g_dma_packet == last_word_pkt && g_dma_list_no == last_word_list) return;   // second triangle
        last_word_pkt = g_dma_packet;
        last_word_list = g_dma_list_no;
        const char* t = hud_word_text(it.id);
        FontMetrics fm = overlay.metrics();
        float pen = 0, hl = 0, hr = 0;
        bool any = false;
        for (const char* q = t; *q; q++) {
            FontGlyph g;
            if (!overlay.glyph((unsigned char)*q, g)) continue;
            if (g.ink) {
                if (!any) hl = pen + g.ink_l - g.pad;
                hr = pen + g.ink_r - g.pad;
                any = true;
            }
            pen += g.adv;
        }
        if (!any || hr <= hl) return;
        float X0 = it.x0 + (float)clip.clip_x0, X1 = it.x1 + (float)clip.clip_x0;
        float Y0 = it.y0 + (float)clip.clip_y0, Y1 = it.y1 + (float)clip.clip_y0;
        float sy = (Y1 - Y0) / (fm.base - fm.cap_top), sx = (X1 - X0) / (hr - hl);
        auto col = [&](uint32_t rgb, int a) {
            int c[3];
            for (int k = 0; k < 3; k++) {
                int v = (rgb >> (8 * k)) & 255, m = (mod >> (8 * k)) & 255;
                c[k] = draw.raw ? v : std::min(255, v * m / 128);
            }
            return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)a << 24);
        };
        int bm = draw.semi && it.stp ? 1 + (int)draw.semi_mode : 0;
        std::vector<HwVtx> q;
        float sh = std::max(0.5f, (Y1 - Y0) * 0.08f);
        for (int pass = bm == 0 ? 0 : 1; pass < 2; pass++) {   // shadow only under opaque text
            float x = X0 - hl * sx + (pass ? 0 : sh), y = Y1 + (pass ? 0 : sh);
            uint32_t ct = pass ? col(it.rgb, 255) : 0x99000000u, cb = pass ? col(it.rgb2, 255) : 0x99000000u;
            for (const char* c = t; *c; c++) {
                FontGlyph g;
                if (!overlay.glyph((unsigned char)*c, g)) continue;
                if (g.ink) emit_glyph(q, g, x - g.pad * sx, y, sx, sy, ct, cb, (uint32_t)bm);
                x += g.adv * sx;
            }
        }
        if (q.empty()) return;
        all_prims++;
        if (world) { gte_prims++; cands.clear(); }
        uint32_t gen = flush_gen, start = (uint32_t)verts.size();
        push(q.data(), (int)q.size(), bm <= 1 ? BLEND_PREMUL : bm == 3 ? 3 : 2, scissor_for(draw));
        if (world || gen != flush_gen || !hud_mode || pgxp_ws_scale() >= 1.0) return;
        cands.push_back({start, (uint32_t)verts.size() - start, (float)clip.clip_x0, (float)(clip.clip_x1 - clip.clip_x0 + 1)});
    }

    // Word images placed through the GTE (front-end button labels).
    bool word_3d(HwVtx* v, const RState& s) {
        if (!menu_hd || !g_dma_packet || !s.textured || !hud_word_size(s.uv_u1 - s.uv_u0, s.uv_v1 - s.uv_v0)) return false;
        float x0 = std::min({v[0].x, v[1].x, v[2].x}), x1 = std::max({v[0].x, v[1].x, v[2].x});
        float y0 = std::min({v[0].y, v[1].y, v[2].y}), y1 = std::max({v[0].y, v[1].y, v[2].y});
        HudItem it;
        if (!hud_classify(s, soft->vram(), x0, y0, x1, y1, it) || it.kind != HUD_WORD) return false;
        if (hud_word_screen(it.id)) {
            // A race message whose corners happened to match a world vertex
            // projected onto the same pixel: it is a screen sprite (drawn
            // as 3D it lost the widescreen squeeze and its pixel grid, and
            // the "Race Over" banner jumped from frame to frame).
            for (int i = 0; i < 3; i++) { v[i].x = std::round(v[i].x); v[i].y = std::round(v[i].y); v[i].w = 1.0f; }
            push_2d(v, 3, s, s);
            return true;
        }
        push_word(it, s, s, v[0].color, true);
        return true;
    }

    // Text glyphs replace their sprite whether or not the game placed them
    // through the GTE (menu strings are): true when handled.
    bool text_glyph_2d(HwVtx* v, int n, const RState& draw, const RState& clip, bool world = false) {
        if (!menu_hd || !g_dma_packet || !draw.textured || n != 3) return false;
        std::vector<HwVtx> q;
        int bm = 0;
        if (!push_text_glyph(v, q, bm, draw)) return false;
        if (q.empty()) return true;
        all_prims++;
        if (world) {   // placed through the GTE: counts and sorts like the 3D sprite it replaces
            gte_prims++;
            cands.clear();
        }
        uint32_t gen = flush_gen, start = (uint32_t)verts.size();
        push(q.data(), (int)q.size(), bm <= 1 ? BLEND_PREMUL : bm == 3 ? 3 : 2, scissor_for(draw));
        // a 2D glyph (pause menu in a race) is squeezed with the HUD like the sprite would be
        if (world || gen != flush_gen || !hud_mode || pgxp_ws_scale() >= 1.0) return true;
        cands.push_back({start, (uint32_t)verts.size() - start, (float)clip.clip_x0, (float)(clip.clip_x1 - clip.clip_x0 + 1)});
        return true;
    }

    // Controller screen (front end): the game shows a 3D model of the pad
    // (NeGcon or PlayStation pad, ~200 untextured GTE polygons). Seen by the
    // screen's header icon (HD art c7ee5904), the model is hidden and the
    // picture of the pad the prompts follow (hd/ui_pad_xbox.png or
    // ui_pad_dualsense.png, tools/hd_pads.py) is drawn in its place, fitted
    // into the box the model covered the frame before.
    bool pad_screen = false, pad_screen_seen = false;
    bool pad_drawn[2] = {}, pad_box_ok[2] = {};      // per display buffer (VRAM y 0..255 / 256..511)
    float pad_box[2][4] = {}, pad_cur[2][4] = {{1e9f, 1e9f, -1e9f, -1e9f}, {1e9f, 1e9f, -1e9f, -1e9f}};
    bool pad_picture(const HwVtx* v, int n, const RState& s, const RVtx* in) {
        if (!pad_screen || g_in_race || !hd.active()) return false;
        ID3D11ShaderResourceView* srv = hd.named(prompt_style() == 2 ? "ui_pad_dualsense" : "ui_pad_xbox");
        if (!srv) return false;
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
        for (int i = 1; i < n; i++) {
            x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
            y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
        }
        int b = (y0 + y1) * 0.5f >= 256.0f ? 1 : 0;
        float* box = pad_box[b];
        if (s.textured) {
            // the model's textured parts (logo plate, d-pad, Start / Select):
            // in front of the wall's plane (depth 240) and inside the body
            if (!s.persp || !pad_box_ok[b]) return false;
            for (int i = 0; i < n; i++)
                if (in[i].w < 150.0f || in[i].w > 236.0f) return false;
            if (x0 < box[0] - 1 || x1 > box[2] + 1 || y0 < box[1] - 1 || y1 > box[3] + 1) return false;
        } else {
            float* c = pad_cur[b];
            c[0] = std::min(c[0], x0); c[1] = std::min(c[1], y0);
            c[2] = std::max(c[2], x1); c[3] = std::max(c[3], y1);
        }
        gte_prims++;
        all_prims++;
        if (pad_drawn[b] || !pad_box_ok[b]) return true;
        pad_drawn[b] = true;
        float bw = box[2] - box[0], bh = box[3] - box[1];
        float k = std::min(bw / 136.0f, bh / 100.0f) * 1.04f;   // picture frame: 136 x 100 texels
        float cx = (box[0] + box[2]) * 0.5f, cy = (box[1] + box[3]) * 0.5f;
        float qx0 = cx - 68.0f * k, qx1 = cx + 68.0f * k, qy0 = cy - 50.0f * k, qy1 = cy + 50.0f * k;
        uint32_t tex = (uint32_t)(F_HD | F_RAW) << 22;
        auto mk = [&](float px, float py, float u, float vv) { return HwVtx{px, py, 1.0f, 0xFFFFFFFFu, u, vv, tex, 0}; };
        HwVtx q[6];
        q[0] = mk(qx0, qy0, 0, 0); q[1] = mk(qx1, qy0, 1, 0); q[2] = mk(qx0, qy1, 0, 1);
        q[3] = q[1]; q[4] = mk(qx1, qy1, 1, 1); q[5] = q[2];
        push(q, 6, BLEND_PREMUL, scissor_for(s), srv);
        return true;
    }
    void pad_frame_end() {
        pad_screen = pad_screen_seen;
        pad_screen_seen = false;
        for (int b = 0; b < 2; b++) {
            float* c = pad_cur[b];
            pad_drawn[b] = false;
            // the box of the last frame that drew the model into this buffer;
            // forgotten once the screen is left
            if (c[2] > c[0]) { memcpy(pad_box[b], c, sizeof pad_box[b]); pad_box_ok[b] = true; }
            else if (!pad_screen) pad_box_ok[b] = false;
            c[0] = c[1] = 1e9f;
            c[2] = c[3] = -1e9f;
        }
    }

    // HD sky (hd/sky_<track>.png, tools/hd_sky.py): the race sky is a dome
    // of 64x64 panels linked at the deepest ordering-table entry, drawn first.
    // Its first polygon in a display list becomes one quad over the whole
    // drawing area that looks the panorama up per pixel from the camera's
    // view direction; the dome's own polygons are dropped. Camera: rotation
    // at 0x8007175C (view = M (world - P), 4.12), GTE H / OFX / OFY and the
    // widescreen factor, so the horizon sits where the game's projection
    // puts it.
    uint32_t sky_list = ~0u;
    bool sky_hd(const RState& s) {
        if (!g_in_race || !g_cfg.hd_sky || !hd.active()) return false;
        static const char* const names[12] = {nullptr, "sky_pine_hills", "sky_chalk_canyon", "sky_black_sail",
                                              "sky_ultimate", "sky_ccr", "sky_liberty_city", "sky_motorplex",
                                              "sky_colosseum", "sky_the_pit", "sky_red_pike", "sky_death_bowl"};
        uint32_t type = mem_r32(0x80079BE4);   // track type 1..11 (race tracks, then arenas)
        if (type < 1 || type > 11) return false;
        ID3D11ShaderResourceView* srv = hd.named(names[type]);
        if (!srv) return false;
        gte_prims++;
        all_prims++;
        if (sky_list == g_dma_list_no) return true;
        sky_list = g_dma_list_no;
        float M[9];
        for (int k = 0; k < 9; k++) M[k] = (float)(int16_t)mem_r16(0x8007175C + 2 * k) / 4096.0f;
        float H = (float)(gte_cfc2(nullptr, 26) & 0xFFFF);
        float ofx = (float)(int32_t)gte_cfc2(nullptr, 24) / 65536.0f, ofy = (float)(int32_t)gte_cfc2(nullptr, 25) / 65536.0f;
        float ws = (float)pgxp_ws_scale();
        if (H < 1) return false;
        uint32_t tex = (uint32_t)(F_HD | F_RAW) << 22;
        auto mk = [&](float x, float y) {
            float vx = (x - (float)s.clip_x0 - ofx) / (H * ws), vy = (y - (float)s.clip_y0 - ofy) / H, vz = 1.0f;
            // world direction = M^T * view direction
            float wx = M[0] * vx + M[3] * vy + M[6] * vz;
            float wy = M[1] * vx + M[4] * vy + M[7] * vz;
            float wz = M[2] * vx + M[5] * vy + M[8] * vz;
            uint32_t zb;
            memcpy(&zb, &wz, 4);
            return HwVtx{x, y, 1.0f, 0xFFFFFFFFu, wx, wy, tex, 8u, zb};
        };
        float x0 = (float)s.clip_x0, y0 = (float)s.clip_y0, x1 = (float)s.clip_x1 + 1, y1 = (float)s.clip_y1 + 1;
        HwVtx q[6] = {mk(x0, y0), mk(x1, y0), mk(x0, y1), mk(x1, y0), mk(x1, y1), mk(x0, y1)};
        push(q, 6, BLEND_PREMUL, scissor_for(s), srv);
        return true;
    }

    // Race position markers ("1ST" / "2ND" / "3RD" over the three leading
    // opponents): the game's fixed POLY_FT4 packets, one per rank and display
    // list (0x80079F64 + (rank-1) * 80 + list * 40, placed by hooks.cpp), are
    // drawn from the HD art hd/race_marker<rank>.png (tools/hd_art.py) in the
    // game's own place in the list, so nearer cars and scenery still cover them.
    bool push_marker(HwVtx* v, int n, const RState& s) {
        if (!hud_hd || !hd.active() || !s.textured || !g_dma_packet || n != 3) return false;
        uint32_t off = (g_dma_packet & 0x1FFFFF) - 0x79F64;
        if (off >= 3 * 80 || off % 40 || s.uv_u1 - s.uv_u0 != 31 || s.uv_v1 - s.uv_v0 != 25) return false;
        static const char* const names[3] = {"race_marker1", "race_marker2", "race_marker3"};
        ID3D11ShaderResourceView* srv = hd.named(names[off / 80]);
        if (!srv) return false;
        all_prims++;
        uint32_t tex = pack_tex(s, F_HD | (s.raw ? F_RAW : 0));
        uint32_t mode = s.semi ? 1 + s.semi_mode : 0;
        for (int i = 0; i < n; i++) {
            v[i].u = (v[i].u - (float)s.uv_u0) / 31.0f;
            v[i].v = (v[i].v - (float)s.uv_v0) / 25.0f;
            v[i].tex = tex;
            v[i].win = mode;
        }
        push(v, n, mode <= 1 ? BLEND_PREMUL : mode == 3 ? 3 : 2, scissor_for(s), srv);
        return true;
    }

    // Push a 2D primitive, then classify it.
    void push_2d(HwVtx* v, int n, const RState& draw, const RState& clip) {
        if (n == 3 && hd.active() && loading_bar(v, draw)) return;
        if (!draw.semi && n >= 3) {   // an opaque full-screen 2D background replaces the frame
            float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
            for (int i = 1; i < n; i++) {
                x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
                y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
            }
            float cw = (float)(clip.clip_x1 - clip.clip_x0 + 1), ch = (float)(clip.clip_y1 - clip.clip_y0 + 1);
            if (x1 - x0 >= cw * 0.9f && y1 - y0 >= ch * 0.75f) wipe();
        }
        if (text_glyph_2d(v, n, draw, clip)) return;
        bool race = frame3d || gte_prims > 30;
        if ((hud_hd || menu_hd) && g_dma_packet && draw.textured) {
            float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
            for (int i = 1; i < n; i++) {
                x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
                y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
            }
            HudItem it;
            // outside race frames (the pause menu shows a still of the race) only message words
            bool hit = hud_classify(draw, soft->vram(), x0, y0, x1, y1, it);
            if (hit && it.kind == HUD_WORD && menu_hd) {
                push_word(it, draw, clip, v[0].color, false);
                return;
            }
            if (hit && it.kind != HUD_WORD && hud_hd && race) {
                all_prims++;
                // both triangles of a quad give the same item
                if (hud_pending.empty() || !(hud_pending.back() == it)) hud_pending.push_back(it);
                hud_area_w = (float)(clip.clip_x1 - clip.clip_x0 + 1);
                hud_area_h = (float)(clip.clip_y1 - clip.clip_y0 + 1);
                return;
            }
        }
        uint32_t gen = flush_gen, start = (uint32_t)verts.size();
        if (!push_marker(v, n, draw)) push_prim(v, n, draw);
        if (gen != flush_gen || !hud_mode || pgxp_ws_scale() >= 1.0) return;
        Cand c{start, (uint32_t)verts.size() - start, (float)clip.clip_x0, (float)(clip.clip_x1 - clip.clip_x0 + 1)};
        if (g_dma_packet) cands.push_back(c);      // inside a display list: decide at its end
        else if (hud_active()) { std::vector<Cand> one{c}; squeeze_hud(one); }   // drawn directly (menus)
    }
    void list_end() override {
        if (hud_active()) squeeze_hud(cands);
        cands.clear();
        if (!hud_pending.empty()) {
            hud_shown.swap(hud_pending);
            hud_at = presents;
        }
        hud_pending.clear();
    }

    // ---- Renderer interface ------------------------------------------------

    // Polygons the GPU will not draw as they come: a corner behind the camera
    // (w < 0, its position mirrored through the centre), or one so close to
    // the camera plane that it lies far outside the rasterizer's guard band
    // (the near road under the chase camera went missing). Clipped here in
    // clip space, where position (x * w, y * w, w), uv and colour all
    // interpolate linearly: to w >= NEAR_W and to the drawing area (which
    // the scissor would cut to anyway).
    static int clip_poly(HwVtx* p, int n, const RState& s) {
        for (int i = 0; i < n; i++) { p[i].x *= p[i].w; p[i].y *= p[i].w; }   // homogeneous
        // planes a * X + b * Y + c * W >= 0
        float pl[5][3] = {{0, 0, 1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
        pl[0][2] = 1;
        float L = s.clip_x0 - 4.0f, R = s.clip_x1 + 5.0f, T = s.clip_y0 - 4.0f, B = s.clip_y1 + 5.0f;
        pl[1][2] = -L; pl[2][2] = R; pl[3][2] = -T; pl[4][2] = B;
        int planes = s.clip_x1 >= s.clip_x0 && s.clip_y1 >= s.clip_y0 ? 5 : 1;
        HwVtx tmp[10];
        for (int k = 0; k < planes && n >= 3; k++) {
            auto f = [&](const HwVtx& q) { return pl[k][0] * q.x + pl[k][1] * q.y + pl[k][2] * q.w - (k == 0 ? NEAR_W : 0.0f); };
            int m = 0;
            for (int i = 0; i < n; i++) {
                const HwVtx& a = p[i];
                const HwVtx& b = p[(i + 1) % n];
                float fa = f(a), fb = f(b);
                if (fa >= 0) tmp[m++] = a;
                if ((fa >= 0) == (fb >= 0)) continue;
                float t = fa / (fa - fb);
                HwVtx c = a;
                c.x = a.x + t * (b.x - a.x);
                c.y = a.y + t * (b.y - a.y);
                c.w = a.w + t * (b.w - a.w);
                c.u = a.u + t * (b.u - a.u);
                c.v = a.v + t * (b.v - a.v);
                uint32_t col = 0;
                for (int sh = 0; sh < 32; sh += 8) {
                    float ca = (float)((a.color >> sh) & 255), cb = (float)((b.color >> sh) & 255);
                    col |= (uint32_t)std::clamp((int)(ca + t * (cb - ca) + 0.5f), 0, 255) << sh;
                }
                c.color = col;
                tmp[m++] = c;
            }
            n = m;
            for (int i = 0; i < n; i++) p[i] = tmp[i];
        }
        for (int i = 0; i < n; i++) { p[i].x /= p[i].w; p[i].y /= p[i].w; }
        return n < 3 ? 0 : n;
    }
    bool needs_clip(const HwVtx* v, const RState& s) const {
        const float G = 1024.0f;   // well inside any guard band at the highest internal resolution
        for (int i = 0; i < 3; i++)
            if (v[i].w < NEAR_W || v[i].x < s.clip_x0 - G || v[i].x > s.clip_x1 + G ||
                v[i].y < s.clip_y0 - G || v[i].y > s.clip_y1 + G) return true;
        return false;
    }
    void triangle(const RVtx in[3], const RState& s) override {
        soft->triangle(in, s);
        if (!ok) return;
        hd_drawn(s);
        if (s.clip_x1 >= s.clip_x0 && s.clip_y1 >= s.clip_y0)
            mark_dirty(s.clip_x0, s.clip_y0, s.clip_x1 - s.clip_x0 + 1, s.clip_y1 - s.clip_y0 + 1);
        // Sub-pixel positions only for 3D polygons: a 2D vertex that happens
        // to equal some projected point must not pick up its depth.
        bool use_pgxp = g_cfg.pgxp && s.world3d;
        bool precise = use_pgxp && s.persp;
        HwVtx v[3];
        for (int i = 0; i < 3; i++) {
            const RVtx& r = in[i];
            // Precise XY per vertex: a vertex shared by two triangles must
            // land in the same place in both, or the seam cracks open.
            bool vp = use_pgxp && r.precise;
            v[i].x = vp ? r.fx : (float)r.x;
            v[i].y = vp ? r.fy : (float)r.y;
            v[i].w = !precise ? 1.0f : r.w < 0 ? std::min(r.w, -1.0f) : std::max(r.w, 1.0f);
            v[i].color = s.gouraud ? rgba(r.r, r.g, r.b) : rgba(in[0].r, in[0].g, in[0].b);
            v[i].u = r.u;
            v[i].v = r.v;
            v[i].win = pack_win(s);
            v[i].box = s.uv_u0 | (s.uv_v0 << 8) | (s.uv_u1 << 16) | ((uint32_t)s.uv_v1 << 24);
        }
        if (precise && needs_clip(v, s)) {
            HwVtx c[10] = {v[0], v[1], v[2]};
            int n = clip_poly(c, 3, s);
            if (FILE* lf = primlog_now()) {
                fprintf(lf, "      clip %d:", n);
                for (int i = 0; i < 3; i++) fprintf(lf, " in(%.1f,%.1f,%.1f)", v[i].x, v[i].y, v[i].w);
                for (int i = 0; i < n; i++) fprintf(lf, " (%.1f,%.1f,%.1f uv %.1f,%.1f)", c[i].x, c[i].y, c[i].w, c[i].u, c[i].v);
                fprintf(lf, " sc %d,%d-%d,%d\n", s.clip_x0, s.clip_y0, s.clip_x1, s.clip_y1);
            }
            if (!n) return;
            HwVtx t[24];
            int m = 0;
            for (int i = 1; i + 1 < n; i++) {   // fan
                t[m++] = c[0]; t[m++] = c[i]; t[m++] = c[i + 1];
            }
            for (int i = 0; i < m; i++) t[i].w /= W_SCALE;
            gte_prims++;
            if (g_dma_packet) cands.clear();
            push_prim(t, m, s);
            return;
        }
        if (precise)
            for (auto& x : v) x.w /= W_SCALE;   // keep w in a sane range for the rasterizer
        if (s.world3d && g_dma_backdrop && sky_hd(s)) return;
        if (s.world3d && s.textured && g_dma_packet && (text_glyph_2d(v, 3, s, s, true) || word_3d(v, s))) return;
        if (s.world3d && pad_picture(v, 3, s, in)) return;
        if (s.world3d) {
            gte_prims++;
            if (g_dma_packet) cands.clear();       // earlier 2D primitives in this list are world sprites
            push_prim(v, 3, s);
        } else {
            push_2d(v, 3, s, s);
        }
    }

    void rect(int x, int y, int w, int h, const RVtx& c, const RState& s0, bool fx, bool fy) override {
        soft->rect(x, y, w, h, c, s0, fx, fy);
        if (!ok) return;
        hd_drawn(s0);
        mark_dirty(std::max(x, s0.clip_x0), std::max(y, s0.clip_y0), w, h);
        float u0 = c.u, v0 = c.v;
        float u1 = fx ? u0 + 1 - w : u0 + w;
        float v1 = fy ? v0 + 1 - h : v0 + h;
        // texel rectangle the sprite spans (polygons get it from the GPU front-end)
        RState s = s0;
        s.uv_u0 = (uint8_t)std::clamp((int)std::min(u0, u1), 0, 255);
        s.uv_u1 = (uint8_t)std::clamp((int)std::max(u0, u1), 0, 255);
        s.uv_v0 = (uint8_t)std::clamp((int)std::min(v0, v1), 0, 255);
        s.uv_v1 = (uint8_t)std::clamp((int)std::max(v0, v1), 0, 255);
        if (fx) u0 += 1;
        if (fy) v0 += 1;
        uint32_t col = rgba(c.r, c.g, c.b);
        HwVtx q[6];
        auto mk = [&](float px, float py, float u, float v) { return HwVtx{px, py, 1.0f, col, u, v, 0, pack_win(s)}; };
        q[0] = mk((float)x, (float)y, u0, v0);
        q[1] = mk((float)(x + w), (float)y, u1, v0);
        q[2] = mk((float)x, (float)(y + h), u0, v1);
        q[3] = q[1];
        q[4] = mk((float)(x + w), (float)(y + h), u1, v1);
        q[5] = q[2];
        push_2d(q, 6, s, s);
    }

    void line(const RVtx& a, const RVtx& b, const RState& s) override {
        soft->line(a, b, s);
        if (!ok) return;
        float ax = a.x + 0.5f, ay = a.y + 0.5f, bx = b.x + 0.5f, by = b.y + 0.5f;
        float dx = bx - ax, dy = by - ay, len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.001f) { dx = 1; dy = 0; len = 1; }
        float nx = -dy / len * 0.5f, ny = dx / len * 0.5f;
        uint32_t ca = rgba(a.r, a.g, a.b), cb2 = s.gouraud ? rgba(b.r, b.g, b.b) : ca;
        HwVtx q[6];
        auto mk = [&](float px, float py, uint32_t col) { return HwVtx{px, py, 1.0f, col, 0, 0, 0, 0}; };
        q[0] = mk(ax + nx, ay + ny, ca); q[1] = mk(bx + nx, by + ny, cb2); q[2] = mk(ax - nx, ay - ny, ca);
        q[3] = q[1]; q[4] = mk(bx - nx, by - ny, cb2); q[5] = q[2];
        RState ls = s;
        ls.textured = false;
        if (s.world3d) {
            if (g_dma_packet) cands.clear();
            push_prim(q, 6, ls);
        } else {
            push_2d(q, 6, ls, s);
        }
    }

    void fill(int x, int y, int w, int h, uint32_t c) override {
        soft->fill(x, y, w, h, c);
        if (!ok) return;
        if (covers_display(x, y, w, h)) wipe();
        hd.on_overwrite(x, y, w, h);
        drop_upload_sides(x, y, w, h);
        mark_dirty(x, y, w, h);
        flush();
        // Clear the scaled rectangle with an untextured quad (no blending).
        RState s;
        s.clip_x0 = x; s.clip_y0 = y; s.clip_x1 = x + w - 1; s.clip_y1 = y + h - 1;
        uint32_t col = rgba((c & 0xFF) & 0xF8, ((c >> 8) & 0xFF) & 0xF8, ((c >> 16) & 0xFF) & 0xF8);
        HwVtx q[6];
        auto mk = [&](float px, float py) { return HwVtx{px, py, 1.0f, col, 0, 0, 0, 0}; };
        q[0] = mk((float)x, (float)y); q[1] = mk((float)(x + w), (float)y); q[2] = mk((float)x, (float)(y + h));
        q[3] = q[1]; q[4] = mk((float)(x + w), (float)(y + h)); q[5] = q[2];
        push_prim(q, 6, s);
        flush();
    }

    void vram_write(int x, int y, int w, int h, const uint16_t* d, bool sm, bool cm) override {
        flush();
        soft->vram_write(x, y, w, h, d, sm, cm);
        if (!ok) return;
        if (covers_display(x, y, w, h)) { wipe(); picture_now = true; }
        mark_dirty(x, y, w, h);
        drop_upload_sides(x, y, w, h);
        hd.on_upload(x, y, w, h, d, soft->vram());
        if (ID3D11ShaderResourceView* img = hd.active() ? hd.upload_image(x, y, w, h) : nullptr) {
            // a full-screen picture with HD artwork: blit that at full resolution
            HwVtx q[6];
            uint32_t tex = (uint32_t)(F_HD | F_RAW) << 22;
            auto mk = [&](float px, float py, float u, float v) { return HwVtx{px, py, 1.0f, 0xFFFFFFFFu, u, v, tex, 0}; };
            float x1 = (float)(x + w), y1 = (float)(y + h);
            q[0] = mk((float)x, (float)y, 0, 0); q[1] = mk(x1, (float)y, 1, 0); q[2] = mk((float)x, y1, 0, 1);
            q[3] = q[1]; q[4] = mk(x1, y1, 1, 1); q[5] = q[2];
            RECT sc{0, 0, 1024 * sx, 512 * sy};
            UploadSides us{x, y, w, h, {}, {}, {}};
            hd.upload_sides(x, y, w, h, us.srv, us.texels);
            edge_black(x, y, w, h, us.edge_black);
            if (us.srv[0] || us.srv[1]) upload_sides.push_back(us);
            push(q, 6, 0, sc, img);
            flush();
            return;
        }
        // Blit the uploaded pixels into the high-res target as well.
        RState s;
        s.clip_x0 = 0; s.clip_y0 = 0; s.clip_x1 = 1023; s.clip_y1 = 511;
        HwVtx q[6];
        auto mk = [&](float px, float py) {
            return HwVtx{px, py, 1.0f, 0xFFFFFFFFu, px, py, (uint32_t)F_BLIT << 22, 0};
        };
        float x1 = (float)std::min(x + w, 1024), y1 = (float)std::min(y + h, 512);
        q[0] = mk((float)x, (float)y); q[1] = mk(x1, (float)y); q[2] = mk((float)x, y1);
        q[3] = q[1]; q[4] = mk(x1, y1); q[5] = q[2];
        RECT sc{0, 0, 1024 * sx, 512 * sy};
        push(q, 6, 0, sc);
        flush();
    }

    void vram_read(int x, int y, int w, int h, uint16_t* out) override { soft->vram_read(x, y, w, h, out); }

    void vram_copy(int sx0, int sy0, int dx, int dy, int w, int h, bool sm, bool cm) override {
        flush();
        soft->vram_copy(sx0, sy0, dx, dy, w, h, sm, cm);
        if (!ok) return;
        if (covers_display(dx, dy, w, h)) wipe();
        hd.on_copy(sx0, sy0, dx, dy, w, h);
        drop_upload_sides(dx, dy, w, h);
        mark_dirty(dx, dy, w, h);
        w = std::min(w, std::min(1024 - sx0, 1024 - dx));
        h = std::min(h, std::min(512 - sy0, 512 - dy));
        if (w <= 0 || h <= 0) return;
        D3D11_BOX box{(UINT)(sx0 * sx), (UINT)(sy0 * sy), 0, (UINT)((sx0 + w) * sx), (UINT)((sy0 + h) * sy), 1};
        ctx->CopySubresourceRegion(tmp_tex, 0, (UINT)(sx0 * sx), (UINT)(sy0 * sy), 0, rt_tex, 0, &box);
        ctx->CopySubresourceRegion(rt_tex, 0, (UINT)(dx * sx), (UINT)(dy * sy), 0, tmp_tex, 0, &box);
    }

    void present(const DisplayInfo& d) override {
        soft->present(d);
        presents++;
        { static int fc; if ((++fc % 300) == 0) { LOG(LOG_GPU, "frame %d: gte prims %d", fc, gte_prims); if (g_log_mask & LOG_GPU) gte_stats_dump(); } }
        // Games below 60 fps present unchanged frames; only frames that drew
        // something count, and 2D needs a sustained run before switching.
        // A frame that only draws a few 2D primitives over the previous image
        // (loading progress bar, pause menu) keeps the 3D presentation and
        // the side strips that belong to that image.
        note_display(d);
        bool is3d = gte_prims > 30;
        if (all_prims > 0) {
            if (is3d) { frame3d = true; flat_frames = 0; wiped = false; }
            else if (wiped && (picture_now || ++flat_frames > 20)) frame3d = false;
            if (is3d || wiped_now || !side_pending.empty() || !frame3d) sides_swap();
        }
        else if (picture_now && !is3d) frame3d = false;
        side_pending.clear();
        wiped_now = picture_now = false;
        if (all_prims > 0) pad_frame_end();
        gte_prims = all_prims = 0;
        last_d = d;
        have_last = true;
        compose(d);
    }

    // Present the last frame again (paused in-game menu): no emulation ran.
    DisplayInfo last_d{};
    bool have_last = false;
    void present_again() {
        if (have_last) compose(last_d, true);
    }

    void compose(const DisplayInfo& d, bool again = false) {
        if (!ok) return;
        // DD2_HDDUMP: front-end and results artwork only, not track textures
        // (g_in_race stays set on the results screens until the next race loads)
        hd.set_dump_window(!g_in_race || gameplay_front_end());
        flush();
        if (d.depth24 && !dirty.empty()) upload_dirty();
        float clear[4] = {0, 0, 0, 1};
        ctx->OMSetRenderTargets(1, &bb_rtv, nullptr);
        ctx->ClearRenderTargetView(bb_rtv, clear);
        if (d.enabled && d.w && d.h) {
            // Fit the display into the window at the configured aspect.
            // 2D-only screens (menus, loading) are shown at 4:3; HD side strips fill the bars.
            bool wide = g_cfg.widescreen && (frame3d || !hud_mode);
            float aspect = wide ? 16.0f / 9.0f : 4.0f / 3.0f;
            float vw = (float)out_w, vh = (float)out_h;
            if (vw / vh > aspect) vw = vh * aspect; else vh = vw / aspect;
            D3D11_VIEWPORT vp{((float)out_w - vw) * 0.5f, ((float)out_h - vh) * 0.5f, vw, vh, 0, 1};
            ctx->RSSetViewports(1, &vp);
            D3D11_RECT full{0, 0, out_w, out_h};
            ctx->RSSetScissorRects(1, &full);
            struct { float src[4]; int disp[4]; float scale[4]; } c;
            float W = 1024.0f * sx, H = 512.0f * sy;
            c.src[0] = d.x * sx / W; c.src[1] = d.y * sy / H;
            c.src[2] = (d.x + d.w) * sx / W; c.src[3] = (d.y + d.h) * sy / H;
            c.disp[0] = (int)d.x; c.disp[1] = (int)d.y; c.disp[2] = (int)d.w; c.disp[3] = (int)d.h;
            c.scale[0] = (float)sx; c.scale[1] = (float)sy; c.scale[2] = d.depth24 ? 1.0f : 0.0f; c.scale[3] = 0;
            D3D11_MAPPED_SUBRESOURCE m;
            ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
            memcpy(m.pData, &c, sizeof c);
            ctx->Unmap(cb, 0);
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(fsvs, nullptr, 0);
            ctx->PSSetShader(fsps, nullptr, 0);
            ctx->PSSetConstantBuffers(0, 1, &cb);
            ID3D11ShaderResourceView* srvs[2] = {vram_srv, rt_srv};
            ctx->PSSetShaderResources(0, 2, srvs);
            ctx->PSSetSamplers(0, 1, &samp);
            ctx->OMSetBlendState(blend[0], nullptr, 0xFFFFFFFF);
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
            ctx->PSSetShaderResources(0, 2, none);
            if (!d.depth24) draw_sides(vp, wide ? (float)pgxp_ws_scale() : 1.0f, d);
            // The HUD of the last display list (30 fps games present each
            // frame twice); dropped once the game stops drawing it.
            if (hud_hd && !d.depth24 && !hud_shown.empty() && presents - hud_at <= 4) {
                HudLayout l{vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, hud_area_w, hud_area_h,
                            wide ? (float)pgxp_ws_scale() : 1.0f, hud_mode, out_w, out_h};
                overlay.draw(ctx, hud_shown, l);
            }
        }
        if (!g_ui.empty()) {
            D3D11_RECT full{0, 0, out_w, out_h};
            ctx->RSSetScissorRects(1, &full);
            overlay.draw_ui(ctx, g_ui, out_w, out_h);
        }
        if (g_capture_next) {
            capture(g_capture_path);
            g_capture_next = false;
            if (g_capture_path.rfind("shot_", 0) == 0) {   // --shots: native-resolution reference too
                soft_dump_bmp(("native_" + g_capture_path.substr(5)).c_str(), false);
            }
        }
        swap->Present(0, 0);
    }

    void capture(const std::string& path) {
        ID3D11Texture2D* bb = nullptr;
        swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        D3D11_TEXTURE2D_DESC td;
        bb->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
        ID3D11Texture2D* st = nullptr;
        dev->CreateTexture2D(&td, nullptr, &st);
        ctx->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            FILE* f = fopen(path.c_str(), "wb");
            if (f) {
                int w = (int)td.Width, h = (int)td.Height, stride = (w * 3 + 3) & ~3;
                uint8_t hdr[54] = {'B', 'M'};
                auto put32 = [&](int o, uint32_t x) { memcpy(hdr + o, &x, 4); };
                put32(2, 54 + stride * h); put32(10, 54); put32(14, 40); put32(18, (uint32_t)w); put32(22, (uint32_t)h);
                hdr[26] = 1; hdr[28] = 24;
                fwrite(hdr, 1, 54, f);
                std::vector<uint8_t> row(stride);
                for (int y = h - 1; y >= 0; y--) {
                    const uint8_t* s = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                    for (int x = 0; x < w; x++) { row[x * 3] = s[x * 4 + 2]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4]; }
                    fwrite(row.data(), 1, stride, f);
                }
                fclose(f);
                rt_log(LOG_GPU, "screenshot saved to %s", path.c_str());
            }
            ctx->Unmap(st, 0);
        }
        st->Release();
        bb->Release();
    }
};

D3D11Renderer* g_d3d;

}  // namespace

bool g_capture_next;
std::string g_capture_path;

Renderer* make_d3d11_renderer(void* hwnd, int w, int h) {
    g_d3d = new D3D11Renderer((HWND)hwnd, w, h);
    if (!g_d3d->ok) {
        rt_log(LOG_GPU, "falling back to software renderer");
        return g_d3d->soft;
    }
    return g_d3d;
}

void d3d11_resize(int w, int h) {
    if (g_d3d) g_d3d->resize(w, h);
}

std::vector<UiItem> g_ui;

void ui_redraw() {
    if (g_d3d && g_d3d->ok) g_d3d->present_again();
}

float ui_text_width(const std::string& s, float cap) {
    return g_d3d && g_d3d->ok ? g_d3d->overlay.text_width(s, cap) : cap * 0.6f * (float)s.size();
}

void ui_output_size(int& w, int& h) {
    w = g_d3d ? g_d3d->out_w : 1280;
    h = g_d3d ? g_d3d->out_h : 720;
}
