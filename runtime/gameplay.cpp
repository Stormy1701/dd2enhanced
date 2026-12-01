// Gameplay options: AI difficulty, automatic pit repair, championship
// autosave, and the controller feedback (rumble, adaptive triggers) derived
// from the player's car. Addresses: docs/REVERSING.md ("Cars", "Pit stop",
// "Saves").
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>
#include "gameplay.h"
#include "rt.h"

namespace {
constexpr uint32_t CARS = 0x8008A254, CAR_SIZE = 436, NCARS = 20;
constexpr uint32_t CAR_THROTTLE = 0x88, CAR_SPEED = 0x78, CAR_POS = 0x30, CAR_DMG0 = 0xF0, CAR_DMG1 = 0x118;
constexpr uint32_t RACE_TYPE = 0x80079744;     // 4 = championship
constexpr uint32_t PIT_MODE = 0x80079714;      // 1 while in the pit menu sequence
constexpr uint32_t FN_REPAIR_ZONE = 0x80044EB8;   // (car, zone 0-5): -400 damage, reshapes the car
constexpr uint32_t FN_PIT_EXIT = 0x80019B64;      // leave the pit (state 2)

uint32_t car_addr(uint32_t i) { return CARS + CAR_SIZE * i; }

int32_t damage_sum(uint32_t car) {
    int32_t s = 0;
    for (uint32_t o = CAR_DMG0; o <= CAR_DMG1; o += 4) s += std::max(0, (int32_t)mem_r32(car_addr(car) + o));
    return s;
}

// ---- AI difficulty -------------------------------------------------------
// 0x80026750(car) runs the computer drivers (scripted throttle at car+0x88,
// read by the physics as drive force). The scaled value is put back before
// the next call so the AI's own value never compounds.
int32_t ai_raw[NCARS], ai_written[NCARS], grip_raw[NCARS], grip_written[NCARS];
bool ai_valid[NCARS], grip_valid[NCARS];
int32_t pl_raw = 0, pl_written = 0;   // player throttle before / after the analogue scale
bool pl_valid = false;
constexpr uint32_t CAR_GRIP = 0x90;   // max tyre force (table 0x8006F990 at race start)

// throttle and grip factors per difficulty (DD2_AI_TUNE=thr,grip overrides, for tuning)
void ai_factors(float& thr, float& grip) {
    static float t_env = -1, g_env = -1;
    static bool init = false;
    if (!init) {
        init = true;
        if (const char* e = getenv("DD2_AI_TUNE")) sscanf(e, "%f,%f", &t_env, &g_env);
    }
    switch (g_cfg.ai_difficulty) {
    case 0: thr = 0.80f; grip = 1.0f; break;    // ~12% slower on average
    case 2: thr = 1.10f; grip = 1.20f; break;   // ~5% faster (the AI's corner speeds cap the rest)
    default: thr = 1.0f; grip = 1.0f; break;
    }
    if (t_env > 0 && g_cfg.ai_difficulty != 1) { thr = t_env; grip = g_env > 0 ? g_env : grip; }
}

// ---- AI catch-up -------------------------------------------------------------
// Each car's race record (20 bytes from 0x8009568C) holds its distance into
// the lap at +0x0A (track units, ~400 world units each; it restarts at the
// line) and its lap at +0x0C. Progress = lap * lap length + distance, the lap
// length being the largest distance seen this race. A computer driver ahead
// of the player by more than the dead zone eases off the throttle, one behind
// pushes harder (more throttle and grip), growing to the full amount at
// `full` units. A car that stays outside the dead zone also builds up a hold
// (to full over `build` seconds) that applies the full amount whatever the
// gap, so a steady gap still closes instead of settling where the correction
// just matches the player's pace; it fades once the car is back near the
// player. At racing speed a car covers ~26 units a second; the computer
// drivers update ~28 times a second.
constexpr uint32_t RACE_REC = 0x8009568C, RACE_REC_SIZE = 20;
constexpr uint32_t TRACK_TYPE = 0x80079BE4;   // >= 8: a destruction derby arena (no laps)
constexpr uint32_t RACE_MODE = 0x80079748;    // 0 Wrecking Racing, 1 Stock Car (set at the race start)
int32_t lap_len = 0;
float cu_hold[NCARS];   // build-up per car, -1 (ahead) .. +1 (behind)
constexpr float AI_RATE = 28.0f;   // computer driver updates per second

struct CatchUp {
    float dead, full;       // gap (track units) where it starts / reaches full strength
    float slow, push, grip; // throttle cut when ahead, throttle and grip boost when behind
    float build;            // seconds outside the dead zone to reach full strength regardless of gap
};

bool catch_up_params(CatchUp& p) {
    static float env[5] = {-1, -1, -1, -1, -1};
    static bool init = false;
    if (!init) {
        init = true;
        // DD2_CU_TUNE=level[,dead,full,slow,push]: level 0..2 (tests; the headless build has no ini)
        if (const char* e = getenv("DD2_CU_TUNE")) sscanf(e, "%f,%f,%f,%f,%f", &env[0], &env[1], &env[2], &env[3], &env[4]);
    }
    int level = env[0] >= 0 ? (int)env[0] : g_cfg.catch_up;
    switch (level) {
    case 1: p = {20, 160, 0.20f, 0.20f, 0.10f, 20}; break;
    case 2: p = {10, 90, 0.35f, 0.35f, 0.18f, 10}; break;
    default: return false;
    }
    if (env[1] > 0) p.dead = env[1];
    if (env[2] > p.dead) p.full = env[2];
    if (env[3] >= 0) p.slow = env[3];
    if (env[4] >= 0) p.push = env[4];
    return true;
}

int32_t race_progress(uint32_t car) {
    uint32_t r = RACE_REC + RACE_REC_SIZE * car;
    int32_t d = (int16_t)mem_r16(r + 0x0A), lap = (int16_t)mem_r16(r + 0x0C);
    if (d + 1 > lap_len && d < 4096) lap_len = d + 1;
    return lap * lap_len + d;
}

// Throttle and grip factors for computer car `car` this frame (1, 1 when off).
void catch_up_factors(uint32_t car, bool player_driving, float& thr, float& grip) {
    thr = grip = 1.0f;
    CatchUp p;
    // Wrecking Racing only: Stock Car keeps the game's own pace
    if (!player_driving || !g_in_race || (int32_t)mem_r32(TRACK_TYPE) >= 8 || mem_r32(RACE_MODE) != 0 ||
        !catch_up_params(p))
        return;
    int32_t ai = race_progress(car), pl = race_progress(0);
    if (lap_len < 32) return;   // records not filled in yet
    static int32_t bias = getenv("DD2_CU_BIAS") ? atoi(getenv("DD2_CU_BIAS")) : 0;   // tests: player moved on
    float gap = (float)(pl + bias - ai);   // > 0: the computer car is behind the player
    float f = std::clamp((std::abs(gap) - p.dead) / (p.full - p.dead), 0.0f, 1.0f);
    f = f * f * (3 - 2 * f);   // smooth start and end
    float& h = cu_hold[car];
    float side = gap > 0 ? 1.0f : -1.0f;
    if (std::abs(gap) > p.dead) {
        if (h * side < 0) h = 0;   // passed the player: start over on the other side
        h = std::clamp(h + side / (p.build * AI_RATE), -1.0f, 1.0f);
    } else {   // back near the player: fades in ~2 s
        h -= std::copysign(std::min(std::abs(h), 1.0f / (2.0f * AI_RATE)), h);
    }
    f = std::max(f, std::abs(h));
    if (gap > 0) {
        thr = 1.0f + p.push * f;
        grip = 1.0f + p.grip * f;
    } else {
        thr = 1.0f - p.slow * f;
    }
    static const bool log = getenv("DD2_CULOG") != nullptr;
    static int n = 0;
    if (log && car == 1 && (++n % 280) == 0) {   // the field relative to the player, every ~10 s
        int32_t lo = INT32_MAX, hi = INT32_MIN;
        for (uint32_t i = 1; i < NCARS; i++) {
            int32_t d = race_progress(i) - pl - bias;
            lo = std::min(lo, d);
            hi = std::max(hi, d);
        }
        rt_log(0, "catch-up: lap %d player %d field %+d..%+d, car 1 gap %d hold %.2f throttle x%.3f grip x%.3f", lap_len,
               pl, lo, hi, (int)gap, h, thr, grip);
    }
}
}  // namespace

// ---- AI pit stops --------------------------------------------------------------
// The track is a chain of sections (base *0x80079A5C; per section: +4 kind,
// 8 = fork, 9 = merge; +5 points across; +6 event, 5 = the pit box; +0x12
// index, shared by the pit lane and the main road beside it; +0x14 first
// cross-section point (12-byte s32 x, y, z from *0x80079B64, world = point *
// 4096); +0x18 next; +0x20 a fork's branch). Each car's place on it is the
// 44-byte record at 0x80084280 + car * 44 (+0 section). The pit events only
// serve the player (car 0) and the computer drivers always keep to the road,
// so a car due a stop (a flashing damage arrow) is steered for the pit lane
// entry ahead of the fork (its steering, car +0x84, replaced: pure pursuit
// along aim points carried back from the entry), moved onto the lane's route
// at the fork, held to a pit lane speed, stopped at the box, repaired zone by
// zone (0x80044EB8) and sent on; the game's own driver follows the lane back
// to the track. One stop per car per race. Tracks with a pit lane: Pine Hills
// (the lane is the fork's branch), Chalk Canyon, S.C.A. Motorplex and Black
// Sail Valley (the lane is the fork's own next section, the road the branch).
namespace {
constexpr uint32_t TRACK_SECTIONS = 0x80079A5C, TRACK_POINTS = 0x80079B64;
constexpr uint32_t CAR_TRACK = 0x80084280, CAR_TRACK_SIZE = 44;
constexpr uint32_t CAR_STEER = 0x84;

struct PitLane {
    bool ok = false;
    uint32_t fork = 0, branch = 0, box = 0;   // section offsets
    int fork_idx = 0, box_idx = 0, lap_sections = 0;
    std::vector<uint32_t> lane;               // the branch's sections, in order
    float tx = 0, tz = 0;                     // centre of the lane entry (track points)
    float side = 1;                           // +1: the lane is towards the fork's last point
    // the approach: per section before the fork, the lane entry's centre
    // carried back onto that section's cross line, and the line's direction
    // (oriented like the fork's point 0 -> last)
    struct Aim { uint32_t off; float x, z, ax, az; };
    std::vector<Aim> aim;
} pit;
bool pit_scanned = false;

enum PitState : uint8_t { PIT_NONE, PIT_APPROACH, PIT_LANE, PIT_STOP, PIT_OUT, PIT_DONE };
struct PitCar {
    PitState st = PIT_NONE;
    int timer = 0;
    int age = 0, slow = 0;   // updates in the current state, updates crawling
    int skip_lap = -1;       // gave up on this lap: no new try until the next
    int lead = 0;            // sections out the approach started
    float prev_err = 0;
    float px = 0, pz = 0, vx = 0, vz = 0;   // last position and movement (pure pursuit)
    int32_t steer_raw = 0, steer_written = 0;
    bool steer_valid = false;
};
PitCar pits[NCARS];

uint32_t sec_addr(uint32_t off) { return mem_r32(TRACK_SECTIONS) + off; }
int sec_kind(uint32_t off) { return mem_r8(sec_addr(off) + 4); }
int sec_event(uint32_t off) { return mem_r8(sec_addr(off) + 6); }
int sec_index(uint32_t off) { return (int16_t)mem_r16(sec_addr(off) + 0x12); }
uint32_t sec_next(uint32_t off) { return mem_r32(sec_addr(off) + 0x18); }
void sec_point(uint32_t off, int k, float& x, float& z) {
    uint32_t p = mem_r32(TRACK_POINTS) + 12 * (uint32_t)((int16_t)mem_r16(sec_addr(off) + 0x14) + k);
    x = (float)(int32_t)mem_r32(p);
    z = (float)(int32_t)mem_r32(p + 8);
}

uint32_t sec_prev(uint32_t off) { return mem_r32(sec_addr(off) + 0x1C); }

// Sections from `start` up to (not including) the merge where a fork's two
// routes meet again.
std::vector<uint32_t> route(uint32_t start) {
    std::vector<uint32_t> r;
    for (uint32_t o = start; r.size() < 400 && o < 0x100000 && sec_kind(o) != 9; o = sec_next(o)) r.push_back(o);
    return r;
}

// Find the fork with the pit box (event 5) on one of its two routes: the
// branch (+0x20) on Pine Hills, the fork's own next section on Chalk Canyon,
// S.C.A. Motorplex and Black Sail Valley (there the racing road is the
// branch). Arenas and tracks without one get none.
void pit_scan() {
    pit_scanned = true;
    pit = PitLane{};
    uint32_t base = mem_r32(TRACK_SECTIONS);
    if ((base & 0xFF000000) != 0x80000000 || (int32_t)mem_r32(TRACK_TYPE) >= 8) return;
    uint32_t off = 0;
    for (int i = 0; i < 2000; i++) {
        if (sec_kind(off) == 8 && !pit.ok) {
            uint32_t starts[2] = {mem_r32(sec_addr(off) + 0x20), sec_next(off)};
            for (uint32_t st : starts) {
                std::vector<uint32_t> lane = route(st);
                auto box = std::find_if(lane.begin(), lane.end(), [](uint32_t o) { return sec_event(o) == 5; });
                if (box == lane.end() || lane.size() < 4) continue;
                pit.ok = true;
                pit.fork = off;
                pit.branch = st;
                pit.box = *box;
                pit.fork_idx = sec_index(off);
                pit.box_idx = sec_index(*box);
                pit.lane = lane;
                int n = mem_r8(sec_addr(st) + 5);
                for (int k = 0; k < n; k++) {
                    float x, z;
                    sec_point(st, k, x, z);
                    pit.tx += x / n;
                    pit.tz += z / n;
                }
                int fn = mem_r8(sec_addr(off) + 5);
                float x0, z0, x1, z1;
                sec_point(off, 0, x0, z0);
                sec_point(off, fn - 1, x1, z1);
                pit.side = (pit.tx - (x0 + x1) / 2) * (x1 - x0) + (pit.tz - (z0 + z1) / 2) * (z1 - z0) >= 0 ? 1.0f : -1.0f;
                // the lane entry's centre carried back along the approach: each
                // section's aim is the next one's projected onto its cross line
                // (local steps, so bends don't skew it; a few sections list their
                // points the other way round, so each direction is turned to
                // agree with its neighbour's)
                {
                    auto axis = [](uint32_t o, float& ax, float& az, float& px, float& pz) {
                        int nn = mem_r8(sec_addr(o) + 5);
                        float qx, qz;
                        sec_point(o, 0, px, pz);
                        sec_point(o, nn - 1, qx, qz);
                        float l = std::max(1.0f, std::sqrt((qx - px) * (qx - px) + (qz - pz) * (qz - pz)));
                        ax = (qx - px) / l;
                        az = (qz - pz) / l;
                    };
                    float ax, az, px, pz;
                    axis(off, ax, az, px, pz);
                    float tx = pit.tx, tz = pit.tz;
                    pit.aim.push_back({off, tx, tz, ax, az});
                    uint32_t o = off;
                    for (int k = 0; k < 40; k++) {
                        o = sec_prev(o);
                        if (o >= 0x100000 || sec_kind(o) == 8 || sec_kind(o) == 9) break;
                        float bx, bz;
                        axis(o, bx, bz, px, pz);
                        if (bx * ax + bz * az < 0) { bx = -bx; bz = -bz; }
                        if (bx * ax + bz * az < 0.9f) {   // a skewed cross line (S.C.A. Motorplex): carried through
                            pit.aim.push_back({o, tx, tz, ax, az});
                            continue;
                        }
                        float t = (tx - px) * bx + (tz - pz) * bz;
                        tx = px + bx * t;
                        tz = pz + bz * t;
                        ax = bx;
                        az = bz;
                        pit.aim.push_back({o, tx, tz, ax, az});
                    }
                    // Before the fork the lane lies beyond the road's pit-side
                    // edge (behind the wall); the aim keeps to the road, at
                    // that edge, and follows it out as the road widens.
                    for (PitLane::Aim& a : pit.aim) {
                        int nn = mem_r8(sec_addr(a.off) + 5);
                        float edge = pit.side > 0 ? -1e30f : 1e30f;
                        for (int k = 0; k < nn; k++) {
                            float x, z;
                            sec_point(a.off, k, x, z);
                            float d = x * a.ax + z * a.az;
                            edge = pit.side > 0 ? std::max(edge, d) : std::min(edge, d);
                        }
                        float d = a.x * a.ax + a.z * a.az;
                        float lim = pit.side > 0 ? std::min(d, edge) : std::max(d, edge);
                        a.x += a.ax * (lim - d);
                        a.z += a.az * (lim - d);
                    }
                }
                rt_log(0, "ai pits: pit lane at section %d (%s, box %d, %zu sections)", pit.fork_idx,
                       st == sec_next(off) ? "the fork's own route" : "its branch", pit.box_idx, lane.size());
                break;
            }
        }
        pit.lap_sections = std::max(pit.lap_sections, sec_index(off) + 1);
        off = sec_next(off);
        if (off == 0 || off >= 0x100000) break;
    }
    if (pit.lap_sections < 16) pit.ok = false;
    if (!pit.ok) rt_log(0, "ai pits: no pit lane on this track");
}

bool in_lane(uint32_t off) { return std::find(pit.lane.begin(), pit.lane.end(), off) != pit.lane.end(); }

// The race HUD's damage arrows (0x8001AC6C) show six zones: front left / right
// (+0xF0 / +0xF8), sides (+0x114 / +0x100), rear (+0x10C / +0x104). Each
// fades green -> yellow (1842) -> red (3684); from 3684 it flashes, faster as
// the zone nears 4096, where it goes dark. A computer driver pits once one of
// its arrows would be flashing (a blown radiator at the front, for one).
constexpr uint32_t DAMAGE_ZONES[6] = {0xF0, 0xF8, 0x114, 0x100, 0x10C, 0x104};
constexpr int ZONE_FLASH = 3684;
int worst_zone(uint32_t car) {
    int w = 0;
    for (uint32_t o : DAMAGE_ZONES) w = std::max(w, (int)(int32_t)mem_r32(car_addr(car) + o));
    return w;
}

// DD2_PIT_TUNE=zone_damage,lead,stop_seconds; DD2_PITTEST=car sends that car in on its next lap.
struct PitTune { int damage = ZONE_FLASH, lead = 12; float stop = 4.0f; int lane_speed = 260, entry_speed = 330; };
const PitTune& pit_tune() {
    static PitTune t;
    static bool init = false;
    if (!init) {
        init = true;
        if (const char* e = getenv("DD2_PIT_TUNE")) sscanf(e, "%d,%d,%f", &t.damage, &t.lead, &t.stop);
    }
    return t;
}

void pit_log(uint32_t car, const char* what) {
    rt_log(0, "ai pits: car %u %s (damage %d, worst zone %d, lap %d)", car, what, damage_sum(car), worst_zone(car),
           (int16_t)mem_r16(RACE_REC + RACE_REC_SIZE * car + 0x0C));
}

void repair_all(CPU* c, uint32_t car) {
    uint32_t saved[32];
    memcpy(saved, c->r, sizeof saved);
    for (uint32_t zone = 0; zone < 6; zone++)
        for (int k = 0; k < 24; k++) {
            int32_t before = damage_sum(car);
            c->r[4] = car;
            c->r[5] = zone;
            rt_call(c, FN_REPAIR_ZONE);
            if (damage_sum(car) == before) break;
        }
    memcpy(c->r, saved, sizeof saved);
}

// Put the game's own steering back before its update (as with the throttle).
void pit_pre(uint32_t car) {
    PitCar& p = pits[car];
    uint32_t a = car_addr(car) + CAR_STEER;
    if (p.steer_valid && (int32_t)mem_r32(a) == p.steer_written) mem_w32(a, (uint32_t)p.steer_raw);
    p.steer_valid = false;
}

// After the computer driver's update: the most throttle allowed this frame
// (INT32_MIN: no limit).
int32_t pit_post(CPU* c, uint32_t car, bool racing) {
    PitCar& p = pits[car];
    if (!racing) return INT32_MIN;
    if (!pit_scanned) pit_scan();
    if (!g_cfg.ai_pits || !pit.ok || p.st == PIT_DONE) return INT32_MIN;
    const PitTune& t = pit_tune();
    uint32_t ca = car_addr(car);
    uint32_t off = mem_r32(CAR_TRACK + CAR_TRACK_SIZE * car);
    int idx = sec_index(off), speed = (int32_t)mem_r32(ca + CAR_SPEED);
    int vel = (int32_t)mem_r32(ca + 0x7C);   // signed speed
    int lap = (int16_t)mem_r16(RACE_REC + RACE_REC_SIZE * car + 0x0C);
    static const int force = getenv("DD2_PITTEST") ? atoi(getenv("DD2_PITTEST")) : -1;
    auto set_steer = [&](int32_t v) {
        p.steer_raw = (int32_t)mem_r32(ca + CAR_STEER);
        p.steer_written = v;
        p.steer_valid = true;
        mem_w32(ca + CAR_STEER, (uint32_t)v);
    };
    // sections to go on the main road (-1: just passed it)
    int to_fork = ((pit.fork_idx - idx) % pit.lap_sections + pit.lap_sections) % pit.lap_sections;
    if (to_fork > pit.lap_sections - 4) to_fork -= pit.lap_sections;
    static const bool dbg = getenv("DD2_PITLOG") != nullptr;
    static int dn = 0;
    if (dbg && p.st >= PIT_LANE && p.st <= PIT_OUT && (++dn % 4) == 0)
        rt_log(0, "ai pits: car %u state %d idx %d speed %d vel %d timer %d dmg %d pos %d %d", car, (int)p.st, idx, speed, vel,
               p.timer, damage_sum(car), (int32_t)mem_r32(ca + 0x30) >> 12, (int32_t)mem_r32(ca + 0x38) >> 12);
    switch (p.st) {
    case PIT_NONE: {
        if (dbg && in_lane(off) && p.timer != lap) {   // the game's own driver in the lane
            p.timer = lap;
            rt_log(0, "ai pits: car %u drives the pit lane on its own (lap %d)", car, lap);
        }
        // the race's laps: first s16 of the 6-byte entry per track type at 0x80070D34
        int laps = (int16_t)mem_r16(0x80070D34 + 6 * (uint32_t)mem_r32(TRACK_TYPE));
        bool last_lap = laps > 0 && laps < 100 && lap >= laps;
        bool busy = false;   // one car in the pit lane at a time
        for (uint32_t i = 0; i < NCARS; i++) busy |= pits[i].st >= PIT_APPROACH && pits[i].st <= PIT_OUT;
        bool due = (int)car == force ? lap >= 1 : lap >= 2 && worst_zone(car) >= t.damage;
        // a wreck (or a car stuck on a wall) does not try
        // a fast car starts further out (S.C.A. Motorplex: 600-750 into a bend)
        int lead = std::min(26, t.lead + std::max(0, (speed - 400) / 30));
        if (to_fork > lead && to_fork <= lead + 2 && due && !last_lap && !busy && speed >= 100 &&
            lap != p.skip_lap) {
            p.st = PIT_APPROACH;
            p.lead = lead;
            p.age = p.slow = 0;
            p.px = (int32_t)mem_r32(ca + 0x30) / 4096.0f;
            p.pz = (int32_t)mem_r32(ca + 0x38) / 4096.0f;
            p.vx = p.vz = 0;
            pit_log(car, "heading for the pits");
        }
        return INT32_MIN;
    }
    case PIT_APPROACH: {
        if (to_fork < 0 || to_fork > p.lead + 8) {   // passed the fork without lining up: next lap
            p.st = PIT_NONE;
            p.skip_lap = lap;
            rt_log(0, "ai pits: car %u missed the pit entry (%d off)", car, (int)p.prev_err);
            return INT32_MIN;
        }
        p.slow = speed < 40 ? p.slow + 1 : 0;
        if (++p.age > 10 * AI_RATE || p.slow > 1.5f * AI_RATE) {   // stuck or blocked: its own driver takes over
            p.st = PIT_NONE;
            p.skip_lap = lap;
            pit_log(car, "gave up on the pits this lap");
            return INT32_MIN;
        }
        // (the car against this section's aim, across the road; err > 0: the
        // lane is towards the fork's last point)
        auto aim = std::find_if(pit.aim.begin(), pit.aim.end(), [&](const PitLane::Aim& a) { return a.off == off; });
        if (aim == pit.aim.end()) return INT32_MIN;
        float cx = (int32_t)mem_r32(ca + 0x30) / 4096.0f, cz = (int32_t)mem_r32(ca + 0x38) / 4096.0f;
        float err = (aim->x - cx) * aim->ax + (aim->z - cz) * aim->az;
        p.prev_err = err;
        if (dbg) rt_log(0, "ai pits: car %u approach idx %d err %.0f speed %d steer %d pos %.0f %.0f", car, idx, err,
                        speed, (int32_t)mem_r32(ca + CAR_STEER), cx, cz);
        // over the fork: onto the branch as soon as it is lined up (well inside
        // the lane's walls); until then it keeps steering for it
        static const float tol = getenv("DD2_PIT_TOL") ? (float)atof(getenv("DD2_PIT_TOL")) : 1800.0f;
        if (to_fork == 0 && std::abs(err) < tol) {
            mem_w32(CAR_TRACK + CAR_TRACK_SIZE * car, pit.branch);
            p.st = PIT_LANE;
            p.age = 0;
            pit_log(car, "into the pit lane");
            return INT32_MIN;
        }
        // The aim keeps 400 in from the lane's centre, on the road side: a
        // damaged car that drifts out scrapes along the wall to a stop.
        static const float inset = getenv("DD2_PIT_INSET") ? (float)atof(getenv("DD2_PIT_INSET")) : 400.0f;
        // Pure pursuit: steer for a point a few sections on along the aims
        // (past the fork, along the pit lane), against the car's direction of
        // travel. The path bends with the road, so the car follows bends, and
        // it works in world space, whatever order a track lists its points in.
        static const int la = getenv("DD2_PIT_LA") ? atoi(getenv("DD2_PIT_LA")) : 3;
        static const float kpp = getenv("DD2_PIT_PP") ? (float)atof(getenv("DD2_PIT_PP")) : 600.0f;
        int i = (int)(aim - pit.aim.begin());   // sections before the fork
        float lx, lz;
        if (i - la >= 0) {
            const PitLane::Aim& a = pit.aim[i - la];
            lx = a.x - a.ax * pit.side * inset;
            lz = a.z - a.az * pit.side * inset;
        } else {
            uint32_t o = pit.lane[std::min((size_t)(la - i - 1), pit.lane.size() - 1)];
            int nn = mem_r8(sec_addr(o) + 5);
            lx = lz = 0;
            for (int k = 0; k < nn; k++) {
                float x, z;
                sec_point(o, k, x, z);
                lx += x / nn;
                lz += z / nn;
            }
        }
        // Where the road widens towards the pits, the point ahead lies beyond
        // this section's edge, and heading straight for it cuts into the wall:
        // across this section it is never further out than this section's aim.
        {
            float ox = aim->x - aim->ax * pit.side * inset, oz = aim->z - aim->az * pit.side * inset;
            float out = ((lx - ox) * aim->ax + (lz - oz) * aim->az) * pit.side;
            if (out > 0) {
                lx -= aim->ax * pit.side * out;
                lz -= aim->az * pit.side * out;
            }
        }
        float vx = cx - p.px, vz = cz - p.pz;
        if (vx * vx + vz * vz < 4) { vx = p.vx; vz = p.vz; }
        p.vx = vx;
        p.vz = vz;
        p.px = cx;
        p.pz = cz;
        float dx = lx - cx, dz = lz - cz;
        float ang = std::atan2(vx * dz - vz * dx, vx * dx + vz * dz);   // Pine Hills: negative = towards z+ going x-
        set_steer((int32_t)std::clamp(kpp * ang, -512.0f, 512.0f));
        // hard on the brakes from racing speed (500-700 in a race), then held
        return speed > t.entry_speed + 80 ? -32768 : speed > t.entry_speed ? -16384 : INT32_MIN;
    }
    case PIT_LANE: {
        if (++p.age > 40 * AI_RATE) {   // stuck in the lane: give it back to its own driver
            p.st = PIT_DONE;
            pit_log(car, "gave up in the pit lane");
            return INT32_MIN;
        }
        if (off == pit.fork) {   // still over the fork: the game puts it back on the main road each frame
            mem_w32(CAR_TRACK + CAR_TRACK_SIZE * car, pit.branch);
            return speed > t.entry_speed ? -16384 : INT32_MIN;
        }
        if (!in_lane(off)) {
            p.st = PIT_DONE;
            pit_log(car, "left the pit lane without stopping");
            return INT32_MIN;
        }
        if (idx >= pit.box_idx - 3) {   // brake for the box
            if (speed < 8) {
                p.st = PIT_STOP;
                p.timer = (int)(t.stop * AI_RATE);
                pit_log(car, "stopped at the box");
            }
            return vel > 1 ? -32768 : 0;
        }
        return speed > t.lane_speed ? -12000 : INT32_MIN;
    }
    case PIT_STOP:
        if (--p.timer <= 0) {
            repair_all(c, car);
            p.st = PIT_OUT;
            p.age = 0;
            pit_log(car, "repaired, leaving the pits");
        }
        set_steer(0);
        // held on the brake (no throttle alone lets it roll on); the brake
        // reverses once stopped, so only while moving forward
        return vel > 1 ? -32768 : vel < -1 ? 8192 : 0;
    case PIT_OUT:
        if (!in_lane(off) || ++p.age > 40 * AI_RATE) { p.st = PIT_DONE; pit_log(car, "back on the track"); return INT32_MIN; }
        return speed > t.lane_speed ? 0 : INT32_MIN;
    default:
        return INT32_MIN;
    }
}
// ---- the player's own pit stop ----------------------------------------------------
// The game starts the player's stop from track events, each run only on the
// frame the car is counted entering that very section (0x8004820C): 3 (pit
// zone, and only if the car faces along the lane) sets 0x8007970C, 5 (the
// box) starts the stop (0x80079714 = 1, 0x8007971C = 0, countdown 0x80079720
// = 5) unless 0x80079718 (pitted, set by the pit exit 0x80019B64), and 4 at
// the lane's end clears the zone and, in Stock Car (0x80079748 == 1), the pitted flag. A
// fast car can cross a whole section in one frame, skip one of those events
// and drive straight through the pits. So, every frame in the pit lane: past
// the zone section the zone is set, at or past the box an unstarted stop is
// started, and leaving the lane clears them as event 4 would.
constexpr uint32_t PIT_ZONE = 0x8007970C, PIT_DONE_FLAG = 0x80079718, PIT_FLAG_CLEAR = 0x80079748;
constexpr uint32_t PIT_SUB = 0x8007971C, PIT_COUNT = 0x80079720;
int player_lane_pos = -1;

void player_pit_tick() {
    if (!g_in_race || !pit_scanned || !pit.ok) return;
    auto pos_of = [](uint32_t o) {
        auto it = std::find(pit.lane.begin(), pit.lane.end(), o);
        return it == pit.lane.end() ? -1 : (int)(it - pit.lane.begin());
    };
    int zone_pos = -1, box_pos = pos_of(pit.box), exit_pos = (int)pit.lane.size();
    for (int k = 0; k < (int)pit.lane.size(); k++) {
        int ev = sec_event(pit.lane[k]);
        if (ev == 3 && zone_pos < 0) zone_pos = k;
        if (ev == 4 && k > box_pos) { exit_pos = k; break; }
    }
    if (zone_pos < 0 || zone_pos > box_pos) zone_pos = box_pos;
    int pos = pos_of(mem_r32(CAR_TRACK));
    static int test = getenv("DD2_PLAYERPIT_TEST") ? atoi(getenv("DD2_PLAYERPIT_TEST")) : 0;
    if (test > 0 && --test == 0) {
        pos = box_pos;   // tests: as if the player were at the box with both events missed
        mem_w32(PIT_ZONE, 0);
        rt_log(0, "player pits: test, at the box with the zone and box events missed");
    }
    int vel = (int32_t)mem_r32(car_addr(0) + 0x7C);
    if (pos == box_pos && getenv("DD2_PLAYERPIT_TEST") && test == 0 && mem_r32(PIT_MODE) == 0 && !mem_r32(PIT_DONE_FLAG)) vel = 1;
    if (pos >= zone_pos && pos < exit_pos && mem_r32(PIT_MODE) == 0 && mem_r32(PIT_DONE_FLAG) == 0 && vel > 0) {
        if (mem_r32(PIT_ZONE) == 0) {
            mem_w32(PIT_ZONE, 1);
            rt_log(0, "player pits: in the pit zone (the game missed it, section %d)", sec_index(pit.lane[pos]));
        }
        if (pos >= box_pos) {
            mem_w32(PIT_MODE, 1);
            mem_w32(PIT_SUB, 0);
            mem_w32(PIT_COUNT, 5);
            rt_log(0, "player pits: stop started (the game missed the box, section %d)", sec_index(pit.lane[pos]));
        }
    }
    if (pos < 0 && player_lane_pos >= 0 && mem_r32(PIT_MODE) == 0) {   // out of the lane
        if (mem_r32(PIT_ZONE)) mem_w32(PIT_ZONE, 0);
        if (mem_r32(PIT_DONE_FLAG) && mem_r32(PIT_FLAG_CLEAR) == 1) {
            mem_w32(PIT_DONE_FLAG, 0);
            rt_log(0, "player pits: left the pit lane (cleared the pitted flag the game missed)");
        }
    }
    player_lane_pos = pos;
    static uint32_t last_state = UINT32_MAX;   // the pit globals, logged when they change
    uint32_t st = mem_r32(PIT_ZONE) | mem_r32(PIT_MODE) << 4 | mem_r32(PIT_DONE_FLAG) << 8 | mem_r32(0x80079724) << 12;
    if (st != last_state && getenv("DD2_PITLOG"))
        rt_log(0, "player pits: zone %u stop %u pitted %u stage %u (lane section %d)", st & 15, (st >> 4) & 15,
               (st >> 8) & 15, (st >> 12) & 15, pos >= 0 ? sec_index(pit.lane[pos]) : -1);
    last_state = st;
}
}  // namespace

void gameplay_race_start() {
    pl_valid = false;
    memset(ai_valid, 0, sizeof ai_valid);
    memset(grip_valid, 0, sizeof grip_valid);
    lap_len = 0;
    memset(cu_hold, 0, sizeof cu_hold);
    for (PitCar& p : pits) p = PitCar{};
    pit_scanned = false;
    player_lane_pos = -1;
}

extern "C" void hook_ai_controls(CPU* c, RecompFunc orig) {
    uint32_t car = c->r[4] & 0xFF;
    if (car >= NCARS) { orig(c); return; }
    // the game's own throttle and grip go back before its next update, so the
    // factors below never compound
    uint32_t thr = car_addr(car) + CAR_THROTTLE, ga = car_addr(car) + CAR_GRIP;
    if (ai_valid[car] && (int32_t)mem_r32(thr) == ai_written[car]) mem_w32(thr, (uint32_t)ai_raw[car]);
    if (grip_valid[car] && (int32_t)mem_r32(ga) == grip_written[car]) mem_w32(ga, (uint32_t)grip_raw[car]);
    pit_pre(car);
    orig(c);
    float kt, kg, ct, cg;
    ai_factors(kt, kg);
    // car 0 is a computer driver only in attract mode: no catch-up then
    catch_up_factors(car, car != 0 && pl_valid, ct, cg);
    int32_t g = (int32_t)mem_r32(ga);
    int32_t gw = g > 0 ? (int32_t)std::lround(g * kg * cg) : g;
    grip_raw[car] = g;
    grip_written[car] = gw;
    grip_valid[car] = true;
    if (gw != g) mem_w32(ga, (uint32_t)gw);
    int32_t raw = (int32_t)mem_r32(thr);
    int32_t w = (int32_t)std::lround(raw * kt * (raw > 0 ? ct : 1.0f));
    int32_t pw = pit_post(c, car, car != 0 && pl_valid && g_in_race);
    if (pw != INT32_MIN) w = std::min(w, pw);   // pit lane speed, braking, stopped
    ai_raw[car] = raw;
    ai_written[car] = w;
    ai_valid[car] = true;
    if (w != raw) mem_w32(thr, (uint32_t)w);
}

// ---- analogue throttle / brake ------------------------------------------------
// The game reads throttle and brake as buttons (a NeGcon's I / II count as
// pressed from half travel): 0x80045928, called through 0x8003CAC8(player),
// writes car+0x88 = +32768 (accelerate), -32768 (brake / reverse) or 0. The
// pad layer reports I / II pressed as soon as the trigger leaves its dead
// zone and leaves its travel here; the drive force is scaled by it.
float g_pad_throttle = 1.0f, g_pad_brake = 1.0f;

extern "C" void hook_player_controls(CPU* c, RecompFunc orig) {
    uint32_t car = c->r[4] & 0xFF;
    if (car != 0) { orig(c); return; }
    uint32_t thr = car_addr(0) + CAR_THROTTLE;
    if (pl_valid && (int32_t)mem_r32(thr) == pl_written) mem_w32(thr, (uint32_t)pl_raw);
    orig(c);
    int32_t raw = (int32_t)mem_r32(thr);
    float k = raw > 0 ? g_pad_throttle : raw < 0 ? g_pad_brake : 1.0f;
    k = std::clamp(k, 0.0f, 1.0f);
    int32_t w = (int32_t)std::lround(raw * k);
    pl_raw = raw;
    pl_written = w;
    pl_valid = true;
    if (w != raw) mem_w32(thr, (uint32_t)w);
    player_pit_tick();
}

// ---- look back -------------------------------------------------------------
// 0x80019810(player): the race camera for the frame, whatever its mode (chase,
// bumper, ...), ends with the camera position at 0x80071770 (3 x s32) and the
// world-to-view rotation at 0x8007175C (3x3 s16, 4.12; view = M (world - P)).
// While the look-back button is held the whole camera rig is turned 180
// degrees about the vertical axis through the player's car (object position
// 0x80091244 + player * 648): P' = 2C - P in x / z and M' = M * Ry(180), i.e.
// columns 0 and 2 negated. A chase camera then looks back from in front of
// the car, the bumper camera looks out of the rear. The game's own camera is
// put back before the next update, so its smoothing never sees the turn.
bool g_look_back_held = false;
namespace {
constexpr uint32_t CAM_POS = 0x80071770, CAM_ROT = 0x8007175C, CAM_OBJ = 0x80091244, CAM_OBJ_SIZE = 648;
constexpr uint32_t CAM_ALT_MODE = 0x80079734;   // replay / race-end camera (first branch of 0x80019810)
bool lb_active = false;
uint32_t lb_saved[3];
uint16_t lb_saved_rot[9];
bool lb_test = false;
}

void look_back_tick() {
    static uint64_t frame = 0;
    static std::vector<std::pair<uint64_t, uint64_t>> spans;
    static bool init = false;
    frame++;
    if (!init) {
        init = true;
        // DD2_LOOK_BACK=F0-F1,...: hold look-back on those vblanks (scripted tests)
        if (const char* e = getenv("DD2_LOOK_BACK"))
            for (const char* q = e; *q;) {
                unsigned long long a = 0, b = 0;
                if (sscanf(q, "%llu-%llu", &a, &b) == 2) spans.push_back({a, b});
                const char* c = strchr(q, ',');
                if (!c) break;
                q = c + 1;
            }
    }
    lb_test = false;
    for (auto& s : spans) lb_test |= frame >= s.first && frame <= s.second;
}

extern "C" void hook_camera_update(CPU* c, RecompFunc orig) {
    uint32_t player = c->r[4];
    if (lb_active) {   // the game's camera of last frame, as it left it
        for (int k = 0; k < 3; k++) mem_w32(CAM_POS + 4 * k, lb_saved[k]);
        for (int k = 0; k < 9; k++) mem_w16(CAM_ROT + 2 * k, lb_saved_rot[k]);
        lb_active = false;
    }
    orig(c);
    bool want = g_look_back_held || lb_test;
    if (!want || !g_in_race || player != 0 || mem_r32(CAM_ALT_MODE) != 0 || mem_r32(PIT_MODE) != 0) return;
    for (int k = 0; k < 3; k++) lb_saved[k] = mem_r32(CAM_POS + 4 * k);
    for (int k = 0; k < 9; k++) lb_saved_rot[k] = (uint16_t)mem_r16(CAM_ROT + 2 * k);
    uint32_t obj = CAM_OBJ + CAM_OBJ_SIZE * player;
    for (int k : {0, 2}) {
        int32_t cc = (int32_t)mem_r32(obj + 4 * k), p = (int32_t)lb_saved[k];
        mem_w32(CAM_POS + 4 * k, (uint32_t)(2 * cc - p));
    }
    for (int r = 0; r < 3; r++)
        for (int col : {0, 2}) {
            int16_t m = (int16_t)lb_saved_rot[3 * r + col];
            mem_w16(CAM_ROT + 2 * (3 * r + col), (uint16_t)(int16_t)(m == -32768 ? 32767 : -m));
        }
    lb_active = true;
}

// ---- pit stop --------------------------------------------------------------
// 0x80019BF0(car): one frame of the pit menu, where the player picks a damage
// zone and repairs it 400 points per press. With auto repair every zone is
// repaired in full and the car leaves the pit straight away.
extern "C" void hook_pit_menu(CPU* c, RecompFunc orig) {
    if (!g_cfg.auto_repair) { orig(c); return; }
    uint32_t car = c->r[4], ra = c->r[31];
    for (uint32_t zone = 0; zone < 6; zone++)
        for (int k = 0; k < 24; k++) {
            int32_t before = damage_sum(car);
            c->r[4] = car;
            c->r[5] = zone;
            rt_call(c, FN_REPAIR_ZONE);
            if (damage_sum(car) == before) break;
        }
    c->r[4] = car;
    rt_call(c, FN_PIT_EXIT);
    c->r[31] = ra;
    rt_log(0, "pit stop: car %u repaired (damage now %d)", car, damage_sum(car));
    gameplay_notify("Pit stop: car fully repaired");
}

// ---- speed in km/h ------------------------------------------------------------
// 0x8003FE3C stores the player's HUD speed at 0x8009568C (s16): car +0x78
// (|speed|) * 1843 / 4096 = mph. With km/h the value is recomputed after it
// (1843 * 1.609344 = 2966); the HUD draws whatever number is there.
constexpr uint32_t HUD_SPEED = 0x8009568C;

extern "C" void hook_hud_speed(CPU* c, RecompFunc orig) {
    orig(c);
    if (!g_cfg.speed_kph) return;
    int64_t v = (int64_t)(int32_t)mem_r32(car_addr(0) + CAR_SPEED) * 2966;
    if (v < 0) v += 4095;   // the game's own rounding (towards zero)
    mem_w16(HUD_SPEED, (uint16_t)(int16_t)(v >> 12));
}

// ---- Chalk Canyon sand ----------------------------------------------------------
// Each car's ground record (pointer at 0x8008427C + car * 44, just before its
// track record) holds the surface type in bits 1-2 of its first halfword. The
// physics 0x8003CAE8(car) scales the tyre grip (+0x90) and the drive force by
// [type] from the s32 tables at 0x80070CD0 / 0x80070CD8 (type 0 road: 4096 /
// 4096, type 1 sand / mud: 1024 / 2048), and 0x8003E724(car) uses the grip
// entry for the speed below which the car stops sliding. A car stuck in the
// sand pit at Chalk Canyon's first jump barely moves; there the sand entries
// are raised for the length of those two calls.
namespace {
constexpr uint32_t SURF_GRIP = 0x80070CD0, SURF_DRIVE = 0x80070CD8;
constexpr uint32_t CAR_GROUND = 0x8008427C;
int sand_type(uint32_t car) {
    uint32_t g = mem_r32(CAR_GROUND + CAR_TRACK_SIZE * car);
    if ((g & 0xFF000000) != 0x80000000) return -1;
    return (mem_r16(g) >> 1) & 3;
}
int car_section(uint32_t car) {
    uint32_t base = mem_r32(TRACK_SECTIONS), off = mem_r32(CAR_TRACK + CAR_TRACK_SIZE * car);
    if ((base & 0xFF000000) != 0x80000000 || off >= 0x100000) return -1;
    return sec_index(off);
}

void sand_log(uint32_t car) {
    static int last[NCARS] = {};
    static bool on = getenv("DD2_SANDLOG") != nullptr;
    if (!on || car >= NCARS) return;
    int t = sand_type(car), s = car_section(car);
    int key = t * 100000 + s;
    if (key == last[car]) return;
    last[car] = key;
    rt_log(0, "sand: track %d car %u surface %d section %d", (int)mem_r32(TRACK_TYPE), car, t, s);
}

constexpr int CHALK_CANYON = 2;                        // track type
constexpr int PIT_FIRST = 195, PIT_LAST = 240;         // sections: the jump's landing and its sand
int32_t sand_grip = 3072, sand_drive = 4096;          // the road's own: 4096, 4096

// Runs `orig` with the sand entries raised when the car is in the sand pit.
void with_sand_grip(CPU* c, RecompFunc orig) {
    static bool tuned = false;
    if (!tuned) {
        tuned = true;
        if (const char* e = getenv("DD2_SAND_TUNE")) sscanf(e, "%d,%d", &sand_grip, &sand_drive);
    }
    uint32_t car = c->r[4];
    int s = car < NCARS && g_in_race && (int32_t)mem_r32(TRACK_TYPE) == CHALK_CANYON ? car_section(car) : -1;
    if (!g_cfg.sand_grip || s < PIT_FIRST || s > PIT_LAST || sand_type(car) != 1) { orig(c); return; }
    uint32_t g = mem_r32(SURF_GRIP + 4), d = mem_r32(SURF_DRIVE + 4);
    mem_w32(SURF_GRIP + 4, (uint32_t)std::max<int32_t>((int32_t)g, sand_grip));
    mem_w32(SURF_DRIVE + 4, (uint32_t)std::max<int32_t>((int32_t)d, sand_drive));
    orig(c);
    mem_w32(SURF_GRIP + 4, g);
    mem_w32(SURF_DRIVE + 4, d);
}
}  // namespace

extern "C" void hook_car_physics(CPU* c, RecompFunc orig) {
    sand_log(c->r[4]);
    with_sand_grip(c, orig);
}

extern "C" void hook_car_slide_stop(CPU* c, RecompFunc orig) { with_sand_grip(c, orig); }

// ---- autosave ---------------------------------------------------------------
// The game's "Save Game" builds a 0x3030 record (GENERAL 0x801E777C, 6520
// bytes: championship, league, records, names) and the card writer (main
// 0x8005C040) stores a 0x200-byte header (title + icon) and 0x1E00 bytes. The same
// file is written here, as "BASCUS-94350AUTOSAVE", whenever the record
// changes after a championship race; it loads through the game's own menu.
bool mc_host_write(const std::string& name, const uint8_t* data, size_t len);
bool mc_host_read(const std::string& name, std::vector<uint8_t>& out);
bool mc_host_busy();
const std::string& mc_path();

namespace {
const char* kSaveName = "AUTOSAVE";
bool armed = false;            // a championship race finished this session
std::vector<uint8_t> last_written, pending;
int stable = 0;
bool backed_up = false;

void build_record(std::vector<uint8_t>& r) {
    // GENERAL 0x801E777C(buf, 0x3030): halfword globals, then four tables.
    static const uint32_t g16[] = {0x80079748, 0x80079744, 0x80079750, 0x8007974C, 0x80079758, 0x8007975C,
                                   0x80079760, 0x80079764, 0, 0x80079768, 0x8007179C, 0x8007179E, 0x800717AC,
                                   0x800717AE, 0x800717BC, 0x800717BE, 0x8007976C, 0x80079770, 0x80079BEC,
                                   0x80079C48, 0x80079A54, 0x80079B28, 0x80079C40, 0x8007985C, 0x80079860,
                                   0x80079864, 0x80079868, 0x800798A4, 0x800798A8};
    r.assign(0x1E00, 0);
    auto w16 = [&](int o, uint32_t v) { r[o] = (uint8_t)v; r[o + 1] = (uint8_t)(v >> 8); };
    w16(0, 0x3030);
    for (int i = 0; i < 29; i++)
        w16(2 + 2 * i, g16[i] ? mem_r16(g16[i]) : (uint32_t)(int32_t)(int8_t)mem_r8(0x8008C489));
    auto copy = [&](int off, uint32_t src, uint32_t n) {
        for (uint32_t k = 0; k < n; k++) r[off + k] = (uint8_t)mem_r8(src + k);
    };
    copy(60, 0x800942C8, 5 * 0x3AC);
    copy(4760, 0x8007F2F8, 20 * 0x36);
    copy(5840, 0x80090B4C, 10 * 12);
    copy(5960, 0x8007152C, 7 * 80);   // ends at 6520 (SAVE_DATA)
}

// Card file header as built by main 0x8005C100: "SC", icon flags, the
// Shift-JIS title "ＤＤ２　<name>", the icon palette and 16x16 bitmap (GENERAL).
void build_header(std::vector<uint8_t>& h, const char* name) {
    h.assign(0x200, 0);
    const uint8_t start[12] = {'S', 'C', 0x11, 0x01, 0x82, 0x63, 0x82, 0x63, 0x82, 0x51, 0x81, 0x40};
    memcpy(h.data(), start, 12);
    size_t n = strlen(name);
    for (size_t i = 0; i < n; i++) {
        h[12 + 2 * i] = 0x82;
        h[13 + 2 * i] = (uint8_t)(name[i] + 31);
    }
    h[14 + 2 * n] = 0x81;
    h[15 + 2 * n] = 0x40;
    for (int i = 0; i < 32; i++) h[0x60 + i] = (uint8_t)mem_r8(0x801ECA04 + i);
    for (int i = 0; i < 128; i++) h[0x80 + i] = (uint8_t)mem_r8(0x801EC984 + i);
}

// Overlay at 0x801C4000: 1 FRONTEND.BIN ("ZZZZPAD1"), 2 RESULTS.BIN
// ("REDCROSS", shown after every championship race), 0 a race.
int overlay_kind() {
    uint32_t a = mem_r32(0x801C4000), b = mem_r32(0x801C4004);
    if (a == 0x5A5A5A5A && b == 0x31444150) return 1;
    if (a == 0x43444552 && b == 0x53534F52) return 2;
    return 0;
}

bool general_loaded() {
    // GENERAL.BIN starts with its overlay tag "ZZZZPAD4"
    return mem_r32(0x801E0000) == 0x5A5A5A5A && mem_r32(0x801E0004) == 0x34444150;
}
}  // namespace

bool gameplay_front_end() { return overlay_kind() != 0; }

bool gameplay_menus_active() { return overlay_kind() != 0 || mem_r32(PIT_MODE) != 0; }

void gameplay_race_end() {
    if ((int32_t)mem_r32(RACE_TYPE) == 4) {
        armed = true;
        stable = 0;
        pending.clear();
    }
}

void autosave_tick() {
    static int tick = 0;
    if (++tick % 30) return;   // twice a second
    int ov = overlay_kind();
    bool champ = (int32_t)mem_r32(RACE_TYPE) == 4;
    if (ov == 2 && champ) armed = true;   // results of a championship race
    static const bool dbg = getenv("DD2_ASLOG") != nullptr;
    if (dbg)
        rt_log(0, "autosave: armed %d overlay %d busy %d type %d general %d stable %d", armed, ov, mc_host_busy(),
               (int32_t)mem_r32(RACE_TYPE), general_loaded(), stable);
    if (!g_cfg.autosave || !armed || ov == 0 || mc_host_busy()) return;
    if (!champ || !general_loaded()) return;
    std::vector<uint8_t> rec;
    build_record(rec);
    if (rec == last_written) return;
    // wait until the results screens have finished updating the tables
    if (rec != pending) { pending = rec; stable = 0; return; }
    if (++stable < 4) return;
    if (!backed_up) {
        std::error_code ec;
        std::filesystem::copy_file(mc_path(), mc_path() + ".bak", std::filesystem::copy_options::overwrite_existing, ec);
        backed_up = true;
    }
    std::vector<uint8_t> file;
    build_header(file, kSaveName);
    file.insert(file.end(), rec.begin(), rec.end());
    if (mc_host_write(std::string("BASCUS-94350") + kSaveName, file.data(), file.size())) {
        last_written = rec;
        rt_log(0, "autosave: championship progress written to the memory card");
        gameplay_notify("Progress saved");
    } else {
        rt_log(0, "autosave: memory card full");
        gameplay_notify("Autosave failed: memory card full");
        armed = false;
    }
}

// ---- controller feedback ------------------------------------------------------
namespace {
struct Fb {
    int32_t dmg = -1, speed = 0;
    uint32_t pos[3] = {};
    int still = 0;
    float impact = 0, scrape = 0, kick = 0;
} fb;
}  // namespace

void feedback_tick(Feedback& out) {
    out = Feedback{};
    if (!g_in_race || overlay_kind() != 0) { fb = Fb{}; return; }   // races only (not results)
    uint32_t car = car_addr(0);
    int32_t dmg = damage_sum(0), speed = (int32_t)mem_r32(car + CAR_SPEED);
    uint32_t pos[3] = {mem_r32(car + CAR_POS), mem_r32(car + CAR_POS + 4), mem_r32(car + CAR_POS + 8)};
    bool moved = memcmp(pos, fb.pos, sizeof pos) != 0;
    memcpy(fb.pos, pos, sizeof pos);
    fb.still = moved ? 0 : fb.still + 1;
    bool paused = fb.still > 3 || mem_r32(PIT_MODE) != 0;
    if (fb.dmg >= 0 && dmg > fb.dmg) {
        float hit = std::min(1.0f, (dmg - fb.dmg) / 260.0f);
        fb.impact = std::max(fb.impact, 0.35f + 0.65f * hit);
        fb.kick = std::max(fb.kick, hit);
    }
    // sudden loss of speed without damage: a scrape along a wall or a car
    int32_t dv = fb.speed - speed;
    if (dv > 12 && fb.dmg >= 0) fb.scrape = std::max(fb.scrape, std::min(0.7f, dv / 60.0f));
    fb.dmg = dmg;
    fb.speed = speed;
    if (paused) { fb.impact = fb.scrape = fb.kick = 0; out.paused = true; return; }
    float sp = std::clamp(std::abs(speed) / 560.0f, 0.0f, 1.0f);
    out.strong = std::max(fb.impact, fb.scrape * 0.6f);
    out.weak = std::max({fb.impact * 0.8f, fb.scrape, 0.05f + 0.10f * sp});
    out.speed = sp;
    out.kick = fb.kick;
    out.damage = std::clamp(dmg / 6000.0f, 0.0f, 1.0f);
    out.in_race = true;
    fb.impact *= 0.80f;
    fb.scrape *= 0.75f;
    fb.kick *= 0.85f;
    if (fb.impact < 0.02f) fb.impact = 0;
    if (fb.scrape < 0.02f) fb.scrape = 0;
    if (fb.kick < 0.02f) fb.kick = 0;
}
