// MDEC: macroblock decoder used by the FMV players (run-length codes ->
// dequantise -> IDCT -> YUV to RGB). Output is buffered and read by DMA1.
#include <cmath>
#include <deque>
#include <vector>
#include "rt.h"

void dma_mdec_out_ready();   // hw.cpp: resume a waiting DMA1 transfer

namespace {

uint8_t qt_y[64], qt_c[64];
int16_t scale_tbl[64];
uint32_t status_ctrl;              // bits 30/29 = DMA enables
bool reset_state = true;

uint32_t cmd;                      // current command word
uint32_t words_left;               // parameter words still expected
std::vector<uint32_t> in;          // parameter words of the current command
std::deque<uint32_t> out;          // decoded output words

const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21,
    28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54,
    47, 55, 62, 63};

float cosine[8][8];
struct InitCos {
    InitCos() {
        for (int x = 0; x < 8; x++)
            for (int u = 0; u < 8; u++)
                cosine[x][u] = (float)((u == 0 ? std::sqrt(0.125) : 0.5) * std::cos((2 * x + 1) * u * M_PI / 16.0));
    }
} init_cos;

int sext10(int v) { return (v << 22) >> 22; }

// Decode one 8x8 block from the halfword stream; returns false at end of data.
bool decode_block(const uint16_t* hw, size_t n, size_t& pos, const uint8_t* qt, float blk[64]) {
    for (int i = 0; i < 64; i++) blk[i] = 0;
    while (pos < n && hw[pos] == 0xFE00) pos++;            // padding
    if (pos >= n) return false;
    uint16_t h = hw[pos++];
    int q = h >> 10;
    int k = 0;
    int coef[64] = {};
    int dc = sext10(h & 0x3FF);
    coef[0] = q == 0 ? dc * 2 : dc * qt[0];
    for (;;) {
        if (pos >= n) break;
        h = hw[pos++];
        if (h == 0xFE00) break;
        k += (h >> 10) + 1;
        if (k > 63) break;
        int v = sext10(h & 0x3FF);
        coef[zigzag[k]] = q == 0 ? v * 2 : (v * qt[k] * q + 4) / 8;
    }
    // separable 2D IDCT
    float tmp[64];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            float s = 0;
            for (int u = 0; u < 8; u++) s += cosine[x][u] * coef[y * 8 + u];
            tmp[y * 8 + x] = s;
        }
    for (int x = 0; x < 8; x++)
        for (int y = 0; y < 8; y++) {
            float s = 0;
            for (int v = 0; v < 8; v++) s += cosine[y][v] * tmp[v * 8 + x];
            blk[y * 8 + x] = s;
        }
    return true;
}

int clamp8s(float v) { int i = (int)std::lround(v); return i < -128 ? -128 : i > 127 ? 127 : i; }

void emit_pixels(const int rgb[256][3], int npix) {
    uint32_t depth = (cmd >> 27) & 3;
    bool is_signed = (cmd >> 26) & 1, bit15 = (cmd >> 25) & 1;
    auto conv = [&](int c) { return is_signed ? (c & 0xFF) : ((c + 128) & 0xFF); };
    if (depth == 2) {                                       // 24-bit
        std::vector<uint8_t> b;
        b.reserve((size_t)npix * 3);
        for (int i = 0; i < npix; i++) for (int c = 0; c < 3; c++) b.push_back((uint8_t)conv(rgb[i][c]));
        for (size_t i = 0; i + 3 < b.size() + 3; i += 4) {
            uint32_t w = 0;
            for (int j = 0; j < 4; j++) if (i + j < b.size()) w |= (uint32_t)b[i + j] << (8 * j);
            if (i < b.size()) out.push_back(w);
        }
    } else if (depth == 3) {                                // 15-bit
        for (int i = 0; i < npix; i += 2) {
            uint32_t w = 0;
            for (int j = 0; j < 2; j++) {
                const int* p = rgb[i + j];
                uint32_t px = (uint32_t)(conv(p[0]) >> 3) | ((uint32_t)(conv(p[1]) >> 3) << 5) |
                              ((uint32_t)(conv(p[2]) >> 3) << 10) | (bit15 ? 0x8000u : 0);
                w |= px << (16 * j);
            }
            out.push_back(w);
        }
    } else {                                                // 4/8-bit monochrome (Y only)
        int per = depth == 0 ? 8 : 4;
        for (int i = 0; i < npix; i += per) {
            uint32_t w = 0;
            for (int j = 0; j < per; j++) {
                int y = conv(rgb[i + j][0]);
                w |= depth == 0 ? (uint32_t)(y >> 4) << (4 * j) : (uint32_t)y << (8 * j);
            }
            out.push_back(w);
        }
    }
}

void decode_macroblocks() {
    const uint16_t* hw = (const uint16_t*)in.data();
    size_t n = in.size() * 2, pos = 0;
    uint32_t depth = (cmd >> 27) & 3;
    int mbs = 0;
    while (pos < n) {
        if (depth >= 2) {
            float cr[64], cb[64], y[4][64];
            if (!decode_block(hw, n, pos, qt_c, cr)) break;
            if (!decode_block(hw, n, pos, qt_c, cb)) break;
            bool ok = true;
            for (int b = 0; b < 4 && ok; b++) ok = decode_block(hw, n, pos, qt_y, y[b]);
            if (!ok) break;
            int rgb[256][3];
            for (int py = 0; py < 16; py++)
                for (int px = 0; px < 16; px++) {
                    int bi = (py / 8) * 2 + px / 8;
                    float Y = y[bi][(py % 8) * 8 + px % 8];
                    float R = cr[(py / 2) * 8 + px / 2], B = cb[(py / 2) * 8 + px / 2];
                    int* o = rgb[py * 16 + px];
                    o[0] = clamp8s(Y + 1.402f * R);
                    o[1] = clamp8s(Y - 0.3437f * B - 0.7143f * R);
                    o[2] = clamp8s(Y + 1.772f * B);
                }
            emit_pixels(rgb, 256);
        } else {
            float y[64];
            if (!decode_block(hw, n, pos, qt_y, y)) break;
            int rgb[256][3];
            for (int i = 0; i < 64; i++) rgb[i][0] = rgb[i][1] = rgb[i][2] = clamp8s(y[i]);
            emit_pixels(rgb, 64);
        }
        mbs++;
    }
    LOG(LOG_MDEC, "mdec decoded %d macroblocks (%zu words in, %zu out)", mbs, in.size(), out.size());
}

void command_complete() {
    uint32_t op = cmd >> 29;
    if (op == 1) decode_macroblocks();
    else if (op == 2) {
        const uint8_t* b = (const uint8_t*)in.data();
        memcpy(qt_y, b, 64);
        if (cmd & 1) memcpy(qt_c, b + 64, 64);
    } else if (op == 3) {
        memcpy(scale_tbl, in.data(), 128);
    }
    in.clear();
    cmd = 0;
    if (!out.empty()) dma_mdec_out_ready();
}

void push_word(uint32_t v) {
    if (words_left == 0) {
        cmd = v;
        uint32_t op = v >> 29;
        if (op == 1) words_left = v & 0xFFFF;
        else if (op == 2) words_left = (v & 1) ? 32 : 16;
        else if (op == 3) words_left = 32;
        else words_left = 0;
        in.clear();
        if (words_left == 0) command_complete();
        return;
    }
    in.push_back(v);
    if (--words_left == 0) command_complete();
}

}  // namespace

void mdec_init() {
    out.clear(); in.clear(); words_left = 0; cmd = 0;
}

uint32_t mdec_read(uint32_t off) {
    if (off == 0) return mdec_dma_out();
    uint32_t s = 0;
    if (out.empty()) s |= 1u << 31;
    if (words_left) s |= 1u << 29;                 // command busy
    if (status_ctrl & (1u << 30)) s |= 1u << 28;   // data-in request
    if ((status_ctrl & (1u << 29)) && !out.empty()) s |= 1u << 27;
    s |= ((cmd >> 27) & 3) << 25;
    s |= ((cmd >> 26) & 1) << 24;
    s |= ((cmd >> 25) & 1) << 23;
    s |= (words_left ? words_left - 1 : 0xFFFF) & 0xFFFF;
    return s;
}

void mdec_write(uint32_t off, uint32_t v) {
    LOG(LOG_MDEC, "mdec write %u = %08x", off, v);
    if (off == 4) {
        if (v & 0x80000000u) { mdec_init(); }
        status_ctrl = v & 0x60000000u;
        return;
    }
    push_word(v);
}

void mdec_dma_in(uint32_t v) { push_word(v); }

uint32_t mdec_dma_out() {
    if (out.empty()) return 0;
    uint32_t v = out.front();
    out.pop_front();
    return v;
}

bool mdec_out_ready() { return !out.empty(); }
size_t mdec_out_words() { return out.size(); }

// Direct decode for the native FMV player: `rle` is the VLC decoder output
// (command word followed by run-length halfwords). Returns RGB888 macroblocks
// (16x16, 768 bytes each) in stream order.
std::vector<uint8_t> mdec_decode_frame(const uint32_t* rle, size_t words) {
    std::deque<uint32_t> saved_out;
    saved_out.swap(out);
    cmd = (rle[0] & 0x01FFFFFFu) | 0x20000000u | (2u << 27);   // decode, 24-bit, unsigned
    in.assign(rle + 1, rle + words);
    decode_macroblocks();
    std::vector<uint8_t> rgb;
    rgb.reserve(out.size() * 4);
    for (uint32_t w : out) for (int i = 0; i < 4; i++) rgb.push_back((uint8_t)(w >> (8 * i)));
    out.swap(saved_out);
    in.clear();
    cmd = 0;
    return rgb;
}

// Standard PS1 STR quantisation matrix (MPEG-1 intra matrix, DC weight 2),
// stored in zigzag scan order as the MDEC expects.
void mdec_set_default_tables() {
    static const uint8_t m[64] = {
        2, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38,
        22, 22, 26, 27, 29, 34, 37, 40, 22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
        26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
    for (int k = 0; k < 64; k++) qt_y[k] = qt_c[k] = m[zigzag[k]];
}
