// GPU linked-list DMA, with depth re-sorting of the far ordering-table range.
//
// With extended GTE depth (g_gte_far) every point deeper than FAR_Z0 gets an
// SZ squeezed into FAR_Z0..32767, so the game's ordering table (OTZ = SZ / 4
// in a race, plus per-object offsets) has only ~2048 entries for everything
// from 24576 units to the far end of the track: at 100000 units one entry
// spans ~400 units, a whole car, and far cars, road and scenery draw in
// arbitrary order.
//
// Every AVSZ3/AVSZ4 the game runs while extended depth is on is recorded
// with the OTZ it would have produced from the true depths, keyed by the
// polygon's three screen vertices. The list walk gathers the packets linked
// into the far range and replays them sorted by that true OTZ plus the offset
// the game added to its own (entry index - squeezed OTZ): the order the game
// would have drawn with a long enough table. Packets without a record
// (sprites, lines) keep their place after the packet drawn before them.
#include "rt.h"
#include "pgxp.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

extern bool g_gte_far;
double gte_ot_scale();
double gte_far_z0();

namespace {
// GPU packets link with 24-bit addresses: main RAM (mirrored every 2MB) or,
// for the enlarged primitive arenas, extension RAM at 0x800000..0xFFFFFF.
inline uint32_t ram_r32(uint32_t a) {
    uint32_t v;
    a &= 0xFFFFFC;
    if (a >= EXT_RAM_BASE) memcpy(&v, g_ext_ram + (a - EXT_RAM_BASE), 4);
    else memcpy(&v, g_ram + (a & 0x1FFFFC), 4);
    return v;
}
inline bool ext_packet(uint32_t a) {
    a &= 0xFFFFFC;
    return a >= (EXT_PRIM & 0xFFFFFF) && a < ((EXT_PRIM + 2 * EXT_PRIM_SIZE) & 0xFFFFFF);
}

// ---- true-depth records ----------------------------------------------------
constexpr uint32_t REC_SIZE = 1u << 16, REC_PROBE = 8;
struct Rec { uint32_t a, b, c, gen; uint16_t otz; float otz_true; };
Rec recs[REC_SIZE];
uint32_t rec_gen = 2;

inline void sort3(uint32_t& a, uint32_t& b, uint32_t& c) {
    if (a > b) std::swap(a, b);
    if (b > c) std::swap(b, c);
    if (a > b) std::swap(a, b);
}
inline uint32_t rec_hash(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u ^ c * 0xC2B2AE3Du;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h & (REC_SIZE - 1);
}
inline bool rec_live(const Rec& r) { return r.gen + 1 >= rec_gen; }   // this list and the one before

const Rec* rec_find(uint32_t a, uint32_t b, uint32_t c) {
    sort3(a, b, c);
    uint32_t h = rec_hash(a, b, c);
    const Rec* best = nullptr;
    for (uint32_t i = 0; i < REC_PROBE; i++) {
        const Rec& r = recs[(h + i) & (REC_SIZE - 1)];
        if (rec_live(r) && r.a == a && r.b == b && r.c == c && (!best || r.gen > best->gen)) best = &r;
    }
    return best;
}

// ---- list walk ---------------------------------------------------------------
struct OtRange { uint32_t lo = 1, hi = 0; };   // RAM byte addresses of entries 0..n-1
OtRange ot_ranges[4];
int ot_next;

struct Pkt { uint32_t addr, n, entry; bool backdrop; };
struct Group { double key; uint32_t first, count; };
std::vector<Pkt> pkts;
std::vector<Group> groups;
uint32_t pending_state;   // state-only packets waiting for the next drawing packet
double last_key;

bool ot_index(uint32_t entry, uint32_t* idx, bool* deepest = nullptr) {
    for (auto& r : ot_ranges)
        if (entry >= r.lo && entry <= r.hi) {
            *idx = (entry - r.lo) / 4;
            if (deepest) *deepest = entry == r.hi;
            return true;
        }
    return false;
}

void send(const Pkt& p) {
    g_dma_ot_entry = p.entry;
    g_dma_backdrop = p.backdrop;
    g_dma_packet = p.addr;
    for (uint32_t i = 0; i < p.n; i++) { g_dma_word_addr = p.addr + 4 + 4 * i; gpu_gp0(ram_r32(g_dma_word_addr)); }
    g_dma_word_addr = 0;
}

// First polygon command of a packet: vertex XY words. Returns the vertex
// count, 0 if the packet draws something else first, -1 if it only sets state.
int packet_poly(const Pkt& p, uint32_t* xy) {
    uint32_t i = 0;
    while (i < p.n) {
        uint32_t w = ram_r32(p.addr + 4 + 4 * i), op = w >> 24;
        if (op >= 0x20 && op < 0x40) {
            bool quad = op & 8, shaded = op & 0x10, tex = op & 4;
            int verts = quad ? 4 : 3;
            uint32_t k = i + 1;
            for (int v = 0; v < verts; v++) {
                if (shaded && v > 0) k++;
                if (k >= p.n) return 0;
                xy[v] = ram_r32(p.addr + 4 + 4 * k++);
                if (tex) k++;
            }
            return verts;
        }
        if (op == 0 || (op >= 0xE1 && op <= 0xE6)) { i++; continue; }
        return 0;
    }
    return -1;
}

// Sort key (true OTZ units) of a drawing packet, or NAN when unknown.
double packet_key(const Pkt& p, uint32_t idx, int verts, const uint32_t* xy) {
    if (verts < 3) return NAN;
    const Rec* r = nullptr;
    if (verts == 3) {
        r = rec_find(xy[0], xy[1], xy[2]);
    } else {
        // AVSZ4 sees only the last three projected vertices in SXY.
        static const int combo[4][3] = {{1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}};
        for (auto& c : combo) {
            const Rec* x = rec_find(xy[c[0]], xy[c[1]], xy[c[2]]);
            if (x && (!r || x->gen > r->gen)) r = x;
        }
    }
    if (!r) return NAN;
    double bias = (double)idx - r->otz;
    if (std::fabs(bias) > 4096) return NAN;   // not this polygon's OTZ
    return r->otz_true + bias;
}

void flush() {
    if (pkts.empty()) return;
    // State packets with no drawing packet after them stay at the end.
    if (pending_state) groups.push_back({-1e300, (uint32_t)pkts.size() - pending_state, pending_state});
    std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.key > b.key; });
    for (const Group& g : groups)
        for (uint32_t i = 0; i < g.count; i++) send(pkts[g.first + i]);
    pkts.clear();
    groups.clear();
    pending_state = 0;
}
}  // namespace

void ot_depth_record(const uint32_t* xy, uint16_t otz, double otz_true) {
    uint32_t a = xy[0], b = xy[1], c = xy[2];
    sort3(a, b, c);
    uint32_t h = rec_hash(a, b, c);
    Rec* victim = nullptr;
    for (uint32_t i = 0; i < REC_PROBE; i++) {
        Rec& r = recs[(h + i) & (REC_SIZE - 1)];
        if (!rec_live(r) || (r.a == a && r.b == b && r.c == c && r.gen == rec_gen)) { victim = &r; break; }
        if (!victim || r.gen < victim->gen) victim = &r;
    }
    *victim = {a, b, c, rec_gen, otz, (float)otz_true};
}

void ot_cleared(uint32_t top, uint32_t n) {
    if (!n) return;
    OtRange r;
    r.hi = top;
    r.lo = top - 4 * (n - 1);
    for (auto& o : ot_ranges)
        if (o.lo == r.lo && o.hi == r.hi) return;   // already known
    // A table cleared over an older one replaces it. The menus' 1024-entry
    // table starts where a race's 8192-entry one does: left registered, its
    // last entry (index 1023) still counted as a deepest entry, and every
    // race polygon linked there was taken for the sky (dropped behind the HD
    // sky: road and wall quads some way ahead of the car blinked out).
    for (auto& o : ot_ranges)
        if (o.lo <= r.hi && r.lo <= o.hi) o = OtRange{};
    ot_ranges[ot_next] = r;
    ot_next = (ot_next + 1) & 3;
}

void gpu_dma_list(uint32_t addr) {
    double scale = g_gte_far ? gte_ot_scale() : 0.0;
    uint32_t far_idx = scale > 0 ? (uint32_t)std::ceil(gte_far_z0() * scale) : ~0u;
    uint32_t guard = 0, entry = 0, idx = 0;
    bool in_far = false, any_far = false, any_ot = false, backdrop = false;
    g_dma_backdrop = false;
    last_key = 1e300;
    for (;;) {
        uint32_t hdr = ram_r32(addr);
        uint32_t n = hdr >> 24;
        if (n == 0) {
            entry = addr;
            bool deepest = false;
            bool in_ot = ot_index(entry, &idx, &deepest);
            any_ot |= in_ot;
            in_far = in_ot && idx >= far_idx;
            if (!in_far) flush(); else any_far = true;
            g_dma_ot_entry = entry;
            backdrop = in_ot && deepest;
            g_dma_backdrop = backdrop;
        } else if (in_far) {
            Pkt p{addr, n, entry, backdrop};
            uint32_t xy[4];
            int verts = packet_poly(p, xy);
            pkts.push_back(p);
            if (verts < 0) {
                pending_state++;
            } else {
                double key = packet_key(p, idx, verts, xy);
                if (std::isnan(key)) key = last_key;   // keep its place behind the previous packet
                last_key = key;
                groups.push_back({key, (uint32_t)pkts.size() - 1 - pending_state, pending_state + 1});
                pending_state = 0;
            }
        } else {
            g_dma_packet = addr;
            for (uint32_t i = 0; i < n; i++) { g_dma_word_addr = addr + 4 + 4 * i; gpu_gp0(ram_r32(g_dma_word_addr)); }
            g_dma_word_addr = 0;
        }
        // The DMA ends a list at a link with bit 23 set (0xFFFFFF); links
        // into the extension-RAM arenas have it set too and continue.
        uint32_t next = hdr & 0xFFFFFF;
        if (((next & 0x800000) && !ext_packet(next)) || ++guard > 0x100000) break;
        addr = next & 0xFFFFFC;
    }
    flush();
    g_dma_packet = 0;
    g_dma_backdrop = false;
    if (any_far) rec_gen++;   // records live for this list and the next
    if (any_ot) pgxp_list_done();
}
