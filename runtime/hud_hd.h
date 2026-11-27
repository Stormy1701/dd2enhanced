// HD race HUD: the game's HUD sprites (label panels, digit fonts) are
// recognised from their texture and redrawn at output resolution with a
// vector font instead of the 320x240 artwork.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "render.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

enum HudKind : uint8_t { HUD_LABEL, HUD_SMALL, HUD_BIG, HUD_UNIT, HUD_CAR, HUD_ARROWS, HUD_LIGHTS, HUD_LAMP, HUD_WORD };

struct HudItem {
    HudKind kind;
    uint8_t id;                 // label index, or the glyph character
    float x0, y0, x1, y1;       // native pixels, relative to the draw area
    uint16_t c0 = 0, c1 = 0;    // damage arrows: left / right colour (15-bit, 0 = hidden)
    uint32_t rgb = 0;           // start lamp: its colour (0xBBGGRR); word: top colour
    uint32_t rgb2 = 0;          // word: bottom colour
    bool stp = false;           // word: most texels have the semi-transparency bit
    bool operator==(const HudItem& o) const {
        return kind == o.kind && id == o.id && x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1;
    }
};

// Whether a 2D textured primitive is a known HUD sprite. x/y: its bounding
// box in VRAM drawing coordinates (draw offset applied).
bool hud_classify(const RState& s, const uint16_t* vram, float x0, float y0, float x1, float y1, HudItem& out);

struct HudLayout {
    float vx, vy, vw, vh;       // output rectangle the display area is shown in
    float area_w, area_h;       // native draw area size
    float ws;                   // horizontal squeeze (1 = none)
    int mode;                   // 0 stretched, 1 4:3 centred, 2 blocks pulled to the edges
    int out_w, out_h;
};

// Text of a HUD_WORD item (an image of a word or line of text).
const char* hud_word_text(uint8_t id);
// A race message / pause word (always a screen-space sprite; the front-end
// button labels are placed through the GTE).
bool hud_word_screen(uint8_t id);
// Whether some word image has this texture size (cheap pre-check before hashing).
bool hud_word_size(int w, int h);

// ---- HD menu text ------------------------------------------------------------
// The game's text system (main EXE 0x8004C648 creates a string, 0x8004D42C
// animates them) turns every string into one textured quad per character in
// two packet buffers, and keeps the character of glyph i at charbuf[i]. A
// glyph packet is therefore mapped back to its character and drawn with the
// vector font instead, in the game's own draw order.
struct TextGlyph {
    int c;                      // the character
    float cap_v, base_v;        // texel rows (from the glyph's v0) of the string's cap line and baseline
    bool lower_only;            // no capitals/digits in the string: cap_v is the x-height line
    // The whole string, for laying it out with the vector font's spacing:
    int obj, j, n;              // string object, this glyph's index in it, glyph count
    uint32_t stamp;             // changes when the strings are rebuilt / redrawn
    const char* str;            // its characters (n)
    const float* ink_l;         // per glyph: ink left / right edge in packet screen x (l > r: no ink)
    const float* ink_r;
};
// Whether a GPU packet (24-bit address) is a glyph of a printable string.
bool text_glyph(uint32_t pkt, TextGlyph& out);

// Ink of one glyph sprite: bounding box in texels (relative to u0/v0,
// exclusive max) and its fill colour (top / bottom half, 0xBBGGRR).
struct GlyphInk { int l, t, r, b; uint32_t top, bot; bool stp; };
bool glyph_ink(const RState& s, const uint16_t* vram, int u0, int v0, int u1, int v1, GlyphInk& out);

// One character of the vector font: its cell in the atlas (normalised uv)
// and, in atlas pixels relative to the cell, its size and ink box.
struct FontGlyph { float u0, v0, u1, v1, w, h, ink_l, ink_r; bool ink; float adv, pad; };
struct FontMetrics { float cap_top, x_top, base; };   // atlas pixels, cell relative

// Generic UI primitive (output pixels; colours 0xAABBGGRR).
struct UiItem {
    enum Kind : uint8_t { RECT, RRECT, DISC, TEXT, LINE } kind = RECT;   // LINE: x0,y0 -> x1,y1, width r
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;   // TEXT: x0 = anchor (see align), y0 = centre of the cap height
    float r = 0;                             // RRECT corner radius, DISC radius, TEXT cap height
    uint32_t c0 = 0xFFFFFFFF, c1 = 0xFFFFFFFF;   // top / bottom (DISC: centre / rim)
    int align = -1;                          // TEXT: -1 left, 0 centre, 1 right
    float shadow = 0;
    std::string text;
};

class HudOverlay {
public:
    bool init(ID3D11Device* dev);
    void draw(ID3D11DeviceContext* ctx, const std::vector<HudItem>& items, const HudLayout& l);
    // Font atlas (single channel coverage), uploaded on first use.
    ID3D11ShaderResourceView* font(ID3D11DeviceContext* ctx);
    bool glyph(int c, FontGlyph& out) const;
    FontMetrics metrics() const;
    void draw_ui(ID3D11DeviceContext* ctx, const std::vector<UiItem>& items, int out_w, int out_h);
    float text_width(const std::string& s, float cap) const;
    struct Impl;
    Impl* p = nullptr;
};
