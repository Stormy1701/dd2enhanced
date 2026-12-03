// HD race HUD. The race HUD is a fixed set of textured quads linked at the
// front of the display list (packets 0x8007A0CC-0x8007A7FC): label panels,
// an 11x10 digit font, a 32x29 position font, the unit label, the damage
// car and the start lights. Each track packs this artwork into VRAM at its
// own pages, coordinates and palettes, so a sprite is recognised only by its
// size and a hash of its raw texture indices (palette-independent: the
// damage arrows and start lamps are animated through their CLUT). Matched
// sprites are not drawn but redrawn here at output resolution; everything
// else keeps the game's own sprite.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <set>
#include <cctype>
#include <cstring>
#include <string>
#include "hud_hd.h"
#include "rt.h"

namespace {

// ---- recognition -----------------------------------------------------------

inline uint16_t vr(const uint16_t* vram, int x, int y) { return vram[(y & 511) * 1024 + (x & 1023)]; }

// Raw texel index (4/8-bit) or direct colour (15-bit, STP cleared).
inline uint32_t tex_index(const RState& s, const uint16_t* vram, int u, int v) {
    int x = (int)s.tpx, y = (int)s.tpy + (v & 255);
    u &= 255;
    if (s.tex_depth == 0) return (vr(vram, x + (u >> 2), y) >> ((u & 3) * 4)) & 15;
    if (s.tex_depth == 1) return (vr(vram, x + (u >> 1), y) >> ((u & 1) * 8)) & 255;
    return vr(vram, x + u, y) & 0x7FFF;
}

uint32_t index_hash(const RState& s, const uint16_t* vram, int u0, int v0, int u1, int v1) {
    uint32_t h = 2166136261u;
    for (int v = v0; v < v1; v++)
        for (int u = u0; u < u1; u++) {
            uint32_t t = tex_index(s, vram, u, v);
            h = (h ^ (t & 0xFF)) * 16777619u;
            h = (h ^ (t >> 8)) * 16777619u;
        }
    return h;
}

enum {
    T_SPEED, T_POINTS, T_RUNNING, T_LAP, T_MPH, T_RACE, T_OVER, T_PAUSED, T_CONTINUE, T_MUSIC, T_SFX, T_RETIRE, T_QUIT,
    T_RSURE, T_YES, T_NO, T_MOVE, T_SELECT, T_LEFT, T_RIGHT, T_BACK, T_QUICK, T_QUITL, T_SPIN, T_REPAIR, T_EXITPIT,
    T_QSURE, T_DEMO, T_LAPTIME, T_FASTEST, T_COUNT
};
const char* const kTexts[T_COUNT] = {"SPEED", "RACE POINTS", "STILL RUNNING", "LAP", "MPH", "Race", "Over",
                                     "PAUSED!", "Continue", "Music Volume", "SFX Volume", "Retire", "Quit",
                                     "Retire from race?", "Yes", "No", "MOVE", "SELECT", "LEFT", "RIGHT",
                                     "BACK", "QUICK SELECT", "QUIT", "SPIN CAMERA", "REPAIR DAMAGE", "EXIT PIT",
                                     "Quit Game?", "DEMO MODE", "LAP TIME", "FASTEST LAP"};

struct Sig { uint8_t w, h; uint32_t hash; HudKind kind; uint8_t id; };
// Texture size (uv extent) + index hash of every HUD sprite (NTSC-U; the
// same on Pine Hills and Chalk Canyon although their VRAM layout differs).
const Sig kSigs[] = {
    {71, 10, 0x0ee91ddfu, HUD_LABEL, T_SPEED},
    {71, 10, 0x65140fe8u, HUD_LABEL, T_POINTS},
    {71, 10, 0x2c2492a4u, HUD_LABEL, T_RUNNING},
    {71, 10, 0x2d299aa8u, HUD_LABEL, T_LAP},
    // Stock Car: lap time and fastest lap in place of the race points
    {71, 10, 0x2429ee3eu, HUD_LABEL, T_LAPTIME},
    {71, 10, 0x3e55223cu, HUD_LABEL, T_FASTEST},
    {15, 7, 0xadc9b672u, HUD_UNIT, T_MPH},
    {11, 10, 0x742a1d40u, HUD_SMALL, '0'}, {11, 10, 0x6751ffc5u, HUD_SMALL, '1'},
    {11, 10, 0x866175aeu, HUD_SMALL, '2'}, {11, 10, 0xa3efa662u, HUD_SMALL, '3'},
    {11, 10, 0xf7f237eeu, HUD_SMALL, '4'}, {11, 10, 0xdc72abd5u, HUD_SMALL, '5'},
    {11, 10, 0xcb980cd4u, HUD_SMALL, '6'}, {11, 10, 0x7e0fafadu, HUD_SMALL, '7'},
    {11, 10, 0x5248570bu, HUD_SMALL, '8'}, {11, 10, 0xbde8b116u, HUD_SMALL, '9'},
    {11, 10, 0xb7d33755u, HUD_SMALL, '/'}, {11, 10, 0xeaf19b4du, HUD_SMALL, ':'},
    {31, 29, 0x2ca8bcaeu, HUD_BIG, '0'}, {31, 29, 0x03c8addfu, HUD_BIG, '1'},
    {31, 29, 0x1502fa70u, HUD_BIG, '2'}, {31, 29, 0xff14db86u, HUD_BIG, '3'},
    {31, 29, 0x33e07590u, HUD_BIG, '4'}, {31, 29, 0xfd5751f2u, HUD_BIG, '5'},
    {31, 29, 0xc0f036d6u, HUD_BIG, '6'}, {31, 29, 0x8d68b73du, HUD_BIG, '7'},
    {31, 29, 0x1e1bfc85u, HUD_BIG, '8'}, {31, 29, 0xfdfe26e8u, HUD_BIG, '9'},
    // Damage display: car top view and three rows of arrows (front, side,
    // rear). Each arrow has its own palette pair; the light shades are CLUT
    // entries 1/3 (front L/R), 5/7 (side), 9/11 (rear).
    {31, 63, 0x2c895586u, HUD_CAR, 0},
    {31, 7, 0x316999fdu, HUD_ARROWS, 0},
    {31, 7, 0x25ff147fu, HUD_ARROWS, 1},
    {31, 8, 0x43a13855u, HUD_ARROWS, 2},
    // Start lights: housing + four lamps (one texture, coloured and lit
    // through each lamp's CLUT).
    {63, 63, 0x021ac793u, HUD_LIGHTS, 0},
    {31, 31, 0xbf6c31b8u, HUD_LAMP, 0},
    // In-race messages: prebuilt word sprites in the menu font.
    {55, 17, 0x3527547fu, HUD_WORD, T_RACE},
    {47, 17, 0xf0a5fcdeu, HUD_WORD, T_OVER},
    // Pause menu items (whole-line images: PAUSED, SFXVOL, RETIRE, ... in the race textures)
    {79, 14, 0x08cdc9fcu, HUD_WORD, T_PAUSED},
    {71, 13, 0x0485e1eau, HUD_WORD, T_CONTINUE},
    {71, 8, 0x2244f0d9u, HUD_WORD, T_MUSIC},
    {63, 8, 0x37cefd01u, HUD_WORD, T_SFX},
    {55, 13, 0xe395b3feu, HUD_WORD, T_RETIRE},
    {31, 14, 0x64c01a63u, HUD_WORD, T_QUIT},
    {95, 9, 0x5cc2a7e6u, HUD_WORD, T_RSURE},
    {71, 9, 0xc9807331u, HUD_WORD, T_QSURE},   // pause menu Quit -> "Quit Game?"
    {79, 9, 0x09c6285eu, HUD_WORD, T_DEMO},    // attract mode, bottom right
    {31, 14, 0x35562e49u, HUD_WORD, T_YES},
    {31, 14, 0x9db43288u, HUD_WORD, T_NO},
    // in-race button hints (pause / retire panel)
    {15, 5, 0x123eab6fu, HUD_WORD, T_MOVE},
    {31, 5, 0xb4e1eea7u, HUD_WORD, T_SELECT},
    // front-end button hints (the same small font)
    {15, 5, 0x89e444f5u, HUD_WORD, T_LEFT},
    {23, 5, 0x946c7107u, HUD_WORD, T_RIGHT},
    {15, 5, 0xfd0674ffu, HUD_WORD, T_BACK},
    {47, 6, 0x2e9a6a6eu, HUD_WORD, T_QUICK},
    {15, 5, 0xb7e51f56u, HUD_WORD, T_QUITL},
    // pit stop menu
    {43, 5, 0x139d4e57u, HUD_WORD, T_SPIN},
    {47, 5, 0xa0db0b86u, HUD_WORD, T_REPAIR},
    {31, 5, 0xcb0fb586u, HUD_WORD, T_EXITPIT},
};

}  // namespace

const char* hud_word_text(uint8_t id) { return id < T_COUNT ? kTexts[id] : ""; }

bool hud_word_screen(uint8_t id) {
    return (id >= T_RACE && id <= T_NO) || (id >= T_SPIN && id <= T_EXITPIT) || id == T_QSURE || id == T_DEMO;
}

bool hud_word_size(int w, int h) {
    for (const Sig& g : kSigs)
        if (g.kind == HUD_WORD && g.w == w && g.h == h) return true;
    // DD2_HUDLOG=2: let every small sprite through, to log new words
    static const bool all = getenv("DD2_HUDLOG") && getenv("DD2_HUDLOG")[0] == '2';
    return all && w <= 128 && h <= 24;
}

namespace {

bool g_log_init, g_log;
std::set<uint64_t> g_logged;
bool hud_log() {
    if (!g_log_init) { g_log_init = true; g_log = getenv("DD2_HUDLOG") != nullptr; }
    return g_log;
}

}  // namespace

bool hud_classify(const RState& s, const uint16_t* vram, float x0, float y0, float x1, float y1, HudItem& out) {
    if (!s.textured) return false;
    int u0 = s.uv_u0, v0 = s.uv_v0, w = s.uv_u1 - u0, h = s.uv_v1 - v0;
    const Sig* first = nullptr;
    for (const Sig& g : kSigs)
        if (g.w == w && g.h == h) { first = &g; break; }
    if (!first) {
        // DD2_HUDLOG=2: every other 2D sprite of a race frame, to find new ones
        if (hud_log() && getenv("DD2_HUDLOG")[0] == '2' && w > 0 && h > 0 && w <= 128 && h <= 64) {
            uint32_t hh = index_hash(s, vram, u0, v0, u0 + w, v0 + h);
            if (g_logged.insert((uint64_t)hh << 16 | (uint64_t)w << 8 | (uint64_t)h).second) {
                rt_log(0, "hud: %dx%d other sprite hash %08x at (%.0f,%.0f)", w, h, hh, x0 - s.clip_x0, y0 - s.clip_y0);
                if (h <= 16)   // small sprites (possible words): their shape, to read them
                    for (int y = 0; y < h; y++) {
                        char row[130];
                        for (int x = 0; x < w; x++) row[x] = tex_index(s, vram, u0 + x, v0 + y) ? '#' : '.';
                        row[w] = 0;
                        rt_log(0, "hud:   %s", row);
                    }
            }
        }
        return false;
    }
    uint32_t hash = index_hash(s, vram, u0, v0, u0 + w, v0 + h);
    const Sig* hit = nullptr;
    for (const Sig* g = first; g < std::end(kSigs); g++)
        if (g->w == w && g->h == h && g->hash == hash) { hit = g; break; }
    if (hud_log() && g_logged.insert((uint64_t)hash << 16 | (uint64_t)w << 8 | (uint64_t)h).second) {
        rt_log(0, "hud: %dx%d sprite hash %08x at (%.0f,%.0f) %s", w, h, hash, x0 - s.clip_x0, y0 - s.clip_y0,
               hit ? "known" : "unknown");
        if (!hit && h <= 16 && getenv("DD2_HUDLOG")[0] == '2')
            for (int y = 0; y < h; y++) {
                char row[130];
                for (int x = 0; x < w && x < 128; x++) row[x] = tex_index(s, vram, u0 + x, v0 + y) ? '#' : '.';
                row[std::min(w, 128)] = 0;
                rt_log(0, "hud:   %s", row);
            }
    }
    if (hud_log() && w == 71 && !hit) {
        // raw VRAM (with the STP bits that BMP dumps lose) for offline hashing
        static int dumps;
        if (dumps++ < 1)
            if (FILE* f = fopen("vram_raw.bin", "wb")) { fwrite(vram, 2, 1024 * 512, f); fclose(f); }
    }
    if (!hit) return false;
    out = HudItem{};
    out.kind = hit->kind;
    out.id = hit->id;
    out.x0 = x0 - (float)s.clip_x0; out.x1 = x1 - (float)s.clip_x0;
    out.y0 = y0 - (float)s.clip_y0; out.y1 = y1 - (float)s.clip_y0;
    if (out.kind == HUD_WORD) {
        // The item is the word's ink box, so the HD text covers the same area.
        GlyphInk ink;
        if (!glyph_ink(s, vram, u0, v0, u0 + w, v0 + h, ink)) return false;
        float kx = (x1 - x0) / w, ky = (y1 - y0) / h;
        out.x1 = out.x0 + ink.r * kx; out.x0 += ink.l * kx;
        out.y1 = out.y0 + ink.b * ky; out.y0 += ink.t * ky;
        out.rgb = ink.top;
        out.rgb2 = ink.bot;
        out.stp = ink.stp;
        return true;
    }
    const uint16_t* clut = vram + (s.clut_y & 511) * 1024;
    if (out.kind == HUD_ARROWS) {
        out.c0 = clut[(s.clut_x + 1 + 4 * out.id) & 1023];
        out.c1 = clut[(s.clut_x + 3 + 4 * out.id) & 1023];
    } else if (out.kind == HUD_LAMP) {
        // The lamp's colour: mean of its centre through its palette (the
        // game lights a lamp by brightening that palette).
        int r = 0, g = 0, b = 0, n = 0;
        for (int v = v0 + h / 2 - 6; v <= v0 + h / 2 + 6; v++)
            for (int u = u0 + w / 2 - 6; u <= u0 + w / 2 + 6; u++) {
                uint16_t c = clut[(s.clut_x + tex_index(s, vram, u, v)) & 1023];
                int cr = c & 31, cg = (c >> 5) & 31, cb = (c >> 10) & 31;
                int mx = std::max({cr, cg, cb}), mn = std::min({cr, cg, cb});
                if (!(c & 0x7FFF) || mn * 20 > mx * 11) continue;   // skip the white highlight
                r += cr; g += cg; b += cb; n++;
            }
        if (n) out.rgb = (uint32_t)(r * 255 / (31 * n)) | (uint32_t)(g * 255 / (31 * n)) << 8 | (uint32_t)(b * 255 / (31 * n)) << 16;
    }
    return true;
}

// ---- menu text -------------------------------------------------------------

namespace {
// 15-bit colour of a texel (through the CLUT for 4/8-bit textures).
inline uint16_t texel_rgb(const RState& s, const uint16_t* vram, int u, int v) {
    if (s.tex_depth == 2) return vr(vram, (int)s.tpx + (u & 255), (int)s.tpy + (v & 255));
    uint32_t t = tex_index(s, vram, u, v);
    return vram[(s.clut_y & 511) * 1024 + ((s.clut_x + t) & 1023)];
}
inline int lum5(uint16_t c) { return (c & 31) * 2 + ((c >> 5) & 31) * 3 + ((c >> 10) & 31); }
}  // namespace

bool glyph_ink(const RState& s, const uint16_t* vram, int u0, int v0, int u1, int v1, GlyphInk& o) {
    int w = std::min(u1 - u0, 128), h = std::min(v1 - v0, 64);
    if (w <= 0 || h <= 0) return false;
    o = {w, h, -1, -1, 0, 0, false};
    int maxlum = 0, n = 0, opaque_n = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint16_t c = texel_rgb(s, vram, u0 + x, v0 + y);
            if (!c) continue;   // transparent
            n++;
            opaque_n += !(c >> 15);
            o.l = std::min(o.l, x); o.r = std::max(o.r, x + 1);
            o.t = std::min(o.t, y); o.b = std::max(o.b, y + 1);
            maxlum = std::max(maxlum, lum5(c));
        }
    if (!n) return false;
    // Fill colour of each half: texels at least 40% as bright as the
    // brightest (skips dark anti-aliasing at the edges).
    int mid = (o.t + o.b + 1) / 2;
    for (int half = 0; half < 2; half++) {
        int r = 0, g = 0, b = 0, k = 0;
        int ya = half ? mid : o.t, yb = half ? o.b : mid;
        for (int y = ya; y < yb; y++)
            for (int x = o.l; x < o.r; x++) {
                uint16_t c = texel_rgb(s, vram, u0 + x, v0 + y);
                if (!c || lum5(c) * 5 < maxlum * 2) continue;
                r += c & 31; g += (c >> 5) & 31; b += (c >> 10) & 31; k++;
            }
        if (!k) continue;
        uint32_t rgb = (uint32_t)(r * 255 / (31 * k)) | (uint32_t)(g * 255 / (31 * k)) << 8 |
                       (uint32_t)(b * 255 / (31 * k)) << 16;
        (half ? o.bot : o.top) = rgb | 0x01000000u;   // bit 24: set (black is a colour)
    }
    // Semi-transparency: the PS1 blends only the texels with STP set. Text
    // keeps an opaque core and blends its anti-aliasing shades, and in thin
    // letters (r, i, n) those shades outnumber the core; a semi-transparent
    // string (drop shadows) has STP on every texel. So the vector letter
    // blends only when (nearly) none of its texels is opaque; a majority
    // vote made single letters of solid text see-through.
    o.stp = opaque_n * 8 < n;
    if (!o.top) o.top = o.bot;
    if (!o.bot) o.bot = o.top;
    o.top &= 0xFFFFFF; o.bot &= 0xFFFFFF;
    return true;
}

namespace {
// Text system state (main EXE data; gp = 0x80079124).
constexpr uint32_t TXT_BUFS = 0x800799B8;    // two glyph packet buffers (one per display list)
constexpr uint32_t TXT_CHARS = 0x800799C0;   // gp+2204: char of each glyph
constexpr uint32_t TXT_OBJS = 0x800799C4;    // gp+2208: string objects, 96 bytes (+82 s16 glyph count)
constexpr uint32_t TXT_LAST = 0x800798AC;    // gp+1928: index of the last string object
constexpr uint32_t TXT_TOTAL = 0x800798B4;   // gp+1936: glyphs in use
constexpr uint32_t TXT_PKT = 40;             // one POLY_FT4 per glyph
constexpr int TXT_MAX_OBJ = 72;

bool ram_ptr(uint32_t a) { return (a & 0xFFE00000u) == 0x80000000u; }

struct ObjMetrics { uint32_t stamp, first, n; float cap, base; bool lower, ok; std::string str; std::vector<float> l, r; };
ObjMetrics g_obj[TXT_MAX_OBJ];
}  // namespace

bool text_glyph(uint32_t pkt, TextGlyph& out) {
    uint32_t total = mem_r32(TXT_TOTAL), chars = mem_r32(TXT_CHARS), objs = mem_r32(TXT_OBJS);
    if (total == 0 || total > 512 || !ram_ptr(chars) || !ram_ptr(objs)) return false;
    pkt &= 0x1FFFFF;
    uint32_t base = 0, idx = 0;
    bool hit = false;
    for (int b = 0; b < 2 && !hit; b++) {
        uint32_t buf = mem_r32(TXT_BUFS + 4 * b);
        if (!ram_ptr(buf)) continue;
        uint32_t off = pkt - (buf & 0x1FFFFF);
        if (off < total * TXT_PKT && off % TXT_PKT == 0) { base = buf; idx = off / TXT_PKT; hit = true; }
    }
    if (!hit) return false;
    int last = (int)mem_r32(TXT_LAST);
    if (last < 0 || last >= TXT_MAX_OBJ) return false;
    uint32_t first = 0, n = 0;
    int obj = -1;
    for (int k = 0; k <= last; k++) {
        int16_t cnt = (int16_t)mem_r16(objs + 96 * k + 82);
        if (cnt <= 0) continue;
        if (idx < first + (uint32_t)cnt) { obj = k; n = (uint32_t)cnt; break; }
        first += (uint32_t)cnt;
    }
    if (obj < 0) return false;
    // The string's cap line and baseline, from the ink of all its glyphs
    // (once per display list).
    ObjMetrics& m = g_obj[obj];
    uint32_t stamp = g_dma_list_no;
    if (m.stamp != stamp || m.first != first || m.n != n) {
        m.stamp = stamp; m.first = first; m.n = n; m.cap = m.base = 0; m.lower = m.ok = false;
        m.str.assign(n, ' ');
        m.l.assign(n, 1.0f);
        m.r.assign(n, 0.0f);
        std::vector<int> caps, xs, bases;
        bool printable = true, letters = false;
        const uint16_t* vram = g_renderer ? g_renderer->vram() : nullptr;
        for (uint32_t k = first; k < first + n && vram; k++) {
            int c = (int)mem_r8(chars + k);
            if (c < 32 || c > 126) { printable = false; break; }
            letters |= isalnum(c) != 0;
            uint32_t p = base + k * TXT_PKT;
            uint32_t w3 = mem_r32(p + 12), w5 = mem_r32(p + 20), w9 = mem_r32(p + 36);
            RState s;
            s.textured = true;
            uint32_t tp = w5 >> 16, clut = w3 >> 16;
            s.tpx = (tp & 15) * 64; s.tpy = ((tp >> 4) & 1) * 256; s.tex_depth = (tp >> 7) & 3;
            s.clut_x = (clut & 63) * 16; s.clut_y = (clut >> 6) & 511;
            int ua = w3 & 255, va = (w3 >> 8) & 255, ub = w9 & 255, vb = (w9 >> 8) & 255;
            m.str[k - first] = (char)c;
            GlyphInk ink;
            if (c == ' ' || ub <= ua || !glyph_ink(s, vram, ua, std::min(va, vb), ub, std::max(va, vb), ink))
                continue;
            // ink edges on screen (packet coordinates: top-left / top-right x)
            float xa = (float)(int16_t)(mem_r32(p + 8) & 0xFFFF), xb = (float)(int16_t)(mem_r32(p + 16) & 0xFFFF);
            float kx = (xb - xa) / (float)(ub - ua);
            m.l[k - first] = xa + ink.l * kx;
            m.r[k - first] = xa + ink.r * kx;
            if (isupper(c) || isdigit(c)) caps.push_back(ink.t);
            else if (strchr("acemnorsuvwxz", c)) xs.push_back(ink.t);
            if (!strchr("gjpqyQ,;_", c)) bases.push_back(ink.b);
        }
        auto median = [](std::vector<int>& v) { std::sort(v.begin(), v.end()); return (float)v[v.size() / 2]; };
        if (printable && letters && !bases.empty() && (!caps.empty() || !xs.empty())) {
            m.base = median(bases);
            m.lower = caps.empty();
            m.cap = m.lower ? median(xs) : median(caps);
            m.ok = m.base > m.cap;
        }
    }
    if (!m.ok) return false;
    out.c = (int)mem_r8(chars + idx);
    out.cap_v = m.cap;
    out.base_v = m.base;
    out.lower_only = m.lower;
    out.obj = obj;
    out.j = (int)(idx - first);
    out.n = (int)n;
    out.stamp = stamp;
    out.str = m.str.data();
    out.ink_l = m.l.data();
    out.ink_r = m.r.data();
    return true;
}

// ---- overlay -----------------------------------------------------------------

namespace {

const char* kHudShader = R"HLSL(
Texture2D<float> atlas : register(t0);
SamplerState smp : register(s0);
struct VI { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR; };
struct PI { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR; };
PI vs_hud(VI i) { PI o; o.pos = float4(i.pos, 0, 1); o.uv = i.uv; o.col = i.col; return o; }
float4 ps_hud(PI i) : SV_Target {
    if (i.uv.x < 0) return i.col;
    return float4(i.col.rgb, i.col.a * atlas.Sample(smp, i.uv));
}
)HLSL";

struct OV { float x, y, u, v; uint32_t col; };

uint32_t rgba(int r, int g, int b, int a = 255) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

constexpr int AW = 2048, AH = 2048, EM = 150, CH = 192, FIRST = 32, LAST = 126;

struct Glyph { int x, y, w, pad, adv, ink_l = 0, ink_r = 0; bool ink = false; };

}  // namespace

struct HudOverlay::Impl {
    ID3D11Device* dev = nullptr;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11SamplerState* samp = nullptr;
    std::vector<uint8_t> pixels;
    bool uploaded = false;
    Glyph g[LAST + 1]{};
    float ink_top = 0, ink_bot = 1;   // digit ink rows inside a cell
    FontMetrics fm{0, 0, 1};
    std::vector<OV> v;
    float ow = 1, oh = 1;
    static constexpr int VCAP = 1 << 15;

    bool build_atlas() {
        HDC dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = AW;
        bi.bmiHeader.biHeight = -AH;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        HFONT font = nullptr;
        for (const char* face : {"Bahnschrift", "Segoe UI", "Arial"}) {
            font = CreateFontA(-EM, 0, 0, 0, FW_BOLD, TRUE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                               CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
            HGDIOBJ o = SelectObject(dc, font);
            char got[64] = {};
            GetTextFaceA(dc, sizeof got, got);
            if (_stricmp(got, face) == 0) { rt_log(LOG_GPU, "HD HUD font: %s", face); break; }
            SelectObject(dc, o);
            DeleteObject(font);
            font = nullptr;
        }
        if (!font) { SelectObject(dc, old_bmp); DeleteObject(bmp); DeleteDC(dc); return false; }
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkMode(dc, TRANSPARENT);
        TEXTMETRICA tm;
        GetTextMetricsA(dc, &tm);
        int top = (CH - tm.tmHeight) / 2;
        int x = 0, y = 0, pad = EM * 35 / 100;
        for (int c = FIRST; c <= LAST; c++) {
            char ch = (char)c;
            SIZE sz;
            GetTextExtentPoint32A(dc, &ch, 1, &sz);
            int w = sz.cx + 2 * pad;
            if (x + w > AW) { x = 0; y += CH; }
            if (y + CH > AH) { rt_log(LOG_GPU, "HD HUD: font atlas full at '%c'", c); break; }
            g[c] = {x, y, w, pad, (int)sz.cx};
            TextOutA(dc, x + pad, y + top, &ch, 1);
            x += w;
        }
        GdiFlush();
        pixels.resize((size_t)AW * AH);
        const uint8_t* src = (const uint8_t*)bits;
        for (size_t i = 0; i < pixels.size(); i++) pixels[i] = src[i * 4 + 1];
        // Ink extent of the digits, for vertical centring.
        int lo = CH, hi = 0;
        for (int c = '0'; c <= '9'; c++)
            for (int r = 0; r < CH; r++)
                for (int k = 0; k < g[c].w; k++)
                    if (pixels[(size_t)(g[c].y + r) * AW + g[c].x + k] > 96) { lo = std::min(lo, r); hi = std::max(hi, r); }
        ink_top = (float)lo;
        ink_bot = (float)(hi + 1);
        // Ink box of every character, and the cap line / x-height / baseline.
        auto ink_at = [&](const Glyph& q, int r, int k) { return pixels[(size_t)(q.y + r) * AW + q.x + k] > 96; };
        for (int c = FIRST; c <= LAST; c++) {
            Glyph& q = g[c];
            int l = q.w, r = -1;
            for (int row = 0; row < CH; row++)
                for (int k = 0; k < q.w; k++)
                    if (ink_at(q, row, k)) { l = std::min(l, k); r = std::max(r, k + 1); }
            q.ink = r > l;
            q.ink_l = q.ink ? l : q.pad;
            q.ink_r = q.ink ? r : q.pad + q.adv;
        }
        auto rows = [&](int c, int& t, int& b) {
            t = CH; b = 0;
            for (int r = 0; r < CH; r++)
                for (int k = 0; k < g[c].w; k++)
                    if (ink_at(g[c], r, k)) { t = std::min(t, r); b = std::max(b, r + 1); }
        };
        int t, b, xt, xb;
        rows('H', t, b);
        rows('x', xt, xb);
        fm = {(float)t, (float)xt, (float)b};
        SelectObject(dc, old_bmp);
        DeleteObject(font);
        DeleteObject(bmp);
        DeleteDC(dc);
        return hi > lo;
    }

    bool init(ID3D11Device* d) {
        dev = d;
        if (!build_atlas()) { rt_log(LOG_GPU, "HD HUD: font atlas failed"); return false; }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = AW; td.Height = AH; td.MipLevels = 0; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) return false;
        dev->CreateShaderResourceView(tex, nullptr, &srv);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = VCAP * sizeof(OV);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &vb))) return false;
        ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
        if (FAILED(D3DCompile(kHudShader, strlen(kHudShader), "hud", nullptr, nullptr, "vs_hud", "vs_5_0", 0, 0, &vsb, &err)) ||
            FAILED(D3DCompile(kHudShader, strlen(kHudShader), "hud", nullptr, nullptr, "ps_hud", "ps_5_0", 0, 0, &psb, &err))) {
            rt_log(LOG_GPU, "HD HUD shader: %s", err ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        D3D11_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout);
        vsb->Release(); psb->Release();
        D3D11_BLEND_DESC b{};
        auto& r = b.RenderTarget[0];
        r.BlendEnable = TRUE;
        r.SrcBlend = D3D11_BLEND_SRC_ALPHA; r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; r.BlendOp = D3D11_BLEND_OP_ADD;
        r.SrcBlendAlpha = D3D11_BLEND_ONE; r.DestBlendAlpha = D3D11_BLEND_ZERO; r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        r.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&b, &blend);
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = FALSE;
        dev->CreateRasterizerState(&rd, &rs);
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        sd.MipLODBias = -0.25f;
        dev->CreateSamplerState(&sd, &samp);
        return vs && ps && layout && blend && rs && samp;
    }

    // ---- geometry ----
    void vert(float x, float y, float u, float vv, uint32_t c) { v.push_back({x / ow * 2 - 1, 1 - y / oh * 2, u, vv, c}); }
    // corners clockwise from top-left; colours top / bottom
    void quad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, uint32_t ct, uint32_t cb,
              float u0 = -1, float v0 = 0, float u1 = -1, float v1 = 0) {
        vert(x0, y0, u0, v0, ct); vert(x1, y1, u1, v0, ct); vert(x2, y2, u1, v1, cb);
        vert(x0, y0, u0, v0, ct); vert(x2, y2, u1, v1, cb); vert(x3, y3, u0, v1, cb);
    }
    void box(float x0, float y0, float x1, float y1, uint32_t ct, uint32_t cb) { quad(x0, y0, x1, y0, x1, y1, x0, y1, ct, cb); }

    // One glyph; pen = left of its advance, cy = vertical centre of the digit
    // ink, k = output pixels per atlas pixel.
    float glyph(int c, float pen, float cy, float k, uint32_t ct, uint32_t cb) {
        if (c < FIRST || c > LAST) return 0;
        const Glyph& q = g[c];
        if (c != ' ') {
            float x0 = pen - q.pad * k, y0 = cy - (ink_top + ink_bot) * 0.5f * k;
            float x1 = x0 + q.w * k, y1 = y0 + CH * k;
            float u0 = (float)q.x / AW, v0 = (float)q.y / AH, u1 = (float)(q.x + q.w) / AW, v1 = (float)(q.y + CH) / AH;
            // split at the ink top/bottom so the gradient spans the glyph itself
            float ya = y0 + ink_top * k, yb = y0 + ink_bot * k;
            float va = v0 + ink_top / AH, vb = v0 + ink_bot / AH;
            quad(x0, y0, x1, y0, x1, ya, x0, ya, ct, ct, u0, v0, u1, va);
            quad(x0, ya, x1, ya, x1, yb, x0, yb, ct, cb, u0, va, u1, vb);
            quad(x0, yb, x1, yb, x1, y1, x0, y1, cb, cb, u0, vb, u1, v1);
        }
        return q.adv * k;
    }
    float width(const char* s, float k) {
        float w = 0;
        for (; *s; s++) if (*s >= FIRST && *s <= LAST) w += g[(int)*s].adv * k;
        return w;
    }
    void text(const char* s, float pen, float cy, float k, uint32_t ct, uint32_t cb) {
        for (; *s; s++) pen += glyph(*s, pen, cy, k, ct, cb);
    }
    // text with a soft drop shadow and an optional outline
    void styled(const char* s, float pen, float cy, float cap, uint32_t ct, uint32_t cb, float outline, float shadow) {
        float k = cap / (ink_bot - ink_top);
        if (shadow > 0) text(s, pen + shadow, cy + shadow, k, rgba(0, 0, 0, 150), rgba(0, 0, 0, 150));
        if (outline > 0)
            for (int i = 0; i < 8; i++) {
                float a = i * 3.14159265f / 4;
                text(s, pen + std::cos(a) * outline, cy + std::sin(a) * outline, k, rgba(8, 10, 16, 235), rgba(8, 10, 16, 235));
            }
        text(s, pen, cy, k, ct, cb);
    }

    static uint32_t lerpc(uint32_t a, uint32_t b, float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        uint32_t r = 0;
        for (int sh = 0; sh < 32; sh += 8)
            r |= (uint32_t)std::lround(((a >> sh) & 255) * (1 - t) + ((b >> sh) & 255) * t) << sh;
        return r;
    }
    void tri(float ax, float ay, float bx, float by, float cx, float cy, uint32_t ca, uint32_t cb, uint32_t cc) {
        vert(ax, ay, -1, 0, ca); vert(bx, by, -1, 0, cb); vert(cx, cy, -1, 0, cc);
    }
    // Rounded rectangle, vertical gradient.
    void rrect(float x0, float y0, float x1, float y1, float r, uint32_t ct, uint32_t cb) {
        r = std::min({r, (x1 - x0) * 0.5f, (y1 - y0) * 0.5f});
        float px[28], py[28];
        int n = 0;
        const float cxs[4] = {x1 - r, x0 + r, x0 + r, x1 - r}, cys[4] = {y0 + r, y0 + r, y1 - r, y1 - r};
        for (int c = 0; c < 4; c++)
            for (int k = 0; k <= 6; k++) {
                float a = (c * 90 + k * 15) * 3.14159265f / 180;
                px[n] = cxs[c] + std::cos(a) * r;
                py[n] = cys[c] - std::sin(a) * r;
                n++;
            }
        float mx = (x0 + x1) * 0.5f, my = (y0 + y1) * 0.5f, h = y1 - y0;
        auto col = [&](float y) { return lerpc(ct, cb, (y - y0) / h); };
        for (int i = 0; i < n; i++) {
            int j = (i + 1) % n;
            tri(mx, my, px[i], py[i], px[j], py[j], col(my), col(py[i]), col(py[j]));
        }
    }
    void trap(float y0, float y1, float cx, float wt, float wb, uint32_t ct, uint32_t cb) {
        quad(cx - wt / 2, y0, cx + wt / 2, y0, cx + wb / 2, y1, cx - wb / 2, y1, ct, cb);
    }
    // Filled circle, radial gradient from the centre colour to the rim colour.
    void disc(float cx, float cy, float r, uint32_t cc, uint32_t ce) {
        const int N = 40;
        for (int i = 0; i < N; i++) {
            float a0 = i * 6.2831853f / N, a1 = (i + 1) * 6.2831853f / N;
            tri(cx, cy, cx + std::cos(a0) * r, cy + std::sin(a0) * r, cx + std::cos(a1) * r, cy + std::sin(a1) * r, cc, ce, ce);
        }
    }
    static uint32_t scale_rgb(uint32_t c, float k, int a = 255) {
        auto ch = [&](int s) { return std::clamp((int)std::lround(((c >> s) & 255) * k), 0, 255); };
        return rgba(ch(0), ch(8), ch(16), a);
    }

    // Damage display: a top view of the car, grey like the original sprite;
    // the arrows are drawn inside its outline afterwards.
    struct Body { float x0, y0, x1, y1, r; bool ok; } body{};
    void car(float X0, float Y0, float X1, float Y1) {
        float w = X1 - X0, h = Y1 - Y0;
        float bx0 = X0 + w * 0.1f, bx1 = X1 - w * 0.1f, by0 = Y0 + h * 0.02f, by1 = Y1 - h * 0.02f;
        float bw = bx1 - bx0, bh = by1 - by0, cx = (bx0 + bx1) * 0.5f, r = bw * 0.3f, o = std::max(1.5f, w * 0.04f);
        body = {bx0, by0, bx1, by1, r, true};
        auto Y = [&](float t) { return by0 + bh * t; };
        rrect(bx0 + o * 1.5f, by0 + o * 1.5f, bx1 + o * 1.5f, by1 + o * 1.5f, r, rgba(0, 0, 0, 110), rgba(0, 0, 0, 110));
        rrect(bx0 - o, by0 - o, bx1 + o, by1 + o, r + o, rgba(10, 11, 14, 240), rgba(10, 11, 14, 240));
        rrect(bx0, by0, bx1, by1, r, rgba(150, 153, 160), rgba(84, 88, 98));
        trap(Y(0.20f), Y(0.35f), cx, bw * 0.80f, bw * 0.68f, rgba(52, 58, 70), rgba(16, 18, 24));   // windscreen
        rrect(cx - bw * 0.34f, Y(0.35f), cx + bw * 0.34f, Y(0.65f), bw * 0.06f, rgba(170, 173, 180), rgba(118, 122, 130));
        trap(Y(0.65f), Y(0.77f), cx, bw * 0.68f, bw * 0.80f, rgba(16, 18, 24), rgba(52, 58, 70));   // rear window
        float lw = bw * 0.2f, lh = bh * 0.022f;
        uint32_t head = rgba(230, 226, 200), tail = rgba(190, 36, 28);
        box(bx0 + bw * 0.12f, Y(0.008f), bx0 + bw * 0.12f + lw, Y(0.008f) + lh, head, head);
        box(bx1 - bw * 0.12f - lw, Y(0.008f), bx1 - bw * 0.12f, Y(0.008f) + lh, head, head);
        box(bx0 + bw * 0.12f, Y(0.992f) - lh, bx0 + bw * 0.12f + lw, Y(0.992f), tail, tail);
        box(bx1 - bw * 0.12f - lw, Y(0.992f) - lh, bx1 - bw * 0.12f, Y(0.992f), tail, tail);
    }
    // One row of damage arrows (0 front corners, 1 sides, 2 rear corners)
    // inside the car's outline, in the colours the game gives them (green ->
    // yellow -> red as damage grows).
    void arrows(int row, float X0, float Y0, float X1, float Y1, uint16_t cl, uint16_t cr) {
        Body b = body;
        if (!b.ok) {   // no car sprite this frame: estimate its body from the row
            float w = X1 - X0;
            b = {X0 + w * 0.1f, Y0 - (row == 0 ? 0 : row == 1 ? w : w * 1.8f), X1 - w * 0.1f, Y1, w * 0.24f, true};
        }
        float bw = b.x1 - b.x0, s = bw * 0.22f, i = b.r * 0.42f, o = std::max(1.0f, bw * 0.03f);
        for (int side = 0; side < 2; side++) {
            uint16_t c = side ? cr : cl;
            if ((c & 0x7FFF) == 0) continue;   // blinking / not shown
            int r5 = c & 31, g5 = (c >> 5) & 31, b5 = (c >> 10) & 31;
            uint32_t hi = rgba(std::min(255, r5 * 8 + 40), std::min(255, g5 * 8 + 40), std::min(255, b5 * 8 + 40));
            uint32_t lo = rgba(r5 * 6, g5 * 6, b5 * 6);
            float d = side ? -1.0f : 1.0f;                       // inward
            float xe = side ? b.x1 : b.x0;
            float p[6];
            if (row == 1) {
                float ym = (Y0 + Y1) * 0.5f, xi = xe + d * bw * 0.07f;
                float q[6] = {xi, ym - s * 0.6f, xi, ym + s * 0.6f, xi + d * s * 0.7f, ym};
                std::copy(q, q + 6, p);
            } else {
                float ye = row == 0 ? b.y0 + i : b.y1 - i, dy = row == 0 ? 1.0f : -1.0f, xc = xe + d * i;
                float q[6] = {xc, ye, xc + d * s, ye, xc, ye + dy * s};
                std::copy(q, q + 6, p);
            }
            float mx = (p[0] + p[2] + p[4]) / 3, my = (p[1] + p[3] + p[5]) / 3;
            float k = 1 + o * 2.4f / s;
            auto gx = [&](int j) { return mx + (p[j] - mx) * k; };
            auto gy = [&](int j) { return my + (p[j] - my) * k; };
            uint32_t ol = rgba(10, 12, 18, 235);
            tri(gx(0), gy(1), gx(2), gy(3), gx(4), gy(5), ol, ol, ol);
            tri(p[0], p[1], p[2], p[3], p[4], p[5], hi, hi, lo);
        }
    }

    // Start lights: the housing, then each lamp in the colour its palette
    // gives it (dim when off, bright with a glow when lit).
    void lights(float X0, float Y0, float X1, float Y1) {
        float sz = X1 - X0, r = sz * 0.1f, o = std::max(1.5f, sz * 0.025f);
        rrect(X0 + o * 2, Y0 + o * 2, X1 + o * 2, Y1 + o * 2, r, rgba(0, 0, 0, 120), rgba(0, 0, 0, 120));
        rrect(X0, Y0, X1, Y1, r, rgba(12, 13, 16, 245), rgba(12, 13, 16, 245));
        rrect(X0 + o, Y0 + o, X1 - o, Y1 - o, r - o, rgba(74, 77, 84), rgba(30, 31, 36));
        float cx = (X0 + X1) * 0.5f, cy = (Y0 + Y1) * 0.5f, t = std::max(1.0f, sz * 0.02f);
        box(cx - t, Y0 + o, cx + t, Y1 - o, rgba(14, 15, 18), rgba(14, 15, 18));
        box(X0 + o, cy - t, X1 - o, cy + t, rgba(14, 15, 18), rgba(14, 15, 18));
    }
    static float lamp_glow(uint32_t rgb) {
        int m = std::max({(int)(rgb & 255), (int)((rgb >> 8) & 255), (int)((rgb >> 16) & 255)});
        return std::clamp((m - 110) / 90.0f, 0.0f, 1.0f);
    }
    void lamp_glow_pass(float cx, float cy, float r, uint32_t rgb) {
        float g = lamp_glow(rgb);
        if (g > 0) disc(cx, cy, r * 1.9f, scale_rgb(rgb, 1.2f, (int)(g * 120)), scale_rgb(rgb, 1.0f, 0));
    }
    void lamp(float cx, float cy, float r, uint32_t rgb) {
        int c3[3] = {(int)(rgb & 255), (int)((rgb >> 8) & 255), (int)((rgb >> 16) & 255)};
        int mn = std::min({c3[0], c3[1], c3[2]});
        for (int& c : c3) c = std::clamp(c + (c - mn) / 2 - mn / 2, 0, 255);   // more saturated
        rgb = rgba(c3[0], c3[1], c3[2]) & 0xFFFFFF;
        float g = lamp_glow(rgb);
        disc(cx, cy, r * 1.16f, rgba(8, 8, 10, 250), rgba(8, 8, 10, 250));
        disc(cx, cy, r * 1.06f, rgba(96, 98, 104), rgba(36, 37, 42));
        disc(cx, cy, r, scale_rgb(rgb, 1.15f + g * 0.4f), scale_rgb(rgb, 0.45f));
        disc(cx - r * 0.32f, cy - r * 0.36f, r * 0.3f, rgba(255, 255, 255, 70 + (int)(g * 80)), rgba(255, 255, 255, 0));
    }

    // ---- HUD elements ----
    void label(const char* t, float X0, float Y0, float X1, float Y1, bool left) {
        float h = Y1 - Y0, skew = h * 0.45f, a = std::max(2.0f, h * 0.13f);
        uint32_t top = rgba(40, 46, 62, 225), bot = rgba(10, 12, 20, 225), acc = rgba(255, 122, 24);
        // inner end slanted like the italic text
        auto xl = [&](float y) { return left ? X0 : X0 + skew * (Y1 - y) / h; };
        auto xr = [&](float y) { return left ? X1 - skew * (y - Y0) / h : X1; };
        quad(xl(Y0), Y0, xr(Y0), Y0, xr(Y1), Y1, xl(Y1), Y1, top, bot);
        float ya = Y1 - a;
        quad(xl(ya), ya, xr(ya), ya, xr(Y1), Y1, xl(Y1), Y1, acc, acc);
        float cap = std::max(5.0f, (h - a) * 0.52f), cy = (Y0 + ya) * 0.5f, pad = h * 0.4f;
        float k = cap / (ink_bot - ink_top), w = width(t, k);
        float pen = left ? xr(cy) - pad - w : xl(cy) + pad;
        styled(t, pen, cy, cap, rgba(238, 241, 248), rgba(196, 204, 220), 0, std::max(1.0f, h * 0.06f));
    }
    // A run of digit cells, set with the font's own spacing. align: -1 left,
    // 0 centred, 1 right inside the cells' span.
    float digits(const char* s, float X0, float Y0, float X1, float Y1, bool big, int align) {
        float h = Y1 - Y0, cap = big ? h * 0.92f : h * 0.98f;
        float k = cap / (ink_bot - ink_top), w = width(s, k), cy = (Y0 + Y1) * 0.5f;
        float pen = align < 0 ? X0 : align > 0 ? X1 - w : (X0 + X1 - w) * 0.5f;
        if (big)
            styled(s, pen, cy, cap, rgba(255, 255, 255), rgba(255, 150, 40), h * 0.035f, h * 0.07f);
        else
            styled(s, pen, cy, cap, rgba(255, 255, 255), rgba(188, 200, 222), h * 0.05f, h * 0.08f);
        return pen + w;
    }
    void unit(const char* t, float X0, float Y0, float, float Y1) {
        float h = Y1 - Y0;
        styled(t, X0, (Y0 + Y1) * 0.5f, h * 0.9f, rgba(255, 160, 60), rgba(255, 112, 20), h * 0.06f, h * 0.1f);
    }

    void upload(ID3D11DeviceContext* ctx) {
        if (uploaded) return;
        ctx->UpdateSubresource(tex, 0, nullptr, pixels.data(), AW, 0);
        ctx->GenerateMips(srv);
        uploaded = true;
        pixels.clear();
        pixels.shrink_to_fit();
    }

    void draw(ID3D11DeviceContext* ctx, const std::vector<HudItem>& items, const HudLayout& l) {
        upload(ctx);
        ow = (float)l.out_w; oh = (float)l.out_h;
        float sx = l.vw / l.area_w, sy = l.vh / l.area_h;
        bool squeeze = l.mode != 0 && l.ws < 1.0f;
        float hs = squeeze ? sx * l.ws : sx;
        // Anchor of each item (native x): matches the sprite path's squeeze.
        size_t n = items.size();
        std::vector<float> anchor(n, l.area_w * 0.5f);
        if (squeeze && l.mode == 2) {
            std::vector<int> parent(n);
            for (size_t i = 0; i < n; i++) parent[i] = (int)i;
            std::function<int(int)> find = [&](int i) { return parent[i] == i ? i : parent[i] = find(parent[i]); };
            const float GAP = 8.0f;
            for (size_t i = 0; i < n; i++)
                for (size_t j = i + 1; j < n; j++) {
                    const HudItem &p = items[i], &q = items[j];
                    if (p.x0 <= q.x1 + GAP && q.x0 <= p.x1 + GAP && p.y0 <= q.y1 + 2 && q.y0 <= p.y1 + 2)
                        parent[find((int)i)] = find((int)j);
                }
            std::vector<float> gx0(n, 1e9f), gx1(n, -1e9f);
            for (size_t i = 0; i < n; i++) {
                int r = find((int)i);
                gx0[r] = std::min(gx0[r], items[i].x0);
                gx1[r] = std::max(gx1[r], items[i].x1);
            }
            for (size_t i = 0; i < n; i++) {
                int r = find((int)i);
                float rel = (gx0[r] + gx1[r]) * 0.5f / l.area_w;
                if (gx1[r] - gx0[r] < l.area_w * 0.5f) anchor[i] = rel < 1.0f / 3 ? 0 : rel > 2.0f / 3 ? l.area_w : anchor[i];
            }
        }
        v.clear();
        body.ok = false;
        // Square artwork (damage car, start lights) keeps its proportions
        // whatever the horizontal squeeze.
        auto square = [&](size_t i, float& X0, float& Y0, float& X1, float& Y1) {
            const HudItem& it = items[i];
            float a = anchor[i];
            auto X = [&](float x) { return l.vx + a * sx + (x - a) * hs; };
            float cx = (X(it.x0) + X(it.x1)) * 0.5f, hw = (it.x1 - it.x0) * sy * 0.5f;
            X0 = cx - hw; X1 = cx + hw; Y0 = l.vy + it.y0 * sy; Y1 = l.vy + it.y1 * sy;
        };
        // panels first, then text on top
        for (int pass = 0; pass < 2; pass++)
            for (size_t i = 0; i < n; i++) {
                const HudItem& it = items[i];
                bool back = it.kind == HUD_LABEL || it.kind == HUD_CAR || it.kind == HUD_LIGHTS;
                if (back != (pass == 0)) continue;
                if (it.kind == HUD_CAR || it.kind == HUD_LIGHTS || it.kind == HUD_ARROWS) {
                    float X0, Y0, X1, Y1;
                    square(i, X0, Y0, X1, Y1);
                    if (it.kind == HUD_CAR) car(X0, Y0, X1, Y1);
                    else if (it.kind == HUD_LIGHTS) lights(X0, Y0, X1, Y1);
                    else arrows(it.id, X0, Y0, X1, Y1, it.c0, it.c1);
                    continue;
                }
                if (it.kind == HUD_SMALL || it.kind == HUD_BIG || it.kind == HUD_LAMP) continue;
                if (it.kind == HUD_WORD) continue;   // drawn in the VRAM target (render_d3d11.cpp)
                float a = anchor[i];
                auto X = [&](float x) { return l.vx + a * sx + (x - a) * hs; };
                float X0 = X(it.x0), X1 = X(it.x1), Y0 = l.vy + it.y0 * sy, Y1 = l.vy + it.y1 * sy;
                X0 = std::max(X0, l.vx); X1 = std::min(X1, l.vx + l.vw);
                switch (it.kind) {
                case HUD_LABEL: label(kTexts[it.id], X0, Y0, X1, Y1, (it.x0 + it.x1) < l.area_w); break;
                default: break;
                }
            }
        // Start lamps: every glow under every lamp. Each lamp sits in the
        // middle of its quarter of the housing (the game's lamp sprites lie a
        // pixel or two right of and below those centres).
        float hx0 = 0, hy0 = 0, hx1 = 0, hy1 = 0;
        bool housing = false;
        for (size_t i = 0; i < n && !housing; i++)
            if (items[i].kind == HUD_LIGHTS) { square(i, hx0, hy0, hx1, hy1); housing = true; }
        for (int step = 0; step < 2; step++)
            for (size_t i = 0; i < n; i++) {
                if (items[i].kind != HUD_LAMP) continue;
                float X0, Y0, X1, Y1;
                square(i, X0, Y0, X1, Y1);
                float cx = (X0 + X1) * 0.5f, cy = (Y0 + Y1) * 0.5f, r = (X1 - X0) * 0.4f;
                if (housing && cx > hx0 && cx < hx1 && cy > hy0 && cy < hy1) {
                    float o = std::max(1.5f, (hx1 - hx0) * 0.025f), mx = (hx0 + hx1) * 0.5f, my = (hy0 + hy1) * 0.5f;
                    cx = cx < mx ? (hx0 + o + mx) * 0.5f : (mx + hx1 - o) * 0.5f;
                    cy = cy < my ? (hy0 + o + my) * 0.5f : (my + hy1 - o) * 0.5f;
                }
                if (step == 0) lamp_glow_pass(cx, cy, r, items[i].rgb);
                else lamp(cx, cy, r, items[i].rgb);
            }
        // Digits: cells side by side on one row form one number.
        struct Run { float x0, x1, y0, y1, end; };
        std::vector<Run> runs;
        std::vector<size_t> dig;
        for (size_t i = 0; i < n; i++)
            if (items[i].kind == HUD_SMALL || items[i].kind == HUD_BIG) dig.push_back(i);
        std::sort(dig.begin(), dig.end(), [&](size_t a, size_t b) {
            const HudItem &p = items[a], &q = items[b];
            return p.kind != q.kind ? p.kind < q.kind : p.y0 != q.y0 ? p.y0 < q.y0 : p.x0 < q.x0;
        });
        // A time (lap time, fastest lap, the Total Destruction clock) is set
        // as three digit pairs, minutes / seconds / hundredths, each pair a
        // few pixels further apart than the digits inside it.
        auto time_row = [&](const HudItem& d) {
            for (const HudItem& it : items)
                if (it.kind == HUD_LABEL && (it.id == T_LAPTIME || it.id == T_FASTEST) && it.y0 < d.y1 && d.y0 < it.y1)
                    return true;
            return false;
        };
        auto paired = [&](const std::vector<float>& x) {
            if (x.size() != 6) return false;
            float in = std::max({x[1] - x[0], x[3] - x[2], x[5] - x[4]});
            return x[2] - x[1] >= in + 2 && x[4] - x[3] >= in + 2;
        };
        for (size_t i = 0; i < dig.size();) {
            const HudItem& f = items[dig[i]];
            std::string str(1, (char)f.id);
            float x0 = f.x0, x1 = f.x1, y0 = f.y0, y1 = f.y1;
            std::vector<float> cx{f.x0};
            size_t j = i + 1;
            for (; j < dig.size(); j++) {
                const HudItem& q = items[dig[j]];
                if (q.kind != f.kind || q.y0 != f.y0 || q.x0 > x1 + 2) break;
                str += (char)q.id;
                cx.push_back(q.x0);
                x1 = std::max(x1, q.x1);
                y1 = std::max(y1, q.y1);
            }
            if (f.kind == HUD_SMALL && str.size() == 6 && std::all_of(str.begin(), str.end(), ::isdigit) &&
                (paired(cx) || time_row(f)))
                str = str.substr(0, 2) + ":" + str.substr(2, 2) + "." + str.substr(4, 2);
            float a = anchor[dig[i]];
            auto X = [&](float x) { return l.vx + a * sx + (x - a) * hs; };
            float rel = (x0 + x1) * 0.5f / l.area_w;
            int align = f.kind == HUD_BIG ? 0 : rel < 1.0f / 3 ? -1 : rel > 2.0f / 3 ? 1 : 0;
            float end = digits(str.c_str(), X(x0), l.vy + y0 * sy, X(x1), l.vy + y1 * sy, f.kind == HUD_BIG, align);
            runs.push_back({x0, x1, y0, y1, end});
            i = j;
        }
        // The unit follows the number it belongs to (the speed).
        for (size_t i = 0; i < n; i++) {
            const HudItem& it = items[i];
            if (it.kind != HUD_UNIT) continue;
            float a = anchor[i];
            auto X = [&](float x) { return l.vx + a * sx + (x - a) * hs; };
            float X0 = X(it.x0), Y0 = l.vy + it.y0 * sy, Y1 = l.vy + it.y1 * sy;
            for (const Run& r : runs)
                if (r.x1 <= it.x0 + 1 && it.x0 - r.x1 < 12 && r.y0 <= it.y1 && it.y0 <= r.y1)
                    X0 = r.end + (Y1 - Y0) * 0.45f;
            unit(it.id == T_MPH && g_cfg.speed_kph ? "KPH" : kTexts[it.id], X0, Y0, 0, Y1);
        }
        submit(ctx);
    }

    // Generic UI (in-game settings menu): output-pixel coordinates.
    void draw_ui(ID3D11DeviceContext* ctx, const std::vector<UiItem>& items, int out_w, int out_h) {
        upload(ctx);
        ow = (float)out_w; oh = (float)out_h;
        v.clear();
        for (const UiItem& it : items) {
            switch (it.kind) {
            case UiItem::RECT: box(it.x0, it.y0, it.x1, it.y1, it.c0, it.c1); break;
            case UiItem::RRECT: rrect(it.x0, it.y0, it.x1, it.y1, it.r, it.c0, it.c1); break;
            case UiItem::DISC: disc(it.x0, it.y0, it.r, it.c0, it.c1); break;
            case UiItem::LINE: {
                float dx = it.x1 - it.x0, dy = it.y1 - it.y0, l = std::sqrt(dx * dx + dy * dy);
                if (l <= 0) break;
                float nx = -dy / l * it.r * 0.5f, ny = dx / l * it.r * 0.5f;
                quad(it.x0 + nx, it.y0 + ny, it.x1 + nx, it.y1 + ny, it.x1 - nx, it.y1 - ny, it.x0 - nx, it.y0 - ny, it.c0, it.c0);
                break;
            }
            case UiItem::TEXT: {
                float k = it.r / (fm.base - fm.cap_top > 1 ? fm.base - fm.cap_top : ink_bot - ink_top);
                float w = width(it.text.c_str(), k);
                float pen = it.align < 0 ? it.x0 : it.align > 0 ? it.x0 - w : it.x0 - w * 0.5f;
                // centre the cap height on y0
                float cy = it.y0 + ((ink_top + ink_bot) * 0.5f - (fm.cap_top + fm.base) * 0.5f) * k;
                if (it.shadow > 0) text(it.text.c_str(), pen + it.shadow, cy + it.shadow, k, rgba(0, 0, 0, 160), rgba(0, 0, 0, 160));
                text(it.text.c_str(), pen, cy, k, it.c0, it.c1);
                break;
            }
            }
        }
        submit(ctx);
    }
    float text_width(const std::string& s, float cap) {
        float k = cap / (fm.base - fm.cap_top > 1 ? fm.base - fm.cap_top : ink_bot - ink_top);
        return width(s.c_str(), k);
    }

    void submit(ID3D11DeviceContext* ctx) {
        if (v.empty()) return;
        if (v.size() > VCAP) v.resize(VCAP - VCAP % 3);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        memcpy(m.pData, v.data(), v.size() * sizeof(OV));
        ctx->Unmap(vb, 0);
        UINT stride = sizeof(OV), off = 0;
        ctx->IASetInputLayout(layout);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->RSSetState(rs);
        D3D11_VIEWPORT vp{0, 0, ow, oh, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
        ctx->Draw((UINT)v.size(), 0);
        ID3D11ShaderResourceView* none = nullptr;
        ctx->PSSetShaderResources(0, 1, &none);
    }
};

ID3D11ShaderResourceView* HudOverlay::font(ID3D11DeviceContext* ctx) {
    if (!p) return nullptr;
    p->upload(ctx);
    return p->srv;
}

bool HudOverlay::glyph(int c, FontGlyph& out) const {
    if (!p || c < FIRST || c > LAST) return false;
    const Glyph& q = p->g[c];
    out = {(float)q.x / AW, (float)q.y / AH, (float)(q.x + q.w) / AW, (float)(q.y + CH) / AH,
           (float)q.w, (float)CH, (float)q.ink_l, (float)q.ink_r, q.ink, (float)q.adv, (float)q.pad};
    return true;
}

FontMetrics HudOverlay::metrics() const { return p ? p->fm : FontMetrics{0, 0, 1}; }

void HudOverlay::draw_ui(ID3D11DeviceContext* ctx, const std::vector<UiItem>& items, int out_w, int out_h) {
    if (p) p->draw_ui(ctx, items, out_w, out_h);
}

float HudOverlay::text_width(const std::string& s, float cap) const { return p ? p->text_width(s, cap) : 0; }

bool HudOverlay::init(ID3D11Device* dev) {
    p = new Impl;
    if (p->init(dev)) return true;
    delete p;
    p = nullptr;
    return false;
}

void HudOverlay::draw(ID3D11DeviceContext* ctx, const std::vector<HudItem>& items, const HudLayout& l) {
    if (p) p->draw(ctx, items, l);
}
