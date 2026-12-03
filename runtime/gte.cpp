// Geometry Transformation Engine (COP2) with precision/widescreen hooks.
#include "rt.h"
#include "pgxp.h"
void ot_depth_record(const uint32_t* xy, uint16_t otz, double otz_true);   // otsort.cpp
#include <algorithm>
#include <cmath>

bool g_gte_far;   // extended-depth projection (set by the full-track hooks)

namespace {

struct Gte {
    // data registers
    int16_t v[3][3];          // VX,VY,VZ for V0..V2
    uint8_t rgbc[4];
    uint16_t otz;
    int16_t ir[4];            // IR0..IR3
    int16_t sxy[3][2];        // SXY0..SXY2 FIFO
    uint16_t sz[4];           // SZ0..SZ3 FIFO
    uint8_t rgb[3][4];        // RGB0..RGB2 FIFO
    uint32_t res1;
    int32_t mac[4];           // MAC0..MAC3
    uint32_t lzcs, lzcr;
    // control registers
    int16_t rt[3][3], l[3][3], lr[3][3];
    int32_t tr[3], bk[3], fc[3];
    int32_t ofx, ofy;
    uint16_t h;
    int16_t dqa;
    int32_t dqb;
    int16_t zsf3, zsf4;
    uint32_t flag;
    // precision shadow of the SXY FIFO
    PgxpVert prec[3];
    // true view depth behind each SZ FIFO entry (differs from SZ only for
    // extended-depth points, whose SZ is squeezed)
    int64_t szt[4];
    // the SXY entry most recently pushed out (first corner of a quad)
    int16_t sxy_out[2];
    PgxpVert prec_out;
};

Gte g;
uint8_t unr_table[0x101];

struct Init {
    Init() {
        for (int i = 0; i < 0x101; i++)
            unr_table[i] = (uint8_t)std::max(0, (0x40000 / (i + 0x100) + 1) / 2 - 0x101);
    }
} init_tables;

enum : uint32_t {
    F_IR0 = 1u << 12, F_SY2 = 1u << 13, F_SX2 = 1u << 14, F_MAC0_NEG = 1u << 15, F_MAC0_POS = 1u << 16,
    F_DIV = 1u << 17, F_SZ = 1u << 18, F_B = 1u << 19, F_G = 1u << 20, F_R = 1u << 21,
    F_IR3 = 1u << 22, F_IR2 = 1u << 23, F_IR1 = 1u << 24,
    F_MAC3_NEG = 1u << 25, F_MAC2_NEG = 1u << 26, F_MAC1_NEG = 1u << 27,
    F_MAC3_POS = 1u << 28, F_MAC2_POS = 1u << 29, F_MAC1_POS = 1u << 30,
};

int sf_shift;
bool lm;

inline int64_t check_mac(int i, int64_t v) {
    // 44-bit signed overflow checks for MAC1..3
    if (v > 0x7FFFFFFFFFFll) g.flag |= (i == 1 ? F_MAC1_POS : i == 2 ? F_MAC2_POS : F_MAC3_POS);
    else if (v < -0x80000000000ll) g.flag |= (i == 1 ? F_MAC1_NEG : i == 2 ? F_MAC2_NEG : F_MAC3_NEG);
    return (v << 20) >> 20;   // sign-extend from 44 bits
}

inline int32_t set_mac(int i, int64_t v) {
    check_mac(i, v);
    g.mac[i] = (int32_t)(v >> sf_shift);
    return g.mac[i];
}

inline void set_mac0(int64_t v) {
    if (v > 0x7FFFFFFFll) g.flag |= F_MAC0_POS;
    else if (v < -0x80000000ll) g.flag |= F_MAC0_NEG;
    g.mac[0] = (int32_t)v;
}

inline int16_t lim_ir(int i, int32_t v, bool lmf) {
    int32_t lo = lmf ? 0 : -0x8000;
    uint32_t fl = i == 1 ? F_IR1 : i == 2 ? F_IR2 : F_IR3;
    if (v < lo) { g.flag |= fl; return (int16_t)lo; }
    if (v > 0x7FFF) { g.flag |= fl; return 0x7FFF; }
    return (int16_t)v;
}

inline void set_ir(int i, int32_t v, bool lmf) { g.ir[i] = lim_ir(i, v, lmf); }

inline void mac_to_ir(bool lmf) {
    for (int i = 1; i <= 3; i++) set_ir(i, g.mac[i], lmf);
}

inline uint8_t lim_color(int i, int32_t v) {
    uint32_t fl = i == 0 ? F_R : i == 1 ? F_G : F_B;
    if (v < 0) { g.flag |= fl; return 0; }
    if (v > 0xFF) { g.flag |= fl; return 0xFF; }
    return (uint8_t)v;
}

inline void push_color() {
    memcpy(g.rgb[0], g.rgb[1], 4);
    memcpy(g.rgb[1], g.rgb[2], 4);
    g.rgb[2][0] = lim_color(0, g.mac[1] >> 4);
    g.rgb[2][1] = lim_color(1, g.mac[2] >> 4);
    g.rgb[2][2] = lim_color(2, g.mac[3] >> 4);
    g.rgb[2][3] = g.rgbc[3];
}

inline void push_sz(int64_t v) {
    g.sz[0] = g.sz[1]; g.sz[1] = g.sz[2]; g.sz[2] = g.sz[3];
    if (v < 0) { g.flag |= F_SZ; v = 0; }
    else if (v > 0xFFFF) { g.flag |= F_SZ; v = 0xFFFF; }
    g.sz[3] = (uint16_t)v;
    g.szt[0] = g.szt[1]; g.szt[1] = g.szt[2]; g.szt[2] = g.szt[3]; g.szt[3] = g.sz[3];
}

inline int16_t lim_sxy(int32_t v, uint32_t fl) {
    if (v < -0x400) { g.flag |= fl; return -0x400; }
    if (v > 0x3FF) { g.flag |= fl; return 0x3FF; }
    return (int16_t)v;
}

inline uint32_t divide(uint16_t hh, uint16_t z) {
    if (hh < z * 2) {
        int s = __builtin_clz((uint32_t)z) - 16;
        uint32_t n = (uint32_t)hh << s;
        uint32_t d = (uint32_t)z << s;
        uint32_t u = unr_table[(d - 0x7FC0) >> 7] + 0x101;
        d = (0x2000080 - d * u) >> 8;
        d = (0x0000080 + d * u) >> 8;
        uint64_t r = ((uint64_t)n * d + 0x8000) >> 16;
        return (uint32_t)std::min<uint64_t>(r, 0x1FFFF);
    }
    g.flag |= F_DIV;
    return 0x1FFFF;
}

inline void push_sxy(int16_t x, int16_t y, const PgxpVert& p) {
    g.sxy_out[0] = g.sxy[0][0]; g.sxy_out[1] = g.sxy[0][1];
    g.prec_out = g.prec[0];
    g.sxy[0][0] = g.sxy[1][0]; g.sxy[0][1] = g.sxy[1][1];
    g.sxy[1][0] = g.sxy[2][0]; g.sxy[1][1] = g.sxy[2][1];
    g.sxy[2][0] = x; g.sxy[2][1] = y;
    g.prec[0] = g.prec[1]; g.prec[1] = g.prec[2]; g.prec[2] = p;
}

// ---- extended depth (full-track drawing) ----------------------------------
// The GTE's 16-bit IR/SZ registers limit geometry to 32767 units of view
// depth: DD2 drops every polygon whose projection raises an overflow flag, so
// nothing beyond that distance is ever drawn. With g_gte_far, points past
// FAR_Z0 are projected from their true depth without overflow flags, and the
// depth the game sorts by (SZ) is squeezed smoothly into FAR_Z0..32767 so the
// ordering-table index stays inside the game's table.
constexpr int64_t FAR_Z0 = 24576, FAR_ZMAX = 32767;

uint16_t far_sz(int64_t z) {
    double d = (double)(z - FAR_Z0), r = (double)(FAR_ZMAX - FAR_Z0);
    return (uint16_t)(FAR_Z0 + (int64_t)(r * d / (d + r)));   // slope 1 at FAR_Z0, never reaches 32767
}

// AVSZ on extended-depth points: remember the OTZ the game would have got
// without the squeeze, keyed by the polygon's screen vertices (otsort.cpp).
void record_true_otz(double otz_true) {
    uint32_t xy[3];
    for (int i = 0; i < 3; i++) xy[i] = (uint16_t)g.sxy[i][0] | ((uint32_t)(uint16_t)g.sxy[i][1] << 16);
    ot_depth_record(xy, g.otz, otz_true);
}

inline uint32_t pack_xy(int16_t x, int16_t y) { return (uint16_t)x | ((uint32_t)(uint16_t)y << 16); }
bool guard_squeeze(int16_t& x, int16_t& y);

// The polygon's corners as the game will store them into its GPU packet
// (squeezed onto the guard band where they lie past it), each with its
// projection: the stores file it by packet address (pgxp_addr_store), exact
// where screen values alone are not. Near the camera all four corners of a
// road polygon can squeeze onto one point: no screen key tells them apart,
// and the road under the chase camera went missing.
struct Pending { uint32_t xy; PgxpVert v; bool used; };
Pending pend[4];
int pend_n;

void set_pending(const uint32_t* xy, const PgxpVert* v, int n) {
    pend_n = n;
    for (int i = 0; i < n; i++) pend[i] = {xy[i], v[i], false};
    g_pgxp_pending = n;
}

// The projections behind SXY0..2 (and, for a quad, the one before) belong to
// one polygon: record them for the GPU side (pgxp.h).
void record_poly(bool quad) {
    uint32_t xy[4];
    PgxpVert v[4];
    int n = 0;
    g_pgxp_pending = pend_n = 0;
    if (quad) { xy[n] = pack_xy(g.sxy_out[0], g.sxy_out[1]); v[n++] = g.prec_out; }
    for (int i = 0; i < 3; i++) { xy[n] = pack_xy(g.sxy[i][0], g.sxy[i][1]); v[n++] = g.prec[i]; }
    for (int i = 0; i < n; i++) if (!v[i].gte) return;
    pgxp_poly_record(xy, v, n);
    // And as the game will write it into the packet, with any corner past
    // the guard band squeezed onto it, where it no longer matches its own
    // projection: the whole polygon identifies its corners exactly, where
    // the per-vertex aliases may collide.
    uint32_t sq[4];
    PgxpVert sv[4];
    bool any = false;
    for (int i = 0; i < n; i++) {
        int16_t x = (int16_t)xy[i], y = (int16_t)(xy[i] >> 16);
        sq[i] = xy[i];
        sv[i] = v[i];
        if (!guard_squeeze(x, y)) continue;
        if (!v[i].squeezable) return;
        any = true;
        sq[i] = pack_xy(x, y);
        sv[i].x = v[i].sx; sv[i].y = v[i].sy; sv[i].w = v[i].sw;
        sv[i].valid = sv[i].alias = true;
    }
    if (any) pgxp_poly_record_squeezed(sq, sv, n);
    set_pending(sq, sv, n);
}

// The guard-band squeeze of DD2's per-polygon renderers (0x80053E74,
// 0x80054894, 0x80055440, 0x80056140), integer for integer: a corner past
// x 660 / -340 slides along the ray from the screen centre (160, 120) onto
// that line, then one past y 370 / -130 onto that one.
bool guard_squeeze(int16_t& x, int16_t& y) {
    int32_t X = x, Y = y;
    if (X >= 660) { Y = (int16_t)(120 + (Y - 120) * 500 / (X - 160)); X = 660; }
    else if (X < -339) { Y = (int16_t)(120 - (Y - 120) * 500 / (X - 160)); X = -340; }
    if (Y >= 370) { X = (int16_t)(160 + (X - 160) * 250 / (Y - 120)); Y = 370; }
    else if (Y < -129) { X = (int16_t)(160 - (X - 160) * 250 / (Y - 120)); Y = -130; }
    if (X == x && Y == y) return false;
    x = (int16_t)X; y = (int16_t)Y;
    return true;
}

// true_x/true_y: the unclamped projection (NAN on the camera plane); taken
// even where the GTE result saturated, as these renderers draw polygons
// without checking FLAG. A point behind the camera (z < 0) projects mirrored
// through the centre: drawn with w = z, the polygon is clipped at the camera
// plane (render_d3d11.cpp), where the game's saturated corners smeared the
// near wall and road across the screen.
void record_projection(int16_t ix, int16_t iy, PgxpVert& p, double true_x, double true_y, double z) {
    p.squeezable = std::fabs(true_x) < 1e6 && std::fabs(true_y) < 1e6;
    if (p.squeezable) { p.sx = (float)true_x; p.sy = (float)true_y; p.sw = (float)z; }
    p.seq = pgxp_record(ix, iy, p);
    int16_t gx = ix, gy = iy;
    if (!p.squeezable || z <= 0 || !guard_squeeze(gx, gy)) return;
    PgxpVert a = p;
    a.x = (float)true_x; a.y = (float)true_y;
    a.w = (float)z;
    a.valid = true;
    pgxp_record_alias(gx, gy, a);
}

bool rtp_far(const int64_t* m, bool last) {
    int64_t z = m[2] >> 12;
    uint32_t keep = g.flag;
    set_ir(1, g.mac[1], lm);
    set_ir(2, g.mac[2], lm);
    set_ir(3, g.mac[3], lm);
    g.flag = keep;                          // depth/lateral range is not an error here
    g.sz[0] = g.sz[1]; g.sz[1] = g.sz[2]; g.sz[2] = g.sz[3];
    g.sz[3] = far_sz(z);
    g.szt[0] = g.szt[1]; g.szt[1] = g.szt[2]; g.szt[2] = g.szt[3]; g.szt[3] = z;
    double ws = pgxp_ws_scale();
    double inv = (double)g.h / (double)z;
    double ofx = g.ofx / 65536.0, ofy = g.ofy / 65536.0;
    double px = ofx + (double)m[0] / 4096.0 * inv * ws;
    double py = ofy + (double)m[1] / 4096.0 * inv;
    g.mac[0] = (int32_t)std::clamp(py * 65536.0, -2147483648.0, 2147483647.0);
    int16_t ix = lim_sxy((int32_t)std::floor(std::clamp(px, -65536.0, 65535.0)), F_SX2);
    int16_t iy = lim_sxy((int32_t)std::floor(std::clamp(py, -65536.0, 65535.0)), F_SY2);
    PgxpVert p;
    p.x = (float)std::clamp(px, -1024.0, 1023.0);
    p.y = (float)std::clamp(py, -1024.0, 1023.0);
    p.w = (float)z;
    p.tol = 2.0f;
    p.valid = std::fabs(px - ix) < p.tol && std::fabs(py - iy) < p.tol;
    p.gte = true;
    record_projection(ix, iy, p, px, py, (double)z);
    push_sxy(ix, iy, p);
    if (last) {
        int64_t n = std::min<int64_t>(((int64_t)g.h << 16) / z, 0x1FFFF);
        int64_t dq = n * g.dqa + g.dqb;
        set_mac0(dq);
        int32_t v = (int32_t)(dq >> 12);
        g.ir[0] = (int16_t)std::clamp(v, 0, 0x1000);
    }
    return true;
}

void rtp_one(int vi, bool last) {
    const int16_t* vv = g.v[vi];
    int64_t m[3];
    for (int i = 0; i < 3; i++) {
        int64_t acc = (int64_t)g.tr[i] << 12;
        acc = check_mac(i + 1, acc + (int64_t)g.rt[i][0] * vv[0]);
        acc = check_mac(i + 1, acc + (int64_t)g.rt[i][1] * vv[1]);
        acc = check_mac(i + 1, acc + (int64_t)g.rt[i][2] * vv[2]);
        m[i] = acc;
        g.mac[i + 1] = (int32_t)(acc >> sf_shift);
    }
    if (g_gte_far && sf_shift && (m[2] >> 12) > FAR_Z0 && rtp_far(m, last)) return;
    set_ir(1, g.mac[1], lm);
    set_ir(2, g.mac[2], lm);
    // IR3 flag quirk: saturation flag is computed from MAC3 >> 12 regardless of sf
    {
        int32_t v12 = (int32_t)(m[2] >> 12);
        if (v12 < -0x8000 || v12 > 0x7FFF) g.flag |= F_IR3;
        int32_t v = g.mac[3];
        int32_t lo = lm ? 0 : -0x8000;
        g.ir[3] = (int16_t)std::clamp(v, lo, 0x7FFF);
    }
    push_sz(m[2] >> 12);
    uint32_t n = divide(g.h, g.sz[3]);

    int64_t sx = (int64_t)n * g.ir[1] + g.ofx;
    int64_t sy = (int64_t)n * g.ir[2] + g.ofy;
    set_mac0(sx);
    set_mac0(sy);

    // Widescreen: squeeze X around the projection centre so the 4:3 image
    // area holds a 16:9 field of view once the display is stretched.
    double ws = pgxp_ws_scale();
    int64_t sx_ws = sx;
    if (ws != 1.0) sx_ws = g.ofx + (int64_t)((double)(sx - g.ofx) * ws);
    int16_t ix = lim_sxy((int32_t)(sx_ws >> 16), F_SX2);
    int16_t iy = lim_sxy((int32_t)(sy >> 16), F_SY2);

    // Precise projection for geometry correction (sub-pixel, perspective w)
    PgxpVert p;
    double z = (double)m[2] / 4096.0;
    double ofx = g.ofx / 65536.0, ofy = g.ofy / 65536.0;
    double px = NAN, py = NAN;
    if (std::fabs(z) > 0.5 && sf_shift) {
        // Unrounded view-space position (the accumulator keeps 12 fraction bits)
        double inv = (double)g.h / z;
        double ir1 = (double)m[0] / 4096.0, ir2 = (double)m[1] / 4096.0;
        px = ofx + ir1 * inv * ws;
        py = ofy + ir2 * inv;
    }
    if (z > 0.5 && sf_shift && g.flag == 0) {
        double inv = (double)g.h / z;
        p.x = (float)std::clamp(px, -1024.0, 1023.0);
        p.y = (float)std::clamp(py, -1024.0, 1023.0);
        p.w = (float)z;
        // The hardware truncates IR1/IR2 (up to one view-space unit, h / z
        // pixels after the divide) and then the screen position: close to
        // the camera its integer result lies more than a pixel from the true
        // projection (the car on the car select screen: h / z ~ 0.9).
        p.tol = (float)(1.5 + inv);
        p.valid = std::fabs(px - ix) < p.tol && std::fabs(py - iy) < p.tol;
    } else if (std::fabs(px) < 1e6 && std::fabs(py) < 1e6) {
        // Overflowed (divide overflow close to the camera, saturated SX/SY,
        // or behind it): the integer result the game draws is not this
        // point's projection, but the true one is known. Filed as an alias
        // so it is taken at that integer value without the tolerance check
        // (near walls tore: the corner kept the game's position and got its
        // depth from the polygon's plane).
        p.x = (float)px; p.y = (float)py; p.w = (float)z;
        p.valid = p.alias = true;
    } else {
        p.x = ix; p.y = iy; p.w = 1.0f; p.valid = false;
    }
    p.gte = true;
    if ((g_log_mask & LOG_TRACE) && g_cpu.cycles / CYCLES_PER_FRAME == 2999) {
        static int n; if (n++ < 24) rt_log(LOG_TRACE, "gte out (%d,%d) ofx=%d ofy=%d h=%d", ix, iy, g.ofx >> 16, g.ofy >> 16, g.h);
    }
    record_projection(ix, iy, p, px, py, z);
    push_sxy(ix, iy, p);

    if (last) {
        int64_t dq = (int64_t)n * g.dqa + g.dqb;
        set_mac0(dq);
        int32_t v = (int32_t)(dq >> 12);
        if (v < 0) { g.flag |= F_IR0; v = 0; }
        else if (v > 0x1000) { g.flag |= F_IR0; v = 0x1000; }
        g.ir[0] = (int16_t)v;
    }
}

// FLAG accumulates over the three vertices of RTPT, but a vertex's precise
// projection is only as bad as its own flags: one corner far off screen
// (saturated SX2/SY2, which DD2's near-polygon renderers draw anyway) made
// the other two of its RTPT imprecise, and the polygon fell back to affine.
void rtp(int vi, bool last) {
    uint32_t outer = g.flag;
    g.flag = 0;
    rtp_one(vi, last);
    g.flag |= outer;
}

void mvmva_generic(const int16_t (*mx)[3], bool tv_far, const int32_t* tv, const int16_t* vec, bool lmf) {
    for (int i = 0; i < 3; i++) {
        int64_t acc = tv ? (int64_t)tv[i] << 12 : 0;
        if (tv_far) {
            // FC as translation is buggy on hardware: only the last two terms are used
            int64_t first = check_mac(i + 1, acc + (int64_t)mx[i][0] * vec[0]);
            lim_ir(i + 1, (int32_t)(first >> sf_shift), false);
            acc = 0;
            acc = check_mac(i + 1, acc + (int64_t)mx[i][1] * vec[1]);
            acc = check_mac(i + 1, acc + (int64_t)mx[i][2] * vec[2]);
        } else {
            acc = check_mac(i + 1, acc + (int64_t)mx[i][0] * vec[0]);
            acc = check_mac(i + 1, acc + (int64_t)mx[i][1] * vec[1]);
            acc = check_mac(i + 1, acc + (int64_t)mx[i][2] * vec[2]);
        }
        g.mac[i + 1] = (int32_t)(acc >> sf_shift);
    }
    mac_to_ir(lmf);
}

void mat_vec(const int16_t (*mx)[3], const int16_t* vec, const int32_t* add, bool add_shift12) {
    for (int i = 0; i < 3; i++) {
        int64_t acc = add ? (add_shift12 ? (int64_t)add[i] << 12 : add[i]) : 0;
        acc = check_mac(i + 1, acc + (int64_t)mx[i][0] * vec[0]);
        acc = check_mac(i + 1, acc + (int64_t)mx[i][1] * vec[1]);
        acc = check_mac(i + 1, acc + (int64_t)mx[i][2] * vec[2]);
        g.mac[i + 1] = (int32_t)(acc >> sf_shift);
    }
}

void normal_color(int vi) {      // L * V -> IR, then BK + LR * IR -> IR
    mat_vec(g.l, g.v[vi], nullptr, false);
    mac_to_ir(lm);
    int16_t irv[3] = {g.ir[1], g.ir[2], g.ir[3]};
    mat_vec(g.lr, irv, g.bk, true);
    mac_to_ir(lm);
}

void depth_cue_from_mac(bool from_rgb, const uint8_t* col) {
    // MAC = (col<<16) + IR0*(FC - col) ; uses either RGBC or IR-based colors
    int64_t base[3];
    for (int i = 0; i < 3; i++) base[i] = from_rgb ? ((int64_t)col[i] << 16) : ((int64_t)g.ir[i + 1] * col[i]) << 4;
    for (int i = 0; i < 3; i++) {
        int64_t t = check_mac(i + 1, ((int64_t)g.fc[i] << 12) - base[i]);
        int16_t irt = lim_ir(i + 1, (int32_t)(t >> sf_shift), false);
        int64_t r = check_mac(i + 1, base[i] + (int64_t)g.ir[0] * irt);
        g.mac[i + 1] = (int32_t)(r >> sf_shift);
    }
    mac_to_ir(lm);
    push_color();
}

void color_mul_rgbc() {      // MAC = (RGBC * IR) << 4
    for (int i = 0; i < 3; i++) {
        int64_t v = check_mac(i + 1, ((int64_t)g.rgbc[i] * g.ir[i + 1]) << 4);
        g.mac[i + 1] = (int32_t)(v >> sf_shift);
    }
}

void ncd(int vi) {
    normal_color(vi);
    // depth cue on RGBC * IR
    int64_t base[3];
    for (int i = 0; i < 3; i++) base[i] = ((int64_t)g.rgbc[i] * g.ir[i + 1]) << 4;
    for (int i = 0; i < 3; i++) {
        int64_t t = check_mac(i + 1, ((int64_t)g.fc[i] << 12) - base[i]);
        int16_t irt = lim_ir(i + 1, (int32_t)(t >> sf_shift), false);
        int64_t r = check_mac(i + 1, base[i] + (int64_t)g.ir[0] * irt);
        g.mac[i + 1] = (int32_t)(r >> sf_shift);
    }
    mac_to_ir(lm);
    push_color();
}

void ncc(int vi) {
    normal_color(vi);
    color_mul_rgbc();
    mac_to_ir(lm);
    push_color();
}

void nc(int vi) {
    normal_color(vi);
    push_color();
}

}  // namespace

extern "C" int g_pgxp_pending = 0;   // corners in pend[] (recomp.h)

// A RAM store of one of the pending corners' screen values: most likely the
// packet word. Equal values (corners squeezed onto one point) go to the
// corners in order; once all are used a value starts over, as the game may
// copy the corners somewhere before writing the packet.
extern "C" void pgxp_pending_write(uint32_t addr, uint32_t value) {
    int k = -1;
    for (int i = 0; i < pend_n; i++)
        if (pend[i].xy == value && !pend[i].used) { k = i; break; }
    if (k < 0) {
        for (int i = 0; i < pend_n; i++)
            if (pend[i].xy == value) { pend[i].used = false; if (k < 0) k = i; }
        if (k < 0) return;
    }
    pend[k].used = true;
    pgxp_addr_store(addr, value, pend[k].v);
}

// ------------------------------------------------------------------ register access

extern "C" uint32_t gte_mfc2(CPU*, int r) {
    switch (r) {
    case 0: return (uint16_t)g.v[0][0] | ((uint32_t)(uint16_t)g.v[0][1] << 16);
    case 1: return (uint32_t)(int32_t)g.v[0][2];
    case 2: return (uint16_t)g.v[1][0] | ((uint32_t)(uint16_t)g.v[1][1] << 16);
    case 3: return (uint32_t)(int32_t)g.v[1][2];
    case 4: return (uint16_t)g.v[2][0] | ((uint32_t)(uint16_t)g.v[2][1] << 16);
    case 5: return (uint32_t)(int32_t)g.v[2][2];
    case 6: { uint32_t v; memcpy(&v, g.rgbc, 4); return v; }
    case 7: return g.otz;
    case 8: case 9: case 10: case 11: return (uint32_t)(int32_t)g.ir[r - 8];
    case 12: case 13: case 14: case 15: {
        int i = r == 15 ? 2 : r - 12;
        return (uint16_t)g.sxy[i][0] | ((uint32_t)(uint16_t)g.sxy[i][1] << 16);
    }
    case 16: case 17: case 18: case 19: return g.sz[r - 16];
    case 20: case 21: case 22: { uint32_t v; memcpy(&v, g.rgb[r - 20], 4); return v; }
    case 23: return g.res1;
    case 24: case 25: case 26: case 27: return (uint32_t)g.mac[r - 24];
    case 28: case 29: {
        auto c5 = [](int16_t v) { int x = v >> 7; return (uint32_t)std::clamp(x, 0, 0x1F); };
        return c5(g.ir[1]) | (c5(g.ir[2]) << 5) | (c5(g.ir[3]) << 10);
    }
    case 30: return g.lzcs;
    case 31: return g.lzcr;
    }
    return 0;
}

extern "C" void gte_mtc2(CPU*, int r, uint32_t v) {
    switch (r) {
    case 0: g.v[0][0] = (int16_t)v; g.v[0][1] = (int16_t)(v >> 16); break;
    case 1: g.v[0][2] = (int16_t)v; break;
    case 2: g.v[1][0] = (int16_t)v; g.v[1][1] = (int16_t)(v >> 16); break;
    case 3: g.v[1][2] = (int16_t)v; break;
    case 4: g.v[2][0] = (int16_t)v; g.v[2][1] = (int16_t)(v >> 16); break;
    case 5: g.v[2][2] = (int16_t)v; break;
    case 6: memcpy(g.rgbc, &v, 4); break;
    case 7: g.otz = (uint16_t)v; break;
    case 8: case 9: case 10: case 11: g.ir[r - 8] = (int16_t)v; break;
    case 12: case 13: case 14: {
        int i = r - 12;
        g.sxy[i][0] = (int16_t)v; g.sxy[i][1] = (int16_t)(v >> 16);
        g.prec[i] = pgxp_lookup_value(v);
        break;
    }
    case 15: {
        PgxpVert p = pgxp_lookup_value(v);
        push_sxy((int16_t)v, (int16_t)(v >> 16), p);
        break;
    }
    case 16: case 17: case 18: case 19: g.sz[r - 16] = (uint16_t)v; g.szt[r - 16] = (uint16_t)v; break;
    case 20: case 21: case 22: memcpy(g.rgb[r - 20], &v, 4); break;
    case 23: g.res1 = v; break;
    case 24: case 25: case 26: case 27: g.mac[r - 24] = (int32_t)v; break;
    case 28:
        g.ir[1] = (int16_t)((v & 0x1F) << 7);
        g.ir[2] = (int16_t)(((v >> 5) & 0x1F) << 7);
        g.ir[3] = (int16_t)(((v >> 10) & 0x1F) << 7);
        break;
    case 29: break;
    case 30: {
        g.lzcs = v;
        uint32_t x = (v & 0x80000000u) ? ~v : v;
        g.lzcr = x ? (uint32_t)__builtin_clz(x) : 32;
        break;
    }
    case 31: break;
    }
}

extern "C" uint32_t gte_cfc2(CPU*, int r) {
    auto pack = [](int16_t a, int16_t b) { return (uint16_t)a | ((uint32_t)(uint16_t)b << 16); };
    switch (r) {
    case 0: return pack(g.rt[0][0], g.rt[0][1]);
    case 1: return pack(g.rt[0][2], g.rt[1][0]);
    case 2: return pack(g.rt[1][1], g.rt[1][2]);
    case 3: return pack(g.rt[2][0], g.rt[2][1]);
    case 4: return (uint32_t)(int32_t)g.rt[2][2];
    case 5: case 6: case 7: return (uint32_t)g.tr[r - 5];
    case 8: return pack(g.l[0][0], g.l[0][1]);
    case 9: return pack(g.l[0][2], g.l[1][0]);
    case 10: return pack(g.l[1][1], g.l[1][2]);
    case 11: return pack(g.l[2][0], g.l[2][1]);
    case 12: return (uint32_t)(int32_t)g.l[2][2];
    case 13: case 14: case 15: return (uint32_t)g.bk[r - 13];
    case 16: return pack(g.lr[0][0], g.lr[0][1]);
    case 17: return pack(g.lr[0][2], g.lr[1][0]);
    case 18: return pack(g.lr[1][1], g.lr[1][2]);
    case 19: return pack(g.lr[2][0], g.lr[2][1]);
    case 20: return (uint32_t)(int32_t)g.lr[2][2];
    case 21: case 22: case 23: return (uint32_t)g.fc[r - 21];
    case 24: return (uint32_t)g.ofx;
    case 25: return (uint32_t)g.ofy;
    case 26: return (uint32_t)(int32_t)(int16_t)g.h;   // sign-extension hardware quirk
    case 27: return (uint32_t)(int32_t)g.dqa;
    case 28: return (uint32_t)g.dqb;
    case 29: return (uint32_t)(int32_t)g.zsf3;
    case 30: return (uint32_t)(int32_t)g.zsf4;
    case 31: return g.flag;
    }
    return 0;
}

extern "C" void gte_ctc2(CPU*, int r, uint32_t v) {
    auto lo = [](uint32_t x) { return (int16_t)x; };
    auto hi = [](uint32_t x) { return (int16_t)(x >> 16); };
    switch (r) {
    case 0: g.rt[0][0] = lo(v); g.rt[0][1] = hi(v); break;
    case 1: g.rt[0][2] = lo(v); g.rt[1][0] = hi(v); break;
    case 2: g.rt[1][1] = lo(v); g.rt[1][2] = hi(v); break;
    case 3: g.rt[2][0] = lo(v); g.rt[2][1] = hi(v); break;
    case 4: g.rt[2][2] = lo(v); break;
    case 5: case 6: case 7: g.tr[r - 5] = (int32_t)v; break;
    case 8: g.l[0][0] = lo(v); g.l[0][1] = hi(v); break;
    case 9: g.l[0][2] = lo(v); g.l[1][0] = hi(v); break;
    case 10: g.l[1][1] = lo(v); g.l[1][2] = hi(v); break;
    case 11: g.l[2][0] = lo(v); g.l[2][1] = hi(v); break;
    case 12: g.l[2][2] = lo(v); break;
    case 13: case 14: case 15: g.bk[r - 13] = (int32_t)v; break;
    case 16: g.lr[0][0] = lo(v); g.lr[0][1] = hi(v); break;
    case 17: g.lr[0][2] = lo(v); g.lr[1][0] = hi(v); break;
    case 18: g.lr[1][1] = lo(v); g.lr[1][2] = hi(v); break;
    case 19: g.lr[2][0] = lo(v); g.lr[2][1] = hi(v); break;
    case 20: g.lr[2][2] = lo(v); break;
    case 21: case 22: case 23: g.fc[r - 21] = (int32_t)v; break;
    case 24: g.ofx = (int32_t)v; break;
    case 25: g.ofy = (int32_t)v; break;
    case 26: g.h = (uint16_t)v; break;
    case 27: g.dqa = (int16_t)v; break;
    case 28: g.dqb = (int32_t)v; break;
    case 29: g.zsf3 = (int16_t)v; break;
    case 30: g.zsf4 = (int16_t)v; break;
    case 31:
        g.flag = v & 0x7FFFF000u;
        if (g.flag & 0x7F87E000u) g.flag |= 0x80000000u;
        break;
    }
}

extern "C" void gte_lwc2(CPU* c, int r, uint32_t addr) { gte_mtc2(c, r, mem_r32(addr)); }
extern "C" void gte_swc2(CPU* c, int r, uint32_t addr) {
    uint32_t v = gte_mfc2(c, r);
    mem_w32(addr, v);
    if (r >= 12 && r <= 15) {
        const PgxpVert& p = g.prec[r == 15 ? 2 : r - 12];
        if (p.gte) pgxp_addr_store(addr, v, p);
    }
}

// ------------------------------------------------------------------ commands

static uint32_t g_cmd_hist[64];
void gte_stats_dump() {
    char buf[512]; int n = 0;
    for (int i = 0; i < 64; i++) if (g_cmd_hist[i]) n += snprintf(buf + n, sizeof buf - n, " %02x:%u", i, g_cmd_hist[i]);
    rt_log(LOG_GPU, "gte cmds:%s", buf);
    memset(g_cmd_hist, 0, sizeof g_cmd_hist);
}
#ifdef RT_WATCH
#include <map>
static void gte_profile(CPU* c, uint32_t op) {
    static const char* e = getenv("DD2_GTEPROF");
    if (!e) return;
    static uint64_t f0 = strtoull(e, nullptr, 10);
    static std::map<uint64_t, uint32_t> h;
    uint64_t fr = c->cycles / CYCLES_PER_FRAME;
    if (fr < f0) return;
    if (fr < f0 + 10) { h[((uint64_t)c->pc << 8) | (op & 0x3F)]++; return; }
    if (h.empty()) return;
    for (auto& [k, n] : h) rt_log(0, "gteprof func %08x op %02x : %u", (uint32_t)(k >> 8), (uint32_t)(k & 0xFF), n);
    h.clear();
    f0 = ~0ull / 2;
}
#endif
extern "C" void gte_cmd(CPU* c_, uint32_t op) {
#ifdef RT_WATCH
    gte_profile(c_, op);
#endif
    g_cmd_hist[op & 0x3F]++;
    sf_shift = (op & (1u << 19)) ? 12 : 0;
    lm = (op >> 10) & 1;
    g.flag = 0;
    switch (op & 0x3F) {
    case 0x01: rtp(0, true); break;                                   // RTPS
    case 0x30: rtp(0, false); rtp(1, false); rtp(2, true); break;     // RTPT
    case 0x06: {                                                      // NCLIP
        record_poly(false);
        int64_t v = (int64_t)g.sxy[0][0] * (g.sxy[1][1] - g.sxy[2][1]) +
                    (int64_t)g.sxy[1][0] * (g.sxy[2][1] - g.sxy[0][1]) +
                    (int64_t)g.sxy[2][0] * (g.sxy[0][1] - g.sxy[1][1]);
        // Use precise coordinates when available so backface culling stays
        // stable for sub-pixel triangles.
        const PgxpVert* q = g.prec;
        if (q[0].gte && q[1].gte && q[2].gte && q[0].squeezable && q[1].squeezable && q[2].squeezable) {
            // The true projections (record_projection), also where the GTE's
            // own result saturated. A corner behind the camera projects
            // mirrored through the centre, which turns the winding round:
            // the facing is the sign of the homogeneous determinant,
            // pv * w0 * w1 * w2. The game's integer corners say nothing once
            // one is saturated or behind the camera, so there the true
            // facing always decides (road and wall quads next to the chase
            // camera were culled for a frame, leaving holes onto the sky).
            double pv = (double)q[0].sx * ((double)q[1].sy - q[2].sy) + (double)q[1].sx * ((double)q[2].sy - q[0].sy) +
                        (double)q[2].sx * ((double)q[0].sy - q[1].sy);
            bool odd = false, off = false;
            for (int i = 0; i < 3; i++) { odd ^= q[i].sw < 0; off |= q[i].alias || !q[i].valid || !(q[i].sw > 0); }
            if (odd) pv = -pv;
            if (off ? pv != 0 : ((pv > 0) != (v > 0) && std::fabs(pv) > 0.5)) v = pv > 0 ? 1 : -1;
        } else if (q[0].valid && q[1].valid && q[2].valid) {
            double x0 = q[0].x, y0 = q[0].y, x1 = q[1].x, y1 = q[1].y, x2 = q[2].x, y2 = q[2].y;
            double pv = x0 * (y1 - y2) + x1 * (y2 - y0) + x2 * (y0 - y1);
            if ((pv > 0) != (v > 0) && std::fabs(pv) > 0.5) v = pv > 0 ? 1 : -1;
        }
        set_mac0(v);
        break;
    }
    case 0x0C: {                                                      // OP (cross product)
        int32_t d1 = g.rt[0][0], d2 = g.rt[1][1], d3 = g.rt[2][2];
        set_mac(1, (int64_t)g.ir[3] * d2 - (int64_t)g.ir[2] * d3);
        set_mac(2, (int64_t)g.ir[1] * d3 - (int64_t)g.ir[3] * d1);
        set_mac(3, (int64_t)g.ir[2] * d1 - (int64_t)g.ir[1] * d2);
        mac_to_ir(lm);
        break;
    }
    case 0x10: depth_cue_from_mac(true, g.rgbc); break;              // DPCS
    case 0x11: {                                                      // INTPL
        int64_t base[3] = {(int64_t)g.ir[1] << 12, (int64_t)g.ir[2] << 12, (int64_t)g.ir[3] << 12};
        for (int i = 0; i < 3; i++) {
            int64_t t = check_mac(i + 1, ((int64_t)g.fc[i] << 12) - base[i]);
            int16_t irt = lim_ir(i + 1, (int32_t)(t >> sf_shift), false);
            int64_t r = check_mac(i + 1, base[i] + (int64_t)g.ir[0] * irt);
            g.mac[i + 1] = (int32_t)(r >> sf_shift);
        }
        mac_to_ir(lm);
        push_color();
        break;
    }
    case 0x12: {                                                      // MVMVA
        int mx = (op >> 17) & 3, vx = (op >> 15) & 3, tx = (op >> 13) & 3;
        static int16_t bad[3][3];
        const int16_t (*m)[3];
        if (mx == 0) m = g.rt;
        else if (mx == 1) m = g.l;
        else if (mx == 2) m = g.lr;
        else {
            // garbage matrix on hardware
            bad[0][0] = (int16_t)-(g.rgbc[0] << 4); bad[0][1] = (int16_t)(g.rgbc[0] << 4); bad[0][2] = g.ir[0];
            bad[1][0] = bad[1][1] = bad[1][2] = g.rt[0][2];
            bad[2][0] = bad[2][1] = bad[2][2] = g.rt[1][1];
            m = bad;
        }
        int16_t vec[3];
        if (vx < 3) memcpy(vec, g.v[vx], sizeof vec);
        else { vec[0] = g.ir[1]; vec[1] = g.ir[2]; vec[2] = g.ir[3]; }
        const int32_t* tv = tx == 0 ? g.tr : tx == 1 ? g.bk : tx == 2 ? g.fc : nullptr;
        mvmva_generic(m, tx == 2, tv, vec, lm);
        break;
    }
    case 0x13: ncd(0); break;                                         // NCDS
    case 0x16: ncd(0); ncd(1); ncd(2); break;                         // NCDT
    case 0x14: {                                                      // CDP
        int16_t irv[3] = {g.ir[1], g.ir[2], g.ir[3]};
        mat_vec(g.lr, irv, g.bk, true);
        mac_to_ir(lm);
        int64_t base[3];
        for (int i = 0; i < 3; i++) base[i] = ((int64_t)g.rgbc[i] * g.ir[i + 1]) << 4;
        for (int i = 0; i < 3; i++) {
            int64_t t = check_mac(i + 1, ((int64_t)g.fc[i] << 12) - base[i]);
            int16_t irt = lim_ir(i + 1, (int32_t)(t >> sf_shift), false);
            int64_t r = check_mac(i + 1, base[i] + (int64_t)g.ir[0] * irt);
            g.mac[i + 1] = (int32_t)(r >> sf_shift);
        }
        mac_to_ir(lm);
        push_color();
        break;
    }
    case 0x1B: ncc(0); break;                                         // NCCS
    case 0x3F: ncc(0); ncc(1); ncc(2); break;                         // NCCT
    case 0x1C: {                                                      // CC
        int16_t irv[3] = {g.ir[1], g.ir[2], g.ir[3]};
        mat_vec(g.lr, irv, g.bk, true);
        mac_to_ir(lm);
        color_mul_rgbc();
        mac_to_ir(lm);
        push_color();
        break;
    }
    case 0x1E: nc(0); break;                                          // NCS
    case 0x20: nc(0); nc(1); nc(2); break;                            // NCT
    case 0x28:                                                        // SQR
        for (int i = 1; i <= 3; i++) set_mac(i, (int64_t)g.ir[i] * g.ir[i]);
        mac_to_ir(lm);
        break;
    case 0x29: {                                                      // DCPL
        int64_t base[3];
        for (int i = 0; i < 3; i++) base[i] = ((int64_t)g.rgbc[i] * g.ir[i + 1]) << 4;
        for (int i = 0; i < 3; i++) {
            int64_t t = check_mac(i + 1, ((int64_t)g.fc[i] << 12) - base[i]);
            int16_t irt = lim_ir(i + 1, (int32_t)(t >> sf_shift), false);
            int64_t r = check_mac(i + 1, base[i] + (int64_t)g.ir[0] * irt);
            g.mac[i + 1] = (int32_t)(r >> sf_shift);
        }
        mac_to_ir(lm);
        push_color();
        break;
    }
    case 0x2A:                                                        // DPCT
        for (int k = 0; k < 3; k++) depth_cue_from_mac(true, g.rgb[0]);
        break;
    case 0x2D: {                                                      // AVSZ3
        int64_t v = (int64_t)g.zsf3 * (g.sz[1] + g.sz[2] + g.sz[3]);
        set_mac0(v);
        int64_t o = v >> 12;
        if (o < 0) { g.flag |= F_SZ; o = 0; } else if (o > 0xFFFF) { g.flag |= F_SZ; o = 0xFFFF; }
        g.otz = (uint16_t)o;
        record_poly(false);
        if (g_gte_far)
            record_true_otz(g.zsf3 * (double)(g.szt[1] + g.szt[2] + g.szt[3]) / 4096.0);
        break;
    }
    case 0x2E: {                                                      // AVSZ4
        int64_t v = (int64_t)g.zsf4 * (g.sz[0] + g.sz[1] + g.sz[2] + g.sz[3]);
        set_mac0(v);
        int64_t o = v >> 12;
        if (o < 0) { g.flag |= F_SZ; o = 0; } else if (o > 0xFFFF) { g.flag |= F_SZ; o = 0xFFFF; }
        g.otz = (uint16_t)o;
        record_poly(true);
        if (g_gte_far)
            record_true_otz(g.zsf4 * (double)(g.szt[0] + g.szt[1] + g.szt[2] + g.szt[3]) / 4096.0);
        break;
    }
    case 0x3D:                                                        // GPF
        for (int i = 1; i <= 3; i++) set_mac(i, (int64_t)g.ir[0] * g.ir[i]);
        mac_to_ir(lm);
        push_color();
        break;
    case 0x3E:                                                        // GPL
        for (int i = 1; i <= 3; i++)
            set_mac(i, ((int64_t)g.mac[i] << sf_shift) + (int64_t)g.ir[0] * g.ir[i]);
        mac_to_ir(lm);
        push_color();
        break;
    default:
        LOG(LOG_GPU, "unknown GTE op %07x", op);
        break;
    }
    if (g.flag & 0x7F87E000u) g.flag |= 0x80000000u;
}

// ---- far-depth ordering support (see otsort.cpp) ---------------------------
// OTZ units per unit of SZ (AVSZ4: OTZ = ZSF4 * avg(SZ) / 1024).
double gte_ot_scale() { return g.zsf4 > 0 ? g.zsf4 / 1024.0 : 0.0; }
double gte_far_z0() { return (double)FAR_Z0; }
// SZ the extended projection reports for a true view depth z, and back.
double gte_far_squeeze(double z) {
    if (z <= FAR_Z0) return z;
    double d = z - FAR_Z0, r = (double)(FAR_ZMAX - FAR_Z0);
    return FAR_Z0 + r * d / (d + r);
}
double gte_far_unsqueeze(double sz) {
    if (sz <= FAR_Z0) return sz;
    double s = sz - FAR_Z0, r = (double)(FAR_ZMAX - FAR_Z0);
    if (s >= r - 0.5) return 1e9;
    return FAR_Z0 + s * r / (r - s);
}
