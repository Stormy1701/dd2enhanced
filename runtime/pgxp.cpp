#include "pgxp.h"
#include "rt.h"
#include <algorithm>
#include <cmath>

namespace {
constexpr uint32_t SIZE = 1u << 18;
constexpr uint32_t PROBE = 16;
struct Slot { uint32_t key; uint32_t gen; PgxpVert v; };
Slot table[SIZE];
uint32_t gen = 8;
uint32_t seq;
constexpr uint32_t KEEP = 4;   // frames an entry stays valid (race renders below 60 fps)
double ws_scale = 1.0;

inline uint32_t hash(uint32_t k) {
    k ^= k >> 16; k *= 0x7feb352d; k ^= k >> 15; k *= 0x846ca68b; k ^= k >> 16;
    return k & (SIZE - 1);
}
inline bool live(const Slot& s) { return s.gen + KEEP >= gen; }
}  // namespace

static void store(int16_t x, int16_t y, const PgxpVert& p, uint32_t sq) {
    uint32_t key = (uint16_t)x | ((uint32_t)(uint16_t)y << 16);
    uint32_t h = hash(key);
    Slot* victim = nullptr;
    for (uint32_t i = 0; i < PROBE; i++) {
        Slot& s = table[(h + i) & (SIZE - 1)];
        if (!live(s)) { victim = &s; break; }
        // Same point projected again (static geometry, repeated RTPS): refresh it.
        if (s.key == key && s.v.x == p.x && s.v.y == p.y && s.v.w == p.w) { victim = &s; break; }
        if (!victim || s.v.seq < victim->v.seq) victim = &s;   // else evict the oldest
    }
    victim->key = key;
    victim->gen = gen;
    victim->v = p;
    victim->v.seq = sq;
}

uint32_t pgxp_record(int16_t x, int16_t y, const PgxpVert& p) {
    store(x, y, p, ++seq);
    return seq;
}

void pgxp_record_alias(int16_t x, int16_t y, const PgxpVert& p) {
    PgxpVert a = p;
    a.alias = true;
    store(x, y, a, p.seq);
}

namespace {
constexpr uint32_t PSIZE = 1u << 17, PPROBE = 8;
struct Poly { uint32_t a, b, c, gen; int n; uint32_t xy[4]; PgxpVert v[4]; };
Poly polys[PSIZE];

inline void sort3(uint32_t& a, uint32_t& b, uint32_t& c) {
    if (a > b) std::swap(a, b);
    if (b > c) std::swap(b, c);
    if (a > b) std::swap(a, b);
}
inline uint32_t phash(uint32_t a, uint32_t b, uint32_t c) { return hash(a ^ hash(b ^ hash(c))); }

const Poly* poly_find(uint32_t a, uint32_t b, uint32_t c) {
    sort3(a, b, c);
    uint32_t h = phash(a, b, c);
    const Poly* best = nullptr;
    for (uint32_t i = 0; i < PPROBE; i++) {
        const Poly& p = polys[(h + i) & (PSIZE - 1)];
        if (p.gen + KEEP >= gen && p.a == a && p.b == b && p.c == c &&
            (!best || p.v[p.n - 1].seq > best->v[best->n - 1].seq)) best = &p;
    }
    return best;
}
}  // namespace

uint32_t list_floor;   // projections up to this seq belong to display lists already drawn

int pgxp_shared_pos(uint32_t key, float* x, float* y) {
    // Every projection made for the current display list at this pixel. If
    // they are one point (the same corner projected by two neighbouring
    // objects differs by hundredths of a pixel) that is the position; if they
    // are different points, all polygons take their average, so a corner
    // shared by two polygons always lands in one place.
    uint32_t h = hash(key);
    int n = 0;
    bool same = true;
    float sx = 0, sy = 0, x0 = 0, y0 = 0;
    for (uint32_t i = 0; i < PROBE; i++) {
        const Slot& s = table[(h + i) & (SIZE - 1)];
        if (!live(s) || s.key != key || s.v.seq <= list_floor || !s.v.gte || !s.v.valid || s.v.alias) continue;
        if (!n) { x0 = s.v.x; y0 = s.v.y; }
        else if (std::fabs(s.v.x - x0) > 0.33f || std::fabs(s.v.y - y0) > 0.33f) same = false;
        sx += s.v.x; sy += s.v.y; n++;
    }
    if (!n) return 0;
    if (same) { *x = x0; *y = y0; return 1; }
    *x = sx / n; *y = sy / n;
    return 2;
}

void pgxp_list_done() { list_floor = seq; }

void pgxp_snap(uint32_t key, float* x, float* y) {
    uint32_t h = hash(key), best = ~0u;
    float bx = *x, by = *y;
    for (uint32_t i = 0; i < PROBE; i++) {
        const Slot& s = table[(h + i) & (SIZE - 1)];
        if (!live(s) || s.key != key || s.v.seq <= list_floor || !s.v.gte || !s.v.valid || s.v.alias) continue;
        if (std::fabs(s.v.x - *x) > 0.25f || std::fabs(s.v.y - *y) > 0.25f || s.v.seq >= best) continue;
        best = s.v.seq; bx = s.v.x; by = s.v.y;
    }
    *x = bx; *y = by;
}

static void poly_store(uint32_t a, uint32_t b, uint32_t c, const uint32_t* xy, const PgxpVert* v, int n) {
    if (a == b || b == c || a == c) return;   // degenerate on screen: no use as a key
    sort3(a, b, c);
    uint32_t h = phash(a, b, c);
    Poly* victim = nullptr;
    for (uint32_t i = 0; i < PPROBE; i++) {
        Poly& p = polys[(h + i) & (PSIZE - 1)];
        if (p.gen + KEEP < gen || (p.a == a && p.b == b && p.c == c && p.n <= n)) { victim = &p; break; }
        if (!victim || p.v[p.n - 1].seq < victim->v[victim->n - 1].seq) victim = &p;
    }
    victim->a = a; victim->b = b; victim->c = c; victim->gen = gen; victim->n = n;
    for (int i = 0; i < n; i++) { victim->xy[i] = xy[i]; victim->v[i] = v[i]; }
}

void pgxp_poly_record(const uint32_t* xy, const PgxpVert* v, int n) {
    // keyed by the last three vertices (the ones in SXY0..2)
    poly_store(xy[n - 3], xy[n - 2], xy[n - 1], xy, v, n);
}

void pgxp_poly_record_squeezed(const uint32_t* xy, const PgxpVert* v, int n) {
    static const int quad[4][3] = {{1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}};
    if (n == 3) { poly_store(xy[0], xy[1], xy[2], xy, v, n); return; }
    for (auto& k : quad) poly_store(xy[k[0]], xy[k[1]], xy[k[2]], xy, v, n);
}

int pgxp_poly_lookup(const uint32_t* xy, int n, PgxpVert* out, bool* found) {
    static const int tri[1][3] = {{0, 1, 2}};
    static const int quad[4][3] = {{1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}};
    const int (*combo)[3] = n == 4 ? quad : tri;
    int combos = n == 4 ? 4 : 1, best = 0;
    for (int i = 0; i < n; i++) found[i] = false;
    for (int k = 0; k < combos; k++) {
        const Poly* p = poly_find(xy[combo[k][0]], xy[combo[k][1]], xy[combo[k][2]]);
        if (!p) continue;
        PgxpVert o[4];
        bool f[4];
        int cnt = 0;
        bool used[4] = {};
        for (int i = 0; i < n; i++) {
            f[i] = false;
            // two corners on one pixel are still two projections: use each once
            for (int j = 0; j < p->n; j++)
                if (!used[j] && p->xy[j] == xy[i]) { o[i] = p->v[j]; f[i] = used[j] = true; cnt++; break; }
        }
        if (cnt > best) {
            best = cnt;
            for (int i = 0; i < n; i++) { found[i] = f[i]; if (f[i]) out[i] = o[i]; }
            if (cnt == n) break;
        }
    }
    return best;
}

int pgxp_candidates(uint32_t key, PgxpVert* out, int max) {
    uint32_t h = hash(key);
    int n = 0;
    for (uint32_t i = 0; i < PROBE && n < max; i++) {
        const Slot& s = table[(h + i) & (SIZE - 1)];
        if (live(s) && s.key == key) out[n++] = s.v;
    }
    return n;
}

PgxpVert pgxp_lookup_value(uint32_t key) {
    PgxpVert c[8];
    int n = pgxp_candidates(key, c, 8);
    if (!n) return {};
    int best = 0;
    for (int i = 1; i < n; i++) if (c[i].seq > c[best].seq) best = i;
    return c[best];
}

void pgxp_pick(const PgxpVert* const* cand, const int* n, int verts, int* pick) {
    uint32_t best_cost = ~0u;
    for (int i = 0; i < verts; i++) pick[i] = n[i] ? 0 : -1;
    // Pivot on each candidate of each vertex; the others take their nearest.
    for (int pv = 0; pv < verts; pv++) {
        for (int pc = 0; pc < n[pv]; pc++) {
            uint32_t s0 = cand[pv][pc].seq, lo = s0, hi = s0;
            int sel[4];
            for (int i = 0; i < verts; i++) {
                sel[i] = -1;
                uint32_t bd = ~0u;
                for (int k = 0; k < n[i]; k++) {
                    uint32_t s = cand[i][k].seq, d = s > s0 ? s - s0 : s0 - s;
                    if (d < bd) { bd = d; sel[i] = k; }
                }
                if (sel[i] >= 0) {
                    uint32_t s = cand[i][sel[i]].seq;
                    if (s < lo) lo = s;
                    if (s > hi) hi = s;
                }
            }
            if (hi - lo < best_cost) {
                best_cost = hi - lo;
                for (int i = 0; i < verts; i++) pick[i] = sel[i];
            }
        }
    }
}

namespace {
// One slot per word of main RAM and of the extension-RAM packet arenas
// (direct-mapped: a hash table lost entries to collisions).
struct ASlot { uint32_t value, gen; PgxpVert v; };
constexpr uint32_t MAIN_WORDS = 0x200000 / 4, PRIM_LO = EXT_PRIM & 0xFFFFFF, PRIM_WORDS = 2 * EXT_PRIM_SIZE / 4;
ASlot* atable = new ASlot[MAIN_WORDS + PRIM_WORDS]();
inline ASlot* aslot(uint32_t addr) {
    uint32_t a = addr & 0xFFFFFC;
    if (a < 0x800000) return &atable[(a & 0x1FFFFC) >> 2];
    if (a >= PRIM_LO && a < PRIM_LO + 4 * PRIM_WORDS) return &atable[MAIN_WORDS + ((a - PRIM_LO) >> 2)];
    return nullptr;
}
}  // namespace

void pgxp_addr_store(uint32_t addr, uint32_t value, const PgxpVert& v) {
    if (ASlot* s = aslot(addr)) { s->value = value; s->gen = gen; s->v = v; }
}

bool pgxp_addr_lookup(uint32_t addr, uint32_t value, PgxpVert* out) {
    if (!addr) return false;
    const ASlot* s = aslot(addr);
    if (!s || s->value != value || s->gen + KEEP < gen || !s->v.gte) return false;
    *out = s->v;
    return true;
}

void pgxp_new_frame() {
    // Entries stay valid for KEEP frames: display lists built before a
    // VBlank are often drawn after it.
    gen++;
}

double pgxp_ws_scale() { return ws_scale; }
void pgxp_set_ws_scale(double s) { ws_scale = s; }
