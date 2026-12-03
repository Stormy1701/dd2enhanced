// GPU front-end: GP0/GP1 command processing, GPUSTAT, display timing state.
#include "rt.h"
#include "render.h"
#include "pgxp.h"

Renderer* g_renderer;

namespace {

uint32_t fifo[16];
uint32_t fifo_addr[16];   // RAM address each word was sent from by DMA (0 = not DMA)
int fifo_n;
int need;                      // words needed for current command (0 = none)

enum Mode { CMD, VRAM_WRITE, VRAM_READ, POLYLINE } mode = CMD;
int xfer_x, xfer_y, xfer_w, xfer_h, xfer_i;
std::vector<uint16_t> xfer;
std::vector<uint16_t> readback;
size_t read_pos;

// draw state
uint32_t texpage;              // E1 bits
uint32_t tw;                   // E2
int32_t da_x0, da_y0, da_x1, da_y1;
int32_t off_x, off_y;
bool set_mask, check_mask;
bool tex_disable;
// display state
uint32_t disp_x, disp_y;
uint32_t h_start = 0x200, h_end = 0xC00, v_start = 0x10, v_end = 0x100;
uint32_t disp_mode;
bool disp_enabled;
uint32_t dma_dir;
bool irq_flag;
bool odd_field;
uint32_t gpuread_latch;

// polyline
RVtx pl_prev;
bool pl_shaded;
uint32_t pl_cmd;
int pl_stage;                  // 0: expecting color (if shaded) / vertex
uint32_t pl_color;

int cmd_length(uint32_t cmd) {
    uint32_t op = cmd >> 24;
    switch (op >> 5) {
    case 1: {   // polygon
        bool quad = op & 8, shaded = op & 0x10, tex = op & 4;
        int verts = quad ? 4 : 3;
        int per = 1 + (tex ? 1 : 0) + (shaded ? 1 : 0);
        return 1 + verts * per - (shaded ? 1 : 0);
    }
    case 2:     // line
        if (op & 8) return -1;  // polyline: variable
        return (op & 0x10) ? 4 : 3;
    case 3: {   // rect
        int n = 2;
        if (op & 4) n++;
        if (((op >> 3) & 3) == 0) n++;
        return n;
    }
    case 4: return 4;           // VRAM->VRAM
    case 5: return 3;           // CPU->VRAM
    case 6: return 3;           // VRAM->CPU
    default:
        if (op == 0x02) return 3;
        return 1;
    }
}

RState make_state(uint32_t op, uint32_t clut_word, uint32_t page_word, bool textured) {
    RState s;
    s.textured = textured && !tex_disable;
    s.raw = textured && (op & 1);
    s.semi = op & 2;
    s.gouraud = (op >> 5) == 1 ? (op & 0x10) : ((op >> 5) == 2 ? (op & 0x10) : false);
    uint32_t tp = textured && (op >> 5) == 1 ? page_word : texpage;
    if (textured && (op >> 5) == 1) {
        // polygon texpage overrides E1 bits 0-8 and 11
        texpage = (texpage & ~0x9FFu) | (tp & 0x9FF);
    }
    tp = texpage;
    s.tpx = (tp & 0xF) * 64;
    s.tpy = ((tp >> 4) & 1) * 256;
    s.semi_mode = (tp >> 5) & 3;
    s.tex_depth = (tp >> 7) & 3;
    if (s.tex_depth == 3) s.tex_depth = 2;
    s.dither = (tp >> 9) & 1;
    s.clut_x = (clut_word & 0x3F) * 16;
    s.clut_y = (clut_word >> 6) & 0x1FF;
    s.set_mask = set_mask;
    s.check_mask = check_mask;
    s.clip_x0 = da_x0; s.clip_y0 = da_y0; s.clip_x1 = da_x1; s.clip_y1 = da_y1;
    s.tw_mask_x = (tw & 0x1F) * 8;
    s.tw_mask_y = ((tw >> 5) & 0x1F) * 8;
    s.tw_off_x = ((tw >> 10) & 0x1F) * 8;
    s.tw_off_y = ((tw >> 15) & 0x1F) * 8;
    return s;
}

inline int16_t sext11(uint32_t v) { return (int16_t)((int32_t)(v << 21) >> 21); }

extern uint64_t primlog_frame, primlog_span, cur_frame;
FILE* primlog_file();
// DD2_PRIMLOG: the positions and depths each polygon was finally drawn with.
void primlog_resolved(const RVtx* v, int n, bool persp) {
    if (cur_frame < primlog_frame || cur_frame > primlog_frame + primlog_span) return;
    FILE* f = primlog_file();
    fprintf(f, "   -> persp=%d sky=%d", persp, g_dma_backdrop);
    for (int i = 0; i < n; i++) fprintf(f, " (%.2f,%.2f w=%.1f%s)", v[i].fx, v[i].fy, v[i].w, v[i].precise ? "" : " imp");
    fputc('\n', f);
}

void apply_pgxp(RVtx& v, uint32_t xy, const PgxpVert* p) {
    int16_t x = sext11(xy), y = sext11(xy >> 16);
    v.gte = p && p->gte;
    // An alias (pgxp.h: a corner the game squeezed onto its guard band) is
    // its projection's true position, which lies off the squeezed pixel.
    if (p && p->valid && (p->alias || (std::fabs(p->x - x) < p->tol && std::fabs(p->y - y) < p->tol))) {
        v.fx = p->x + off_x; v.fy = p->y + off_y; v.w = p->w; v.precise = true;
    } else {
        v.fx = v.x; v.fy = v.y; v.w = 1.0f; v.precise = false;
    }
}

RVtx make_vtx(uint32_t xy, uint32_t color) {
    RVtx v{};
    int16_t x = sext11(xy), y = sext11(xy >> 16);
    v.x = (int16_t)(x + off_x);
    v.y = (int16_t)(y + off_y);
    PgxpVert p = pgxp_lookup_value(xy);
    apply_pgxp(v, xy, p.gte ? &p : nullptr);
    v.r = color & 0xFF; v.g = (color >> 8) & 0xFF; v.b = (color >> 16) & 0xFF;
    return v;
}

// Choose, per vertex, the projection that belongs with the polygon's other
// vertices (see pgxp.h): the most recent one alone may be another point that
// projected onto the same pixel, and its depth would warp the texture.
void resolve_pgxp(RVtx* v, const uint32_t* xy, const uint32_t* addr, int verts) {
    // Exact: the projection the game stored into this very packet word.
    PgxpVert av[4];
    bool by_addr[4];
    int na = 0;
    for (int i = 0; i < verts; i++) na += by_addr[i] = pgxp_addr_lookup(addr[i], xy[i], &av[i]);
    if (na == verts) {
        for (int i = 0; i < verts; i++) {
            apply_pgxp(v[i], xy[i], &av[i]);
            if (v[i].precise) {
                float px = av[i].x, py = av[i].y;
                pgxp_snap(xy[i], &px, &py);
                v[i].fx = px + off_x; v[i].fy = py + off_y;
            }
        }
        return;
    }
    // Next best: the projections the game fed to NCLIP/AVSZ for this polygon.
    PgxpVert rec[4];
    bool found[4];
    pgxp_poly_lookup(xy, verts, rec, found);
    bool alias[4] = {};
    int nf = 0;
    for (int i = 0; i < verts; i++) {
        if (by_addr[i]) { rec[i] = av[i]; found[i] = true; }
        nf += found[i];
    }
    if (nf == verts) {
        for (int i = 0; i < verts; i++) { apply_pgxp(v[i], xy[i], &rec[i]); alias[i] = rec[i].alias; }
    } else {
        PgxpVert cand[4][6];
        const PgxpVert* cp[4];
        int n[4], pick[4];
        for (int i = 0; i < verts; i++) {
            if (found[i]) { cand[i][0] = rec[i]; n[i] = 1; }   // pins the pick to this polygon's batch
            else n[i] = pgxp_candidates(xy[i], cand[i], 6);
            cp[i] = cand[i];
        }
        pgxp_pick(cp, n, verts, pick);
        // Two corners on one pixel are still two projections (near polygons
        // can have two corners squeezed onto the same guard-band point):
        // give them distinct ones, in projection order like the packet's.
        for (int i = 0; i < verts; i++)
            for (int j = i + 1; j < verts; j++) {
                if (xy[i] != xy[j] || found[i] || found[j] || pick[i] < 0 || pick[i] != pick[j]) continue;
                uint32_t s0 = cand[i][pick[i]].seq, bd = ~0u;
                int k = -1;
                for (int c2 = 0; c2 < n[j]; c2++) {
                    if (c2 == pick[i]) continue;
                    uint32_t s = cand[j][c2].seq, d = s > s0 ? s - s0 : s0 - s;
                    if (d < bd) { bd = d; k = c2; }
                }
                if (k < 0) continue;
                int a = pick[i], b = k;
                if (cand[i][a].seq > cand[i][b].seq) std::swap(a, b);
                pick[i] = a; pick[j] = b;
            }
        for (int i = 0; i < verts; i++) {
            apply_pgxp(v[i], xy[i], pick[i] >= 0 ? &cand[i][pick[i]] : nullptr);
            alias[i] = pick[i] >= 0 && cand[i][pick[i]].alias;
        }
    }
    // The depth (w) above is per polygon, but the screen position of a corner
    // must not be: two polygons sharing a corner could pick different points
    // that landed on the same pixel and leave a crack between them (distant
    // road tiles showed the ground through). Decide it from the vertex value
    // alone, like the PS1 does with its integer coordinates.
    for (int i = 0; i < verts; i++) {
        if (!v[i].precise || by_addr[i] || alias[i]) continue;
        float px, py;
        int st = pgxp_shared_pos(xy[i], &px, &py);
        if (st) { v[i].fx = px + off_x; v[i].fy = py + off_y; }
    }
}

// Perspective correction is decided per polygon: a quad drawn with one
// triangle perspective-correct and the other affine shows a seam that
// swims as the camera moves. Vertices the game made itself (corners it
// clipped to its guard band, so no GTE depth) get their depth from the
// polygon's plane: 1/w is linear in screen space.
bool complete_depth(RVtx* v, int n) {
    int idx[4], np = 0;
    for (int i = 0; i < n; i++) if (v[i].precise) idx[np++] = i;
    if (np == n) return true;
    if (np < 3) return false;
    // 1/w is not linear across the camera plane (a corner behind it projects
    // mirrored): no plane to take the depth from.
    for (int i = 0; i < np; i++) if (!(v[idx[i]].w > 0)) return false;
    const RVtx &a = v[idx[0]], &b = v[idx[1]], &c = v[idx[2]];
    double x1 = b.fx - a.fx, y1 = b.fy - a.fy, x2 = c.fx - a.fx, y2 = c.fy - a.fy;
    double det = x1 * y2 - x2 * y1;
    if (std::fabs(det) < 1.0) return false;
    double ia = 1.0 / a.w, q1 = 1.0 / b.w - ia, q2 = 1.0 / c.w - ia;
    double gx = (q1 * y2 - q2 * y1) / det, gy = (x1 * q2 - x2 * q1) / det;
    float wmin = std::min({a.w, b.w, c.w}), wmax = std::max({a.w, b.w, c.w});
    for (int i = 0; i < n; i++) {
        if (v[i].precise) continue;
        double inv = ia + gx * (v[i].x - a.fx) + gy * (v[i].y - a.fy);
        if (!(inv > 0)) return false;
        double w = 1.0 / inv;
        if (w < wmin * 0.25 || w > wmax * 4.0) return false;
        v[i].fx = v[i].x; v[i].fy = v[i].y; v[i].w = (float)w; v[i].precise = true;
    }
    return true;
}

void draw_polygon() {
    uint32_t op = fifo[0] >> 24;
    bool quad = op & 8, shaded = op & 0x10, tex = op & 4;
    int verts = quad ? 4 : 3;
    RVtx v[4];
    uint32_t clut = 0, page = 0, xys[4], addrs[4];
    int k = 0;
    uint32_t col = fifo[k++] & 0xFFFFFF;
    for (int i = 0; i < verts; i++) {
        if (shaded && i > 0) col = fifo[k++] & 0xFFFFFF;
        addrs[i] = fifo_addr[k];
        uint32_t xy = fifo[k++];
        xys[i] = xy;
        v[i] = make_vtx(xy, col);
        if ((g_log_mask & LOG_TRACE) && g_cpu.cycles / CYCLES_PER_FRAME == 3000) {
            static int n; if (n++ < 24) rt_log(LOG_TRACE, "gpu poly op=%02x v%d xy=%08x (%d,%d) gte=%d", op, i, xy, sext11(xy), sext11(xy >> 16), v[i].gte);
        }
        if (tex) {
            uint32_t uv = fifo[k++];
            v[i].u = uv & 0xFF;
            v[i].v = (uv >> 8) & 0xFF;
            if (i == 0) clut = uv >> 16;
            if (i == 1) page = uv >> 16;
        }
    }
    resolve_pgxp(v, xys, addrs, verts);
    // The race HUD's static packets (start lights, panels, digits, damage
    // display: 0x80079C94-0x8007A914) are screen-space. Their corners can
    // coincide with a world vertex the GTE projected onto the same pixel
    // this frame, which made a HUD quad look like a 3D polygon at fixed
    // points of some tracks (the HD HUD then missed it and the original
    // sprite flickered in).
    uint32_t pkt = g_dma_packet & 0xFFFFFF;
    if (pkt >= 0x079C00 && pkt < 0x07AA00)
        for (int i = 0; i < verts; i++) {
            v[i].gte = v[i].precise = false;
            v[i].fx = v[i].x; v[i].fy = v[i].y; v[i].w = 1.0f;
        }
    RState s = make_state(op, clut, page, tex);
    int gte_verts = 0;
    for (int i = 0; i < verts; i++) gte_verts += v[i].gte;
    s.world3d = gte_verts >= 2;
    // The sky dome (linked at the deepest ordering-table entry) is drawn
    // affine like on the PS1: its panels were painted for affine mapping,
    // and the dome's vertex depths differ so much inside one panel that
    // perspective-correct texturing pulls the texture into streaks that
    // radiate from the horizon.
    s.persp = s.world3d && !g_dma_backdrop && complete_depth(v, verts);
    // Drawn without depth, a corner behind the camera must not take its
    // (mirrored) true position: the game's own corners for the whole polygon.
    if (!s.persp) {
        bool behind = false;
        for (int i = 0; i < verts; i++) behind |= v[i].precise && !(v[i].w > 0);
        if (behind)
            for (int i = 0; i < verts; i++) {
                v[i].precise = false;
                v[i].fx = v[i].x; v[i].fy = v[i].y; v[i].w = 1.0f;
            }
    }
    primlog_resolved(v, verts, s.persp);
    if (tex) {
        s.uv_u0 = s.uv_v0 = 255; s.uv_u1 = s.uv_v1 = 0;
        for (int i = 0; i < verts; i++) {
            s.uv_u0 = std::min(s.uv_u0, v[i].u); s.uv_u1 = std::max(s.uv_u1, v[i].u);
            s.uv_v0 = std::min(s.uv_v0, v[i].v); s.uv_v1 = std::max(s.uv_v1, v[i].v);
        }
    }
    if (tex && (op & 1)) for (auto& x : v) x.r = x.g = x.b = 0x80;
    auto too_big = [](const RVtx& a, const RVtx& b) {
        return std::abs(a.x - b.x) >= 1024 || std::abs(a.y - b.y) >= 512;
    };
    RVtx t0[3] = {v[0], v[1], v[2]};
    if (!too_big(v[0], v[1]) && !too_big(v[1], v[2]) && !too_big(v[0], v[2])) g_renderer->triangle(t0, s);
    if (quad) {
        RVtx t1[3] = {v[1], v[2], v[3]};
        if (!too_big(v[1], v[2]) && !too_big(v[2], v[3]) && !too_big(v[1], v[3])) g_renderer->triangle(t1, s);
    }
}

void draw_rect() {
    uint32_t op = fifo[0] >> 24;
    bool tex = op & 4;
    int k = 0;
    uint32_t col = fifo[k++] & 0xFFFFFF;
    uint32_t xy = fifo[k++];
    RVtx v = make_vtx(xy, col);
    v.fx = v.x; v.fy = v.y; v.precise = false; v.gte = false;
    uint32_t clut = 0;
    if (tex) {
        uint32_t uv = fifo[k++];
        v.u = uv & 0xFF; v.v = (uv >> 8) & 0xFF;
        clut = uv >> 16;
    }
    int w, h;
    switch ((op >> 3) & 3) {
    case 0: { uint32_t wh = fifo[k++]; w = wh & 0x3FF; h = (wh >> 16) & 0x1FF; break; }
    case 1: w = h = 1; break;
    case 2: w = h = 8; break;
    default: w = h = 16; break;
    }
    RState s = make_state(op, clut, 0, tex);
    if (tex && (op & 1)) v.r = v.g = v.b = 0x80;
    g_renderer->rect(v.x, v.y, w, h, v, s, (texpage >> 12) & 1, (texpage >> 13) & 1);
}

void draw_line() {
    uint32_t op = fifo[0] >> 24;
    bool shaded = op & 0x10;
    RVtx a = make_vtx(fifo[1], fifo[0] & 0xFFFFFF);
    RVtx b = shaded ? make_vtx(fifo[3], fifo[2] & 0xFFFFFF) : make_vtx(fifo[2], fifo[0] & 0xFFFFFF);
    RState s = make_state(op, 0, 0, false);
    s.gouraud = shaded;
    s.world3d = a.gte && b.gte;
    g_renderer->line(a, b, s);
}

uint64_t primlog_frame = ~0ull, primlog_span = 3, cur_frame;
FILE* primlog_file() { static FILE* f = fopen("primlog.txt", "w"); return f; }
void primlog() {
    if (cur_frame < primlog_frame || cur_frame > primlog_frame + primlog_span) return;
    FILE* f = primlog_file();
    uint32_t op = fifo[0] >> 24;
    fprintf(f, "f=%llu list=%u ot=%06x pkt=%06x op=%02x", (unsigned long long)cur_frame, g_dma_list_no, g_dma_ot_entry, g_dma_packet, op);
    int n = cmd_length(fifo[0]);
    for (int i = 1; i < n && i < 13; i++) {
        uint32_t w = fifo[i];
        PgxpVert p = pgxp_lookup_value(w);
        fprintf(f, " %08x%s", w, p.gte ? "*" : "");
    }
    fputc('\n', f);
}

void exec_command() {
    uint32_t w0 = fifo[0];
    uint32_t op = w0 >> 24;
    if ((op >> 5) >= 1 && (op >> 5) <= 3) primlog();
    switch (op >> 5) {
    case 1: draw_polygon(); return;
    case 2: draw_line(); return;
    case 3: draw_rect(); return;
    case 4: {   // VRAM->VRAM
        int sx = fifo[1] & 0x3FF, sy = (fifo[1] >> 16) & 0x1FF;
        int dx = fifo[2] & 0x3FF, dy = (fifo[2] >> 16) & 0x1FF;
        int w = ((fifo[3] - 1) & 0x3FF) + 1, h = (((fifo[3] >> 16) - 1) & 0x1FF) + 1;
        g_renderer->vram_copy(sx, sy, dx, dy, w, h, set_mask, check_mask);
        return;
    }
    case 5: {   // CPU->VRAM
        xfer_x = fifo[1] & 0x3FF; xfer_y = (fifo[1] >> 16) & 0x1FF;
        xfer_w = ((fifo[2] - 1) & 0x3FF) + 1; xfer_h = (((fifo[2] >> 16) - 1) & 0x1FF) + 1;
        xfer.assign((size_t)xfer_w * xfer_h, 0);
        xfer_i = 0;
        mode = VRAM_WRITE;
        return;
    }
    case 6: {   // VRAM->CPU
        int x = fifo[1] & 0x3FF, y = (fifo[1] >> 16) & 0x1FF;
        int w = ((fifo[2] - 1) & 0x3FF) + 1, h = (((fifo[2] >> 16) - 1) & 0x1FF) + 1;
        readback.assign((size_t)w * h + 1, 0);
        g_renderer->vram_read(x, y, w, h, readback.data());
        read_pos = 0;
        mode = VRAM_READ;
        return;
    }
    default: break;
    }
    switch (op) {
    case 0x00: case 0x01: break;          // nop / clear cache
    case 0x02: {                          // fill rectangle (ignores draw area/mask)
        int x = fifo[1] & 0x3F0, y = (fifo[1] >> 16) & 0x1FF;
        int w = ((fifo[2] & 0x3FF) + 0xF) & ~0xF, h = (fifo[2] >> 16) & 0x1FF;
        g_renderer->fill(x, y, w, h, w0 & 0xFFFFFF);
        break;
    }
    case 0x1F: irq_flag = true; irq_raise(IRQ_GPU); break;
    case 0xE1: texpage = w0 & 0x3FFF; break;
    case 0xE2: tw = w0 & 0xFFFFF; break;
    case 0xE3: da_x0 = w0 & 0x3FF; da_y0 = (w0 >> 10) & 0x3FF; break;
    case 0xE4: da_x1 = w0 & 0x3FF; da_y1 = (w0 >> 10) & 0x3FF; break;
    case 0xE5: off_x = sext11(w0); off_y = sext11(w0 >> 11); break;
    case 0xE6: set_mask = w0 & 1; check_mask = w0 & 2; break;
    default: break;
    }
}

void polyline_word(uint32_t w) {
    // pl_stage: alternates color/vertex for shaded lines
    if ((w & 0xF000F000u) == 0x50005000u && pl_stage != 1) { mode = CMD; return; }
    if (pl_shaded && pl_stage == 0) { pl_color = w & 0xFFFFFF; pl_stage = 1; return; }
    RVtx v = make_vtx(w, pl_color);
    RState s = make_state(pl_cmd, 0, 0, false);
    s.gouraud = pl_shaded;
    s.world3d = pl_prev.gte && v.gte;
    g_renderer->line(pl_prev, v, s);
    pl_prev = v;
    pl_stage = 0;
}

}  // namespace

// DD2_PRIMLOG file while the current frame is being logged (renderer notes).
FILE* primlog_now() {
    if (cur_frame < primlog_frame || cur_frame > primlog_frame + primlog_span) return nullptr;
    return primlog_file();
}

void gpu_init() {
    if (const char* e = getenv("DD2_PRIMLOG")) {   // N[,COUNT]: frames N..N+COUNT-1 (default 4)
        primlog_frame = strtoull(e, nullptr, 10);
        if (const char* c = strchr(e, ',')) primlog_span = std::max<uint64_t>(1, strtoull(c + 1, nullptr, 10)) - 1;
    }
    if (!g_renderer) g_renderer = make_soft_renderer();
    mode = CMD;
    fifo_n = need = 0;
}

void gpu_gp0(uint32_t w) {
    if (mode == VRAM_WRITE) {
        for (int k = 0; k < 2 && xfer_i < xfer_w * xfer_h; k++) xfer[xfer_i++] = (uint16_t)(w >> (16 * k));
        if (xfer_i >= xfer_w * xfer_h) {
            // split at VRAM wrap boundaries handled by renderer
            g_renderer->vram_write(xfer_x, xfer_y, xfer_w, xfer_h, xfer.data(), set_mask, check_mask);
            mode = CMD;
        }
        return;
    }
    if (mode == POLYLINE) { polyline_word(w); return; }
    if (fifo_n == 0) {
        need = cmd_length(w);
        if (need < 0) {
            // polyline start: color, v0, [color, v1] ...
            uint32_t op = w >> 24;
            pl_cmd = op;
            pl_shaded = op & 0x10;
            fifo_addr[fifo_n] = g_dma_word_addr;
            fifo[fifo_n++] = w;
            need = 2;
            return;
        }
    }
    fifo_addr[fifo_n] = g_dma_word_addr;
    fifo[fifo_n++] = w;
    if (fifo_n == need) {
        uint32_t op = fifo[0] >> 24;
        if ((op >> 5) == 2 && (op & 8)) {
            pl_color = fifo[0] & 0xFFFFFF;
            pl_prev = make_vtx(fifo[1], pl_color);
            pl_stage = 0;
            mode = POLYLINE;
            fifo_n = 0;
            return;
        }
        fifo_n = 0;
        exec_command();
    }
}

void gpu_gp1(uint32_t w) {
    uint32_t op = (w >> 24) & 0x3F;
    switch (op) {
    case 0x00:
        texpage = 0; tw = 0; da_x0 = da_y0 = da_x1 = da_y1 = 0; off_x = off_y = 0;
        set_mask = check_mask = false; disp_enabled = false; dma_dir = 0; disp_mode = 0;
        disp_x = disp_y = 0; h_start = 0x200; h_end = 0xC00; v_start = 0x10; v_end = 0x100;
        mode = CMD; fifo_n = 0;
        break;
    case 0x01: mode = CMD; fifo_n = 0; break;
    case 0x02: irq_flag = false; break;
    case 0x03: disp_enabled = !(w & 1); break;
    case 0x04: dma_dir = w & 3; break;
    case 0x05: disp_x = w & 0x3FE; disp_y = (w >> 10) & 0x1FF; break;
    case 0x06: h_start = w & 0xFFF; h_end = (w >> 12) & 0xFFF; break;
    case 0x07: v_start = w & 0x3FF; v_end = (w >> 10) & 0x3FF; break;
    case 0x08: disp_mode = w & 0xFF; break;
    case 0x09: tex_disable = w & 1; break;
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        switch (w & 7) {
        case 2: gpuread_latch = tw; break;
        case 3: gpuread_latch = (uint32_t)da_x0 | ((uint32_t)da_y0 << 10); break;
        case 4: gpuread_latch = (uint32_t)da_x1 | ((uint32_t)da_y1 << 10); break;
        case 5: gpuread_latch = ((uint32_t)off_x & 0x7FF) | (((uint32_t)off_y & 0x7FF) << 11); break;
        case 7: gpuread_latch = 2; break;
        default: break;
        }
        break;
    default: break;
    }
}

uint32_t gpu_gpuread() {
    if (mode == VRAM_READ) {
        uint32_t lo = read_pos < readback.size() ? readback[read_pos++] : 0;
        uint32_t hi = read_pos < readback.size() ? readback[read_pos++] : 0;
        if (read_pos + 1 >= readback.size()) mode = CMD;
        return lo | (hi << 16);
    }
    return gpuread_latch;
}

uint32_t gpu_stat() {
    uint32_t s = texpage & 0x7FF;
    s |= ((texpage >> 11) & 1) << 15;
    s |= (uint32_t)set_mask << 11;
    s |= (uint32_t)check_mask << 12;
    s |= 1u << 13;                                  // interlace field (always 1 when not interlaced)
    s |= ((disp_mode >> 6) & 1) << 16;              // horizontal res 2 (368)
    s |= (disp_mode & 0x3F) << 17;                  // hres1, vres, video mode, depth, interlace
    s |= (uint32_t)(!disp_enabled) << 23;
    s |= (uint32_t)irq_flag << 24;
    s |= 1u << 26;                                  // ready to receive command
    s |= (uint32_t)(mode == VRAM_READ) << 27;       // ready to send VRAM
    s |= 1u << 28;                                  // ready to receive DMA block
    s |= dma_dir << 29;
    bool dreq = false;
    switch (dma_dir) {
    case 1: dreq = true; break;
    case 2: dreq = true; break;
    case 3: dreq = mode == VRAM_READ; break;
    }
    s |= (uint32_t)dreq << 25;
    // bit 31: even/odd line in interlace, toggles each field; approximate by frame
    if (odd_field && !((disp_mode >> 5) & 1)) s |= 1u << 31;
    if ((disp_mode >> 5) & 1) s |= (uint32_t)odd_field << 31;
    return s;
}

uint32_t gpu_read(uint32_t off) { return off == 0 ? gpu_gpuread() : gpu_stat(); }
void gpu_write(uint32_t off, uint32_t v) { if (off == 0) gpu_gp0(v); else gpu_gp1(v); }

void gpu_list_end() { g_renderer->list_end(); }

void gpu_vblank() {
    odd_field = !odd_field;
    DisplayInfo d;
    d.x = disp_x;
    d.y = disp_y;
    static const uint32_t hres[4] = {256, 320, 512, 640};
    d.w = (disp_mode & 0x40) ? 368 : hres[disp_mode & 3];
    bool interlace = (disp_mode >> 5) & 1;
    uint32_t lines = v_end > v_start ? v_end - v_start : 240;
    d.h = std::min<uint32_t>(lines, 256) * (((disp_mode >> 2) & 1) && interlace ? 2 : 1);
    d.depth24 = (disp_mode >> 4) & 1;
    d.enabled = disp_enabled;
    d.interlaced = interlace;
    extern DisplayInfo g_last_display;
    g_last_display = d;
    g_renderer->present(d);
    pgxp_new_frame();
    cur_frame++;
}
