// Gameplay options: AI difficulty, automatic pit repair, championship
// autosave, and the controller feedback (rumble, adaptive triggers) derived
// from the player's car. Addresses: docs/REVERSING.md ("Cars", "Pit stop",
// "Saves").
#include <algorithm>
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
int32_t ai_raw[NCARS], ai_written[NCARS];
bool ai_valid[NCARS], ai_grip_done[NCARS];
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
}  // namespace

void gameplay_race_start() {
    pl_valid = false;
    memset(ai_valid, 0, sizeof ai_valid);
    memset(ai_grip_done, 0, sizeof ai_grip_done);
}

extern "C" void hook_ai_controls(CPU* c, RecompFunc orig) {
    uint32_t car = c->r[4] & 0xFF;
    if (car >= NCARS) { orig(c); return; }
    uint32_t thr = car_addr(car) + CAR_THROTTLE;
    if (ai_valid[car] && (int32_t)mem_r32(thr) == ai_written[car]) mem_w32(thr, (uint32_t)ai_raw[car]);
    orig(c);
    float kt, kg;
    ai_factors(kt, kg);
    if (!ai_grip_done[car]) {
        ai_grip_done[car] = true;
        uint32_t ga = car_addr(car) + CAR_GRIP;
        int32_t g = (int32_t)mem_r32(ga);
        if (g > 0 && kg != 1.0f) mem_w32(ga, (uint32_t)(int32_t)std::lround(g * kg));
    }
    int32_t raw = (int32_t)mem_r32(thr);
    int32_t w = (int32_t)std::lround(raw * kt);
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
