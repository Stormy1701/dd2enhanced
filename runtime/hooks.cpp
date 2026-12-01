// Game-specific enhancement hooks (registered in recomp/recomp.py).
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gameplay.h"
#include "pgxp.h"
#include "rt.h"

namespace {
constexpr uint32_t PLANE_H_A = 0x80079A9C;   // horizontal frustum normal (cos-like, s16)
constexpr uint32_t PLANE_H_B = 0x80079AA0;   // horizontal frustum normal (sin-like, s16)
constexpr uint32_t CLIP_FAR = 0x800798D4;    // object far clip distance (s32)

int16_t rd16s(uint32_t a) { return (int16_t)mem_r16(a); }
}  // namespace

extern "C" void hook_frustum_setup(CPU* c, RecompFunc orig) {
    orig(c);
    double ws = pgxp_ws_scale();
    if (ws >= 1.0) return;
    // The GTE squeezes X by `ws`, so the visible horizontal half-angle grows:
    // tan' = tan / ws. Rebuild the plane normal (A, B) with |A|^2+|B|^2 = 4096^2.
    int16_t a = rd16s(PLANE_H_A), b = rd16s(PLANE_H_B);
    if (a == 0) return;
    double t = std::fabs((double)b / (double)a) / ws;
    double na = 4096.0 / std::sqrt(1.0 + t * t), nb = na * t;
    mem_w16(PLANE_H_A, (uint32_t)(int16_t)std::lround(a < 0 ? -na : na));
    mem_w16(PLANE_H_B, (uint32_t)(int16_t)std::lround(b < 0 ? -nb : nb));
    LOG(LOG_GPU, "frustum widened: (%d,%d) -> (%d,%d)", a, b, rd16s(PLANE_H_A), rd16s(PLANE_H_B));
}

int32_t g_orig_far = 32768;   // far clip the game asked for (before enhancement)

extern "C" void hook_set_clip_range(CPU* c, RecompFunc orig) {
    g_orig_far = (int32_t)c->r[5];
    double k = g_cfg.full_track ? 1e6 : g_cfg.draw_distance;   // full track: no far clip
    if (k > 1.0) {
        int64_t far_ = (int32_t)c->r[5];
        c->r[5] = (uint32_t)(int32_t)std::min<int64_t>((int64_t)(far_ * k), 0x3FFFFFFF);
    }
    orig(c);
    LOG(LOG_GPU, "clip range near=%d far=%d", (int32_t)mem_r32(0x800798D0), (int32_t)mem_r32(CLIP_FAR));
}

// ---------------------------------------------------------------------------
// Full-track drawing.
//
// Race tracks are split into zones (28 on Pine Hills), kept LZ-compressed in
// RAM. The game decompresses at most 14 of them into fixed 16KB slots around
// the player, 1KB per frame, and only draws those: distant track pops in as
// you drive. With `full_track` every zone is decompressed into extension RAM
// at race start and drawn every frame; the game's own streamer is bypassed.
// Arenas (track type >= 8) are always fully resident and are left alone.
namespace {
constexpr uint32_t ZONE_TABLE_PP = 0x80079A50;   // -> pointer to the compressed zone table
constexpr uint32_t TRACK_TYPE = 0x80079BE4;
constexpr uint32_t FN_DECOMPRESS = 0x80050BA0;   // (stream*) incremental LZ decode
constexpr uint32_t FN_OBJ_INIT = 0x8005AEC0;     // (obj, model)
constexpr uint32_t FN_OBJ_EVICT = 0x8005AF24;    // (obj, lod) free a cached model
constexpr uint32_t FN_OBJ_PLACE = 0x8004F5EC;    // (0, pos) object translation
constexpr uint32_t FN_OBJ_DRAW = 0x80024FBC;     // (obj, centre) cull, LOD and draw
constexpr uint32_t FN_SET_ROT = 0x800633AC, FN_SET_TRANS = 0x800633DC, FN_DRAW_DONE = 0x8001E220;
constexpr uint32_t VIEW_ROT = 0x8006F7C4, VIEW_TRANS = 0x8006F7A4;
constexpr uint32_t OBJ_SIZE = 28, MAX_OBJS = 32;

struct Zone { uint32_t objs, pos, centre; int count; };
std::vector<Zone> zones;
bool zones_active;
uint32_t ext_next = EXT_ZONES;

uint32_t ext_alloc(uint32_t n) {
    uint32_t a = ext_next;
    ext_next += (n + 15) & ~15u;
    if (ext_next > EXT_ZONES_END) return 0;
    memset(g_ext_ram + (a - 0x80000000u - EXT_RAM_BASE), 0, n);
    return a;
}

uint32_t call(CPU* c, uint32_t fn, uint32_t a0 = 0, uint32_t a1 = 0) {
    c->r[4] = a0;
    c->r[5] = a1;
    rt_call(c, fn);
    return c->r[2];
}

bool load_all_zones(CPU* c) {
    zones.clear();
    ext_next = EXT_ZONES;
    uint32_t table = mem_r32(mem_r32(ZONE_TABLE_PP));
    uint32_t first = mem_r32(table);
    if ((table >> 24) != 0x80 || first < 4 || first > 4 * 256 || (first & 3)) return false;
    int nz = (int)(first / 4);
    uint32_t stream = ext_alloc(16);
    for (int z = 0; z < nz; z++) {
        uint32_t src = table + mem_r32(table + 4 * z);
        uint32_t size = mem_r32(src);
        if (size == 0 || size > 0x40000) return false;
        uint32_t buf = ext_alloc(size + 16);
        Zone zn{ext_alloc(MAX_OBJS * OBJ_SIZE), ext_alloc(MAX_OBJS * 16), ext_alloc(MAX_OBJS * 8), 0};
        if (!buf || !zn.centre) return false;
        // Decode with the game's own decompressor, 16KB per call.
        mem_w32(stream + 0, src);
        mem_w32(stream + 4, buf);
        mem_w32(stream + 8, 0);
        mem_w16(stream + 14, 0);
        for (int guard = 0; (int16_t)mem_r16(stream + 14) != -1; guard++) {
            if (guard > 64) return false;
            mem_w16(stream + 12, 0x4000);
            call(c, FN_DECOMPRESS, stream);
        }
        // Parse the zone (same as the game's slot parser at 0x80025454).
        int n = (int32_t)mem_r32(buf);
        if (n < 0 || n > (int)MAX_OBJS) return false;
        zn.count = n;
        for (int i = 0; i < n; i++) {
            uint32_t rec = buf + 4 + 16 * i;
            uint32_t model = buf + mem_r32(rec);
            call(c, FN_OBJ_INIT, zn.objs + OBJ_SIZE * i, model);
            bool absolute = mem_r8(model + 4) & 0x80;
            for (int k = 0; k < 3; k++) {
                uint32_t v = mem_r32(rec + 4 + 4 * k);
                mem_w32(zn.pos + 16 * i + 4 * k, absolute ? v : (v & 0xFFFF8000u) + 0x4000);
                mem_w16(zn.centre + 8 * i + 2 * k, absolute ? 0 : (uint32_t)(int16_t)((v & 0x7FFF) - 0x4000));
            }
        }
        zones.push_back(zn);
    }
    rt_log(0, "full track: %d zones resident (%u KB extension RAM)", nz, (ext_next - EXT_ZONES) / 1024);
    return true;
}

void evict_all_zones(CPU* c) {
    for (const Zone& z : zones)
        for (int i = 0; i < z.count; i++) {
            call(c, FN_OBJ_EVICT, z.objs + OBJ_SIZE * i, 1);
            call(c, FN_OBJ_EVICT, z.objs + OBJ_SIZE * i, 2);
        }
    zones.clear();
}
}  // namespace

bool g_in_race;

// 0x80026098: race-start zone setup.
extern "C" void hook_zones_start(CPU* c, RecompFunc orig) {
    orig(c);
    g_in_race = true;
    gameplay_race_start();
    extern bool g_gte_far;
    g_gte_far = false;
    zones_active = false;   // a new heap: cached models of a previous race are gone
    zones.clear();
    if (!g_cfg.full_track || (int32_t)mem_r32(TRACK_TYPE) >= 8) return;
    uint32_t ra = c->r[31];
    zones_active = load_all_zones(c);
    extern bool g_gte_far;
    g_gte_far = zones_active;
    if (!zones_active) {
        rt_log(0, "full track: zone table not recognised, using the game's streaming");
        zones.clear();
    }
    c->r[31] = ra;
}

// 0x80026164: unload every zone (race end).
extern "C" void hook_zones_unload_all(CPU* c, RecompFunc orig) {
    if (g_in_race) gameplay_race_end();
    g_in_race = false;
    if (zones_active) {
        uint32_t ra = c->r[31];
        evict_all_zones(c);
        zones_active = false;
        extern bool g_gte_far;
        g_gte_far = false;
        c->r[31] = ra;
    }
    orig(c);
}

// 0x80025908: per-frame zone streaming. Kept running: the zones the game
// itself would have loaded are drawn at their normal CPU cost (below).
extern "C" void hook_zones_update(CPU* c, RecompFunc orig) { orig(c); }

// 0x8005B2F8(size): malloc the two arenas GPU packets are built in (race:
// 2 x 256KB) and set up the first one's free list. Drawing the whole track
// needs far more: once an arena is full the game silently drops every
// object drawn after that, which are the zones around the car (holes in the
// nearby scenery, and the backdrop showing through). With full_track the
// arenas live in extension RAM at 4x the size; the GPU DMA walker follows
// packet links there (otsort.cpp).
extern "C" void hook_prim_arena_init(CPU* c, RecompFunc orig) {
    uint32_t size = c->r[4];
    if (!g_cfg.full_track || size != 0x40000) { orig(c); return; }
    uint32_t gp = c->r[28];
    uint32_t a = EXT_PRIM, b = EXT_PRIM + EXT_PRIM_SIZE;
    size = EXT_PRIM_SIZE;
    memset(g_ext_ram + (a - 0x80000000u - EXT_RAM_BASE), 0, 2 * EXT_PRIM_SIZE);
    // Same stores as the original body.
    mem_w32(gp + 2668, a);
    mem_w32(0x80079B94, b);
    mem_w32(0x80079A98, b);
    mem_w32(gp + 2416, a);
    mem_w32(a, 0);
    mem_w32(gp + 2448, 0);
    mem_w32(gp + 2640, size >> 3);
    mem_w32(gp + 2096, size);
    mem_w32(a + 4, size >> 3);
    c->r[2] = size >> 3;
    rt_log(0, "primitive arenas: 2 x %u KB in extension RAM", size / 1024);
}

namespace {
constexpr uint32_t SLOT_ZONE = 0x8008011C;   // s32 zone id per streaming slot (14), -1 free
bool zone_streamed(int z) {
    for (int s = 0; s < 14; s++)
        if ((int32_t)mem_r32(SLOT_ZONE + 4 * s) == z) return true;
    return false;
}
}  // namespace

// 0x80024E90: cull-and-draw for cars and other moving objects; the caller
// leaves the object's view position at 0x80089304. Objects the original far
// clip would have rejected are drawn with emulated time held (see below).
//
// Cars: each car has two objects at 0x8007EE38 + car * 56, the far model
// first and the full-detail one 28 bytes later; the car draw (0x8001D234)
// picks the full one only nearer than 5000 units. With full_detail_cars the
// far object is swapped for the full one here (drawn with emulated time
// held, so the game keeps its frame timing).
namespace {
constexpr uint32_t CAR_OBJS = 0x8007EE38, CAR_OBJ_STRIDE = 56, CAR_OBJ_NEAR = 28;

// The player's car is different: its first object already holds the
// player's own full model (own body and paint), and the second slot holds the
// shared opponent model. Only a far model shared by several cars (the
// opponents' far LOD) is swapped.
bool shared_far_model(uint32_t model) {
    int n = 0;
    for (int i = 0; i < 20; i++)
        if (mem_r32(CAR_OBJS + i * CAR_OBJ_STRIDE + 4) == model && ++n >= 3) return true;
    return false;
}
}  // namespace

extern "C" void hook_object_draw(CPU* c, RecompFunc orig) {
    bool upgraded = false;
    uint32_t obj = c->r[4];
    if (g_cfg.full_detail_cars && g_in_race && obj >= CAR_OBJS && obj < CAR_OBJS + 20 * CAR_OBJ_STRIDE &&
        (obj - CAR_OBJS) % CAR_OBJ_STRIDE == 0) {
        uint32_t model = mem_r32(obj + CAR_OBJ_NEAR + 4);
        if ((model >> 24) == 0x80 && model != mem_r32(obj + 4) && shared_far_model(mem_r32(obj + 4))) {
            c->r[4] = obj + CAR_OBJ_NEAR;
            upgraded = true;
        }
    }
    int32_t z = (int32_t)mem_r32(0x8008930C);
    int32_t r = (int32_t)mem_r16(mem_r32(c->r[4] + 4));
    if (z - r <= g_orig_far && !upgraded) { orig(c); return; }
    uint64_t cyc = c->cycles, next = c->next_event;
    c->next_event = ~0ull;
    orig(c);
    c->cycles = cyc;
    c->next_event = next;
}

// 0x800248A0: race position markers ("1ST" / "2ND" / "3RD" sprites above the
// three leading opponents). For each car ranked 1-3 (s16 at 0x8009568E + car
// * 20), not the player's, whose last cull-and-draw found it visible (flag at
// 0x8009129C + car * 648), the game projects the car position (0x80091244)
// minus the camera (0x80071770) with RTPS (camera rotation 0x8007175C,
// translation = the marker's lift above the car, 0x800105DC), and if SZ is in
// 257..32767 places the rank's POLY_FT4 (0x80079F64 + (rank-1) * 80 + list *
// 40) over SXY and links it at OT entry SZ / 4.
//
// The offset is taken from the low 16 bits of each coordinate, which the PS1
// game could afford because its far clip never let it draw a car further
// away. With the far clip raised (full_track / draw_distance) a visible car
// can be 32768+ units away: the offset wraps and the marker lands on some
// unrelated spot of the screen instead of over its car. Those cars are hidden
// from the original routine and projected here from the full 32-bit offset
// (the rotated offset goes into the GTE translation, so extended depth and
// the widescreen projection apply as for the car itself). So are markers past
// the extended-depth start: their true depth is recorded for the far-range
// re-sort (otsort.cpp), or they would be drawn over nearer hills and walls.
void ot_depth_record(const uint32_t* xy, uint16_t otz, double otz_true);   // otsort.cpp
double gte_ot_scale();
double gte_far_z0();
extern bool g_gte_far;

namespace {
constexpr uint32_t MK_RANK = 0x8009568E, MK_RANK_STRIDE = 20;
constexpr uint32_t MK_POS = 0x80091244, MK_VIS = 0x8009129C, MK_CAR_STRIDE = 648;
constexpr uint32_t MK_CAM = 0x80071770, MK_ROT = 0x8007175C, MK_LIFT = 0x800105DC;
constexpr uint32_t MK_PKTS = 0x80079F64, MK_PLAYER = 0x80079164, MK_LIST = 0x80079924, MK_OTREF = 0x80079B60;

bool markers_enabled(CPU* c) {
    if ((int32_t)mem_r32(c->r[28] + 2460) > 0 || mem_r32(0x80079864) == 1) return false;
    int32_t mode = (int32_t)mem_r32(0x80079BE4);
    return mode < 8 && mem_r32(0x8006F774 + 4 * (uint32_t)mode) != 1;
}

// Camera-space position of a marker: rotation * offset + lift (what RTPS sums).
void marker_view(const int64_t d[3], int64_t p[3]) {
    int16_t r[9];
    for (int i = 0; i < 9; i++) r[i] = (int16_t)mem_r16(MK_ROT + 2 * i);
    for (int i = 0; i < 3; i++) {
        int64_t m = ((int64_t)(int32_t)mem_r32(MK_LIFT + 4 * i) << 12) + r[3 * i] * d[0] + r[3 * i + 1] * d[1] +
                    r[3 * i + 2] * d[2];
        p[i] = std::clamp<int64_t>(m >> 12, INT32_MIN, INT32_MAX);
    }
}

void place_marker(CPU* c, int rank, const int64_t p[3]) {
    for (int i = 0; i < 5; i++) gte_ctc2(c, i, mem_r32(MK_ROT + 4 * i));
    for (int i = 0; i < 3; i++) gte_ctc2(c, 5 + i, (uint32_t)(int32_t)p[i]);
    gte_mtc2(c, 0, 0);
    gte_mtc2(c, 1, 0);
    gte_cmd(c, 0x0180001);                                   // RTPS of V0 = 0: the translation itself
    uint32_t sxy = gte_mfc2(c, 14), sz = gte_mfc2(c, 19);
    for (int i = 0; i < 3; i++) gte_ctc2(c, 5 + i, mem_r32(MK_LIFT + 4 * i));   // as the game leaves it
    if (sz - 257 >= 32511) return;
    int x = (int16_t)(sxy & 0xFFFF), y = (int16_t)(sxy >> 16);
    uint32_t pkt = MK_PKTS + (uint32_t)(rank - 1) * 80 + mem_r32(MK_LIST) * 40;
    mem_w8(pkt + 4, 0x40); mem_w8(pkt + 5, 0x40); mem_w8(pkt + 6, 0x40);
    mem_w16(pkt + 8, x - 16);  mem_w16(pkt + 10, y - 35);
    mem_w16(pkt + 16, x + 15); mem_w16(pkt + 18, y - 35);
    mem_w16(pkt + 24, x - 16); mem_w16(pkt + 26, y - 10);
    mem_w16(pkt + 32, x + 15); mem_w16(pkt + 34, y - 10);
    uint32_t slot = mem_r32(mem_r32(MK_OTREF) + 112) + (sz >> 2) * 4;
    mem_w32(pkt, (mem_r32(pkt) & 0xFF000000u) | (mem_r32(slot) & 0xFFFFFFu));
    mem_w32(slot, (mem_r32(slot) & 0xFF000000u) | (pkt & 0xFFFFFFu));
    if (g_gte_far && (double)p[2] > gte_far_z0()) {
        uint32_t xy[3];
        for (int i = 0; i < 3; i++) xy[i] = mem_r32(pkt + 8 + 8 * i);
        ot_depth_record(xy, (uint16_t)(sz >> 2), (double)p[2] * gte_ot_scale());
    }
}
}  // namespace

extern "C" void hook_race_markers(CPU* c, RecompFunc orig) {
    struct Own { int car, rank; int64_t p[3]; };
    Own own[20];
    int n = 0;
    if (markers_enabled(c)) {
        uint32_t player = mem_r32(MK_PLAYER);
        for (int car = 0; car < 20; car++) {
            int rank = (int)mem_r16(MK_RANK + car * MK_RANK_STRIDE);
            uint32_t base = (uint32_t)car * MK_CAR_STRIDE;
            if (rank < 1 || rank > 3 || (uint32_t)car == player || mem_r32(MK_VIS + base) != 1) continue;
            int64_t d[3];
            bool wraps = false;
            for (int i = 0; i < 3; i++) {
                d[i] = (int32_t)(mem_r32(MK_POS + base + 4 * i) - mem_r32(MK_CAM + 4 * i));
                wraps |= d[i] != (int16_t)d[i];
            }
            Own o{car, rank, {}};
            marker_view(d, o.p);
            if (!wraps && !(g_gte_far && (double)o.p[2] > gte_far_z0())) continue;
            own[n++] = o;
            mem_w32(MK_VIS + base, 0);   // skipped by the original routine
        }
    }
    orig(c);
    for (int i = 0; i < n; i++) {
        mem_w32(MK_VIS + (uint32_t)own[i].car * MK_CAR_STRIDE, 1);
        place_marker(c, own[i].rank, own[i].p);
    }
}

// 0x8002E61C (particle): one world sprite of the 100 particle slots (176
// bytes from 0x8009741C, called by 0x8002E3EC): tyre smoke, dust, sparks.
// The original subtracts the camera (0x80071770) from the particle's
// position (+80/+84/+88) in 16 bits, projects that with RTPS (rotation and
// translation as the caller left them), drops it on any FLAG error of mask
// 0x01C66000, takes half-size = (s32 at +120) / SZ (dropped when >= 80) and
// writes a square POLY_FT4 (a0 + list * 40) around SXY, links it at OT entry
// SZ / 4 and fogs its colour with DPCS (+4 -> RGB2).
//
// Replaced, for the reasons the race markers are (hook_race_markers): with
// the far clip raised a particle 32768+ units away wraps and appears at an
// unrelated spot, often in front of nearer walls; past the extended-depth
// start its size came from the squeezed SZ (too big) and it had no true depth
// for the far-range re-sort. Its half-width is also squeezed by the
// widescreen factor like the GTE squeezes X, so puffs stay round.
extern "C" void hook_particle_draw(CPU* c, RecompFunc) {
    constexpr uint32_t CAM = 0x80071770, LIST = 0x80079924, OTREF = 0x80079B60;
    uint32_t a = c->r[4];
    int64_t d[3];
    for (int i = 0; i < 3; i++) d[i] = (int32_t)(mem_r32(a + 80 + 4 * i) - mem_r32(CAM + 4 * i));
    // rotation * offset + translation, as RTPS sums it, without the 16-bit wrap
    int16_t r[9];
    for (int i = 0; i < 5; i++) {
        uint32_t w = gte_cfc2(c, i);
        r[2 * i] = (int16_t)(w & 0xFFFF);
        if (i < 4) r[2 * i + 1] = (int16_t)(w >> 16);
    }
    int32_t tr[3];
    int64_t p[3];
    for (int i = 0; i < 3; i++) {
        tr[i] = (int32_t)gte_cfc2(c, 5 + i);
        int64_t m = ((int64_t)tr[i] << 12) + r[3 * i] * d[0] + r[3 * i + 1] * d[1] + r[3 * i + 2] * d[2];
        p[i] = std::clamp<int64_t>(m >> 12, INT32_MIN, INT32_MAX);
    }
    for (int i = 0; i < 3; i++) gte_ctc2(c, 5 + i, (uint32_t)(int32_t)p[i]);
    gte_mtc2(c, 0, 0);
    gte_mtc2(c, 1, 0);
    gte_cmd(c, 0x0180001);                                   // RTPS of V0 = 0: the translation itself
    uint32_t sxy = gte_mfc2(c, 14), sz = gte_mfc2(c, 19), flag = gte_cfc2(c, 31);
    for (int i = 0; i < 3; i++) gte_ctc2(c, 5 + i, (uint32_t)tr[i]);
    if (flag & 0x01C66000u) return;
    bool far = g_gte_far && (double)p[2] > gte_far_z0();
    int64_t z = far ? p[2] : (int64_t)sz;
    if (z <= 0) return;
    int32_t s = (int32_t)((int64_t)(int32_t)mem_r32(a + 120) / z);
    if (s >= 80) return;
    int32_t sx = s;
    double ws = pgxp_ws_scale();
    if (ws < 1.0) sx = (int32_t)std::lround(s * ws);
    int x = (int16_t)(sxy & 0xFFFF), y = (int16_t)(sxy >> 16);
    uint32_t pkt = a + mem_r32(LIST) * 40;
    mem_w16(pkt + 8, x - sx);  mem_w16(pkt + 10, y + s);
    mem_w16(pkt + 16, x + sx); mem_w16(pkt + 18, y + s);
    mem_w16(pkt + 24, x - sx); mem_w16(pkt + 26, y - s);
    mem_w16(pkt + 32, x + sx); mem_w16(pkt + 34, y - s);
    uint32_t otz = (uint32_t)((int32_t)sz >> 2);
    uint32_t slot = mem_r32(mem_r32(OTREF) + 112) + otz * 4;
    mem_w32(pkt, (mem_r32(pkt) & 0xFF000000u) | (mem_r32(slot) & 0xFFFFFFu));
    mem_w32(slot, (mem_r32(slot) & 0xFF000000u) | (pkt & 0xFFFFFFu));
    gte_mtc2(c, 6, mem_r32(pkt + 4));
    gte_cmd(c, 0x0780010);                                   // DPCS: depth-cue the colour
    mem_w32(pkt + 4, gte_mfc2(c, 22));
    if (far) {
        uint32_t xy[3];
        for (int i = 0; i < 3; i++) xy[i] = mem_r32(pkt + 8 + 8 * i);
        ot_depth_record(xy, (uint16_t)otz, (double)p[2] * gte_ot_scale());
    }
}

// Would the original game have drawn this object? Same view-depth test as
// 0x80024FBC, with the far clip the game asked for.
bool orig_visible(CPU* c, uint32_t obj, uint32_t centre) {

    gte_mtc2(c, 0, mem_r32(centre));
    gte_mtc2(c, 1, mem_r32(centre + 4));
    gte_cmd(c, 0x0480012);                       // MVMVA rotation * V0 + translation
    int32_t z = (int32_t)gte_mfc2(c, 27);        // MAC3
    int32_t r = (int32_t)mem_r16(mem_r32(obj + 4));
    return z + r >= (int32_t)mem_r32(0x800798D0) && z - r <= g_orig_far;
}

// 0x80025314: draw the scenery of the loaded zones.
extern "C" void hook_zones_draw(CPU* c, RecompFunc orig) {
    if (!zones_active) { orig(c); return; }
    static const bool game_only = getenv("DD2_FT_GAME_ONLY") != nullptr;   // A/B testing
    uint32_t ra = c->r[31];
    call(c, FN_SET_ROT, VIEW_ROT);
    call(c, FN_SET_TRANS, VIEW_TRANS);
    for (size_t zi = 0; zi < zones.size(); zi++) {
        const Zone& z = zones[zi];
        bool streamed = zone_streamed((int)zi);
        for (int i = 0; i < z.count; i++) {
            uint32_t obj = z.objs + OBJ_SIZE * i, centre = z.centre + 8 * i;
            // Only what the PS1 game itself would have drawn costs emulated
            // time; everything else is drawn with the clock and interrupts
            // held, so the game keeps its original frame rate and timing.
            uint64_t cyc = c->cycles, next = c->next_event;
            if (!streamed) c->next_event = ~0ull;
            call(c, FN_OBJ_PLACE, 0, z.pos + 16 * i);
            bool charge = streamed && orig_visible(c, obj, centre);
            if (!charge && game_only) { if (!streamed) { c->cycles = cyc; c->next_event = next; } continue; }
            if (streamed && !charge) { cyc = c->cycles; next = c->next_event; c->next_event = ~0ull; }
            call(c, FN_OBJ_DRAW, obj, centre);
            if (!charge) { c->cycles = cyc; c->next_event = next; }
        }
    }
    call(c, FN_DRAW_DONE);
    c->r[31] = ra;
}

// ---------------------------------------------------------------------------
// Dev: unlock every track. Practice / track select offer race tracks below
// the count at 0x80079758 (starts at 4, max 7) and bonus tracks below the
// count at 0x8007975C (starts at 1, max 4). Championship progress raises
// them and a memory card load restores the saved values; the MACSrPOO name
// cheat (frontend 0x801CE5EC) sets 7 / 4, which is what this does each frame.
namespace {
constexpr uint32_t TRACKS_OPEN = 0x80079758, BONUS_OPEN = 0x8007975C;
}

// Debug: DD2_POKE=ADDR:VAL:SIZE@F0-F1,... writes VAL (hex, SIZE 1/2/4 bytes)
// to ADDR on every vblank from frame F0 to F1 (inclusive; "@F" = one frame).
static void debug_pokes() {
    struct Poke { uint32_t addr, val; int size; uint64_t f0, f1; };
    static std::vector<Poke> pokes;
    static bool init = false;
    static uint64_t frame = 0;
    frame++;
    if (!init) {
        init = true;
        if (const char* e = getenv("DD2_POKE"))
            for (const char* q = e; *q;) {
                unsigned a = 0, v = 0, sz = 4;
                unsigned long long f0 = 0, f1 = 0;
                int n = 0;
                if (sscanf(q, "%x:%x:%u@%llu-%llu%n", &a, &v, &sz, &f0, &f1, &n) == 5 ||
                    (sscanf(q, "%x:%x:%u@%llu%n", &a, &v, &sz, &f0, &n) == 4 && (f1 = f0, true)))
                    pokes.push_back({a, v, (int)sz, f0, f1});
                const char* c = strchr(q, ',');
                if (!c) break;
                q = c + 1;
            }
    }
    // DD2_RAMSNAP=F1,F2,...: write main RAM to ram_FFFFF.bin at those vblanks.
    static std::vector<uint64_t> snaps;
    static bool snap_init = false;
    if (!snap_init) {
        snap_init = true;
        if (const char* e = getenv("DD2_RAMSNAP"))
            for (const char* q = e; *q;) {
                snaps.push_back(strtoull(q, nullptr, 10));
                const char* c = strchr(q, ',');
                if (!c) break;
                q = c + 1;
            }
    }
    for (uint64_t f : snaps)
        if (f == frame) {
            char name[64];
            snprintf(name, sizeof name, "ram_%05llu.bin", (unsigned long long)frame);
            if (FILE* fp = fopen(name, "wb")) { fwrite(g_ram, 1, 0x200000, fp); fclose(fp); }
        }
    for (const Poke& p : pokes)
        if (frame >= p.f0 && frame <= p.f1) {
            if (p.size == 1) mem_w8(p.addr, p.val);
            else if (p.size == 2) mem_w16(p.addr, p.val);
            else mem_w32(p.addr, p.val);
        }
}

void hooks_vblank() {
    debug_pokes();
    autosave_tick();
    look_back_tick();
    if (!g_cfg.unlock_all_tracks) return;
    int32_t t = (int32_t)mem_r32(TRACKS_OPEN), b = (int32_t)mem_r32(BONUS_OPEN);
    // Only once the main executable's data is in place (RAM is zero before).
    if (t < 1 || t > 7 || b < 0 || b > 4) return;
    if (t != 7) mem_w32(TRACKS_OPEN, 7);
    if (b != 4) mem_w32(BONUS_OPEN, 4);
}

// Name entry (frontend 0x801CDCD0, (mode a0, max names a1)). Multiplayer (Race
// Type 0x801D2C04) asks for up to 10 names in a row with mode 1, whose prompt
// is a plain "Enter your name": after END the box empties for the next player
// with nothing saying so, and it reads as the name being thrown away (a blank
// END ends the list). Mode 2 is the game's own variant that adds the player
// number, "Enter your name player N"; it also turns a blank name for player 1
// into "Player 1" instead of ending the list there.
extern "C" void hook_name_entry(CPU* c, RecompFunc orig) {
    if (c->r[4] == 1 && (int32_t)c->r[5] > 1) c->r[4] = 2;
    orig(c);
}
