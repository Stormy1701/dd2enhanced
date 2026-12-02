// Controller input: XInput + keyboard, fully remappable, presented to the game
// either as a NeGcon (analogue twist steering and analogue I/II/L buttons,
// which DD2 supports natively) or as a digital pad.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include "rt.h"
#include "gameplay.h"
#include "pad_hid.h"
#include "ui.h"

namespace {

std::map<std::string, std::string> cfg;   // "section.key" -> value

const char* kDefaultIni = R"INI(; Destruction Derby 2 recomp settings
; Most of these can be changed in the launcher shown at startup.
[game]
; Path to the .cue or .chd of your Destruction Derby 2 (USA) disc image. Leave empty to
; search next to the exe and up to two folders above it (plus their subfolders).
disc=
skip_intro=0             ; 1 = skip the intro FMV
ai_difficulty=1          ; computer drivers: 0 easy, 1 medium (the game's own), 2 hard
catch_up=1               ; experimental AI catch-up (Wrecking Racing): 0 off (the game's own), 1 mild, 2 strong
ai_pits=1                ; experimental: computer drivers with a flashing damage arrow make one pit stop per race
auto_repair=0            ; 1 = a pit stop repairs the whole car at once
sand_grip=1              ; 1 = Chalk Canyon: firmer sand in the pit at the first jump (0 = the game's own)
autosave=1               ; 1 = championship progress saved to the memory card (file AUTOSAVE) after each race
speed_units=kph          ; race HUD speed: kph or mph (the game's own)

[launcher]
show=1                   ; 1 = show the settings launcher at startup (or run with --launcher)

[video]
render_width=2560        ; internal resolution (2560x1440 = 1440p)
render_height=1440
window_width=0           ; 0 = fit to monitor
window_height=0
fullscreen=0             ; F11 toggles borderless fullscreen
widescreen=1             ; 16:9 field of view and presentation
hud=1                    ; widescreen HUD: 1 = 4:3 centred, 2 = pulled to the screen edges, 0 = stretched
hud_style=1              ; race HUD: 1 = HD (redrawn at output resolution), 0 = original PS1 artwork
menu_style=1             ; menu, results and race message text: 1 = HD vector font, 0 = original PS1 font
menu_art=1               ; HD artwork from the hd folder next to the exe (menus, buttons, loading screens); 0 = off
pgxp=1                   ; geometry correction (sub-pixel + perspective-correct textures)
texture_filter=1         ; smooth (bilinear) textures on 3D scenery; 0 = sharp PS1 texels
full_track=1             ; 1 = draw the whole track (no pop-in); 0 = game's own streaming window
draw_distance=2.0        ; with full_track=0: multiplier on the game's far clip distance
full_detail_cars=1       ; 1 = opponents' cars keep their full-detail model at every distance
hd_sky=1                 ; 1 = HD sky in races (hd/sky_<track>.png, needs menu_art=1); 0 = the game's own sky

[input]
; controller = negcon (analogue steering + pressure-sensitive throttle/brake)
;            | digital (standard PlayStation pad)
controller=negcon
vibration=100            ; rumble strength in percent (0 = off)
trigger_effects=1        ; DualSense adaptive triggers (throttle / brake resistance, impacts)
prompts=auto             ; button prompts: auto (pad used last), xbox, playstation
; Xbox pads use XInput; DualSense / DualShock 4 are read directly (USB or Bluetooth)
; and use the same pad.* names (pad.a = Cross, pad.b = Circle, pad.x = Square,
; pad.y = Triangle, pad.back = Create/Share/touchpad, pad.start = Options).
; The pad's Back / View / Create button (or Esc / F1) opens the in-game settings menu.
;
; Bindings: any of
;   pad.a pad.b pad.x pad.y pad.lb pad.rb pad.lt pad.rt pad.back pad.start
;   pad.ls pad.rs pad.dpup pad.dpdown pad.dpleft pad.dpright
;   pad.lx pad.ly pad.rx pad.ry (full axes) or pad.lx- pad.lx+ (half axes)
;   key.<name>: A-Z 0-9 UP DOWN LEFT RIGHT SPACE ENTER SHIFT CTRL TAB BACKSPACE
; Combine alternatives with |
;
; --- NeGcon mode ---
steer=pad.lx
steer_left=key.LEFT
steer_right=key.RIGHT
steer_deadzone=0.08
steer_curve=1.0          ; >1 = finer control near centre
steer_range=1.0          ; 1.0 = full lock at full stick
throttle=pad.rt|key.Z    ; NeGcon I (analogue)
brake=pad.lt|key.X       ; NeGcon II (analogue)
trigger_deadzone=0.02
l=pad.lb|key.C           ; NeGcon L (analogue)
a=pad.y|pad.x|key.A      ; NeGcon A
b=pad.b|key.S            ; NeGcon B
r=pad.rb|key.D           ; NeGcon R
start=pad.start|key.ENTER
look_back=pad.rs|pad.ry-|key.V   ; hold to look behind (both modes; not sent to the game)
up=pad.dpup|pad.ly+|key.UP
down=pad.dpdown|pad.ly-|key.DOWN
left=pad.dpleft
right=pad.dpright
;
; --- digital mode ---
d_cross=pad.a|key.Z
d_circle=pad.b|key.X
d_square=pad.x|key.A
d_triangle=pad.y|key.S
d_l1=pad.lb|key.Q
d_r1=pad.rb|key.W
d_l2=pad.lt|key.E
d_r2=pad.rt|key.R
d_select=key.BACKSPACE
d_start=pad.start|key.ENTER
d_up=pad.dpup|pad.ly+|key.UP
d_down=pad.dpdown|pad.ly-|key.DOWN
d_left=pad.dpleft|pad.lx-|key.LEFT
d_right=pad.dpright|pad.lx+|key.RIGHT

[dev]
unlock_all_tracks=0      ; 1 = every race and bonus track selectable (saved to the memory card if you save)
)INI";

void parse_ini(std::istream& in) {
    std::string line, section;
    while (std::getline(in, line)) {
        size_t sc = line.find(';');
        if (sc != std::string::npos) line.resize(sc);
        auto trim = [](std::string s) {
            size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        };
        line = trim(line);
        if (line.empty()) continue;
        if (line[0] == '[') { section = trim(line.substr(1, line.find(']') - 1)); continue; }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        cfg[section + "." + trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
}

std::string get(const std::string& k, const std::string& def = "") {
    auto it = cfg.find(k);
    return it == cfg.end() ? def : it->second;
}
float getf(const std::string& k, float def) {
    std::string v = get(k);
    return v.empty() ? def : (float)atof(v.c_str());
}

// ---- sources -----------------------------------------------------------
XINPUT_STATE xs;
bool xs_ok;
bool focused = true;

int vk_from_name(const std::string& n) {
    if (n.size() == 1 && ((n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= '0' && n[0] <= '9'))) return n[0];
    static const std::map<std::string, int> m = {
        {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT}, {"SPACE", VK_SPACE},
        {"ENTER", VK_RETURN}, {"SHIFT", VK_SHIFT}, {"CTRL", VK_CONTROL}, {"TAB", VK_TAB},
        {"BACKSPACE", VK_BACK}, {"ESC", VK_ESCAPE}};
    auto it = m.find(n);
    return it == m.end() ? 0 : it->second;
}

float axis(SHORT v) { return std::max(-1.0f, (float)v / 32767.0f); }

// Value of one source: [-1,1] for full axes, [0,1] otherwise.
bool key_held_over(int vk);   // a key that closed the settings menu, not yet released

float source(const std::string& s) {
    if (s.rfind("key.", 0) == 0) {
        int vk = vk_from_name(s.substr(4));
        return (focused && vk && (GetAsyncKeyState(vk) & 0x8000) && !key_held_over(vk)) ? 1.0f : 0.0f;
    }
    if (s.rfind("pad.", 0) != 0 || !xs_ok) return 0.0f;
    std::string n = s.substr(4);
    const XINPUT_GAMEPAD& g = xs.Gamepad;
    int sign = 0;
    if (!n.empty() && (n.back() == '+' || n.back() == '-')) { sign = n.back() == '+' ? 1 : -1; n.pop_back(); }
    float v;
    if (n == "lx") v = axis(g.sThumbLX);
    else if (n == "ly") v = axis(g.sThumbLY);
    else if (n == "rx") v = axis(g.sThumbRX);
    else if (n == "ry") v = axis(g.sThumbRY);
    else if (n == "lt") return g.bLeftTrigger / 255.0f;
    else if (n == "rt") return g.bRightTrigger / 255.0f;
    else {
        static const std::map<std::string, WORD> b = {
            {"a", XINPUT_GAMEPAD_A}, {"b", XINPUT_GAMEPAD_B}, {"x", XINPUT_GAMEPAD_X}, {"y", XINPUT_GAMEPAD_Y},
            {"lb", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"rb", XINPUT_GAMEPAD_RIGHT_SHOULDER},
            {"back", XINPUT_GAMEPAD_BACK}, {"start", XINPUT_GAMEPAD_START},
            {"ls", XINPUT_GAMEPAD_LEFT_THUMB}, {"rs", XINPUT_GAMEPAD_RIGHT_THUMB},
            {"dpup", XINPUT_GAMEPAD_DPAD_UP}, {"dpdown", XINPUT_GAMEPAD_DPAD_DOWN},
            {"dpleft", XINPUT_GAMEPAD_DPAD_LEFT}, {"dpright", XINPUT_GAMEPAD_DPAD_RIGHT}};
        auto it = b.find(n);
        return it != b.end() && (g.wButtons & it->second) ? 1.0f : 0.0f;
    }
    if (sign > 0) return std::max(0.0f, v);
    if (sign < 0) return std::max(0.0f, -v);
    return v;
}

// Max-magnitude of '|'-separated alternatives.
float binding(const std::string& key) {
    std::string spec = get("input." + key);
    float best = 0;
    size_t p = 0;
    while (p <= spec.size()) {
        size_t e = spec.find('|', p);
        std::string s = spec.substr(p, e == std::string::npos ? std::string::npos : e - p);
        if (!s.empty()) {
            float v = source(s);
            if (std::fabs(v) > std::fabs(best)) best = v;
        }
        if (e == std::string::npos) break;
        p = e + 1;
    }
    return best;
}

bool pressed(const std::string& key) { return std::fabs(binding(key)) >= 0.5f; }

uint8_t to_byte(float v) { return (uint8_t)std::clamp((int)std::lround(v * 255.0f), 0, 255); }

}  // namespace

void config_load(const std::string& path) {
    std::istringstream def(kDefaultIni);
    parse_ini(def);
    std::ifstream in(path);
    if (in) {
        std::stringstream ss;
        ss << in.rdbuf();
        in.close();
        std::string text = ss.str();
        std::istringstream user(text);
        parse_ini(user);
        // Older ini files predate the [game] section: add it so the disc path is discoverable.
        if (text.find("[game]") == std::string::npos) {
            std::ofstream out(path, std::ios::app);
            if (out) out << "\n" << R"INI([game]
; Path to the .cue or .chd of your Destruction Derby 2 (USA) disc image. Leave empty to
; search next to the exe and up to two folders above it (plus their subfolders).
disc=
)INI";
        }
    }
    else {
        std::ofstream out(path);
        if (out) out << kDefaultIni;
    }
    g_cfg.disc_path = get("game.disc");
    if (g_cfg.disc_path.size() >= 2 && g_cfg.disc_path.front() == '"' && g_cfg.disc_path.back() == '"')
        g_cfg.disc_path = g_cfg.disc_path.substr(1, g_cfg.disc_path.size() - 2);
    g_cfg.render_width = (int)getf("video.render_width", 2560);
    g_cfg.render_height = (int)getf("video.render_height", 1440);
    g_cfg.widescreen = getf("video.widescreen", 1) != 0;
    g_cfg.pgxp = getf("video.pgxp", 1) != 0;
    g_cfg.texture_filter = getf("video.texture_filter", 1) != 0;
    g_cfg.draw_distance = getf("video.draw_distance", 2.0f);
    g_cfg.full_track = getf("video.full_track", 1) != 0;
    g_cfg.skip_fmv = getf("game.skip_intro", 0) != 0;
    g_cfg.unlock_all_tracks = getf("dev.unlock_all_tracks", 0) != 0;
    g_cfg.ai_difficulty = std::clamp((int)getf("game.ai_difficulty", 1), 0, 2);
    g_cfg.catch_up = std::clamp((int)getf("game.catch_up", 1), 0, 2);
    g_cfg.ai_pits = getf("game.ai_pits", 1) != 0;
    g_cfg.auto_repair = getf("game.auto_repair", 0) != 0;
    g_cfg.sand_grip = getf("game.sand_grip", 1) != 0;
    g_cfg.autosave = getf("game.autosave", 1) != 0;
    g_cfg.speed_kph = get("game.speed_units", "kph") != "mph";
    g_cfg.full_detail_cars = getf("video.full_detail_cars", 1) != 0;
    g_cfg.hd_sky = getf("video.hd_sky", 1) != 0;
    g_cfg.vibration = std::clamp((int)getf("input.vibration", 100), 0, 100);
    g_cfg.trigger_effects = getf("input.trigger_effects", 1) != 0;
    std::string pr = get("input.prompts", "auto");
    g_cfg.prompts = pr == "xbox" ? 1 : pr == "playstation" ? 2 : 0;
}

// Write the in-game settings back to the ini.
void config_save_features(const std::string& path) {
    bool config_set(const std::string&, const std::string&, const std::string&, const std::string&);
    auto b = [](bool v) { return std::string(v ? "1" : "0"); };
    config_set(path, "game", "ai_difficulty", std::to_string(g_cfg.ai_difficulty));
    config_set(path, "game", "catch_up", std::to_string(g_cfg.catch_up));
    config_set(path, "game", "ai_pits", b(g_cfg.ai_pits));
    config_set(path, "game", "auto_repair", b(g_cfg.auto_repair));
    config_set(path, "game", "sand_grip", b(g_cfg.sand_grip));
    config_set(path, "game", "autosave", b(g_cfg.autosave));
    config_set(path, "game", "speed_units", g_cfg.speed_kph ? "kph" : "mph");
    config_set(path, "video", "full_detail_cars", b(g_cfg.full_detail_cars));
    config_set(path, "input", "vibration", std::to_string(g_cfg.vibration));
    config_set(path, "input", "trigger_effects", b(g_cfg.trigger_effects));
    config_set(path, "input", "prompts", g_cfg.prompts == 1 ? "xbox" : g_cfg.prompts == 2 ? "playstation" : "auto");
}

int config_int(const char* key, int def) { return (int)getf(key, (float)def); }
std::string config_str(const char* key, const char* def) { return get(key, def); }

// Change one value in the ini file, keeping its layout and comments; adds
// the key (and section) if missing.
bool config_set(const std::string& path, const std::string& section, const std::string& key, const std::string& value) {
    std::vector<std::string> lines;
    {
        std::ifstream in(path);
        std::string l;
        while (std::getline(in, l)) {
            if (!l.empty() && l.back() == 13) l.pop_back();
            lines.push_back(l);
        }
    }
    auto trim = [](const std::string& s) {
        size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    int sec_start = -1, sec_end = (int)lines.size(), found = -1;
    for (int i = 0; i < (int)lines.size(); i++) {
        std::string t = trim(lines[i]);
        if (!t.empty() && t[0] == '[') {
            if (sec_start >= 0) { sec_end = i; break; }
            if (trim(t.substr(1, t.find(']') - 1)) == section) sec_start = i;
            continue;
        }
        if (sec_start < 0 || t.empty() || t[0] == ';') continue;
        size_t eq = t.find('=');
        if (eq != std::string::npos && trim(t.substr(0, eq)) == key) found = i;
    }
    std::string line = key + "=" + value;
    if (found >= 0) {
        // keep an aligned trailing comment
        const std::string& old = lines[found];
        size_t sc = old.find(';', old.find('='));
        if (sc != std::string::npos) {
            size_t col = std::max(sc, line.size() + 1);
            line += std::string(col - line.size(), ' ') + old.substr(sc);
        }
        lines[found] = line;
    } else if (sec_start >= 0) {
        int at = sec_end;
        while (at > sec_start + 1 && trim(lines[at - 1]).empty()) at--;
        lines.insert(lines.begin() + at, line);
    } else {
        if (!lines.empty() && !trim(lines.back()).empty()) lines.push_back("");
        lines.push_back("[" + section + "]");
        lines.push_back(line);
    }
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    for (auto& l : lines) out << l << '\n';
    cfg[section + "." + key] = value;
    return true;
}

void input_set_focus(bool f) { focused = f; }

namespace {
HidPadState hid;
int xi_index = -1;           // XInput pad in use
int active_type = 0;         // 1 XInput, 2 PlayStation
// Buttons / keys that closed the settings menu: each is hidden from the game
// until it is released. (Waiting for every input to be idle kept the game
// deaf while the throttle trigger or a stick was held.)
WORD held_mask = 0;
std::vector<int> held_keys;
bool kb_toggle = false;

bool any_input(const XINPUT_GAMEPAD& g) {
    return g.wButtons || g.bLeftTrigger > 40 || g.bRightTrigger > 40 || std::abs(g.sThumbLX) > 12000 ||
           std::abs(g.sThumbLY) > 12000 || std::abs(g.sThumbRX) > 12000 || std::abs(g.sThumbRY) > 12000;
}
}  // namespace

namespace {
bool key_held_over(int vk) { return std::find(held_keys.begin(), held_keys.end(), vk) != held_keys.end(); }
SHORT to_short(float v) { return (SHORT)std::clamp((int)std::lround(v * 32767.0f), -32768, 32767); }
}  // namespace

void input_poll() {
    XINPUT_STATE x{};
    bool have_x = false;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++)
        if (XInputGetState(i, &x) == ERROR_SUCCESS) { have_x = true; xi_index = (int)i; break; }
    if (!have_x) xi_index = -1;
    hidpad_poll(hid);
    // Both kinds of pad feed the same virtual pad (XInput layout).
    XINPUT_GAMEPAD g{};
    if (have_x) g = x.Gamepad;
    if (have_x && any_input(x.Gamepad)) active_type = 1;
    if (hid.connected) {
        XINPUT_GAMEPAD h{};
        uint32_t b = hid.buttons;
        auto map = [&](uint32_t bit, WORD w) { if (b & bit) h.wButtons |= w; };
        map(HidPadState::CROSS, XINPUT_GAMEPAD_A); map(HidPadState::CIRCLE, XINPUT_GAMEPAD_B);
        map(HidPadState::SQUARE, XINPUT_GAMEPAD_X); map(HidPadState::TRIANGLE, XINPUT_GAMEPAD_Y);
        map(HidPadState::L1, XINPUT_GAMEPAD_LEFT_SHOULDER); map(HidPadState::R1, XINPUT_GAMEPAD_RIGHT_SHOULDER);
        map(HidPadState::L3, XINPUT_GAMEPAD_LEFT_THUMB); map(HidPadState::R3, XINPUT_GAMEPAD_RIGHT_THUMB);
        map(HidPadState::SHARE, XINPUT_GAMEPAD_BACK); map(HidPadState::TOUCHPAD, XINPUT_GAMEPAD_BACK);
        map(HidPadState::OPTIONS, XINPUT_GAMEPAD_START);
        map(HidPadState::UP, XINPUT_GAMEPAD_DPAD_UP); map(HidPadState::DOWN, XINPUT_GAMEPAD_DPAD_DOWN);
        map(HidPadState::LEFT, XINPUT_GAMEPAD_DPAD_LEFT); map(HidPadState::RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT);
        h.sThumbLX = to_short(hid.lx); h.sThumbLY = to_short(hid.ly);
        h.sThumbRX = to_short(hid.rx); h.sThumbRY = to_short(hid.ry);
        h.bLeftTrigger = (BYTE)std::lround(hid.lt * 255); h.bRightTrigger = (BYTE)std::lround(hid.rt * 255);
        if (any_input(h)) active_type = 2;
        g.wButtons |= h.wButtons;
        auto pick = [](SHORT a, SHORT b2) { return std::abs(b2) > std::abs(a) ? b2 : a; };
        g.sThumbLX = pick(g.sThumbLX, h.sThumbLX); g.sThumbLY = pick(g.sThumbLY, h.sThumbLY);
        g.sThumbRX = pick(g.sThumbRX, h.sThumbRX); g.sThumbRY = pick(g.sThumbRY, h.sThumbRY);
        g.bLeftTrigger = std::max(g.bLeftTrigger, h.bLeftTrigger);
        g.bRightTrigger = std::max(g.bRightTrigger, h.bRightTrigger);
    }
    xs_ok = have_x || hid.connected;
    xs.Gamepad = g;
    held_mask &= g.wButtons;
    held_keys.erase(std::remove_if(held_keys.begin(), held_keys.end(),
                                   [](int vk) { return !(GetAsyncKeyState(vk) & 0x8000); }),
                    held_keys.end());
}

int input_active_pad_type() { return active_type; }

void input_keyboard_toggle() { kb_toggle = true; }

// Edge-triggered menu navigation from the pad and the keyboard.
void input_menu_state(MenuInput& m) {
    const XINPUT_GAMEPAD& g = xs.Gamepad;
    static XINPUT_GAMEPAD last{};
    static bool kb_last[8];
    static int repeat[4];
    auto edge = [&](WORD w) { return (g.wButtons & w) && !(last.wButtons & w); };
    auto key = [&](int i, int vk) {
        bool d = focused && (GetAsyncKeyState(vk) & 0x8000);
        bool e = d && !kb_last[i];
        kb_last[i] = d;
        return e;
    };
    // directions repeat while held (left stick or d-pad)
    bool held[4] = {(g.wButtons & XINPUT_GAMEPAD_DPAD_UP) || g.sThumbLY > 16000,
                    (g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) || g.sThumbLY < -16000,
                    (g.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) || g.sThumbLX < -16000,
                    (g.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) || g.sThumbLX > 16000};
    bool dir[4];
    for (int i = 0; i < 4; i++) {
        if (!held[i]) { repeat[i] = 0; dir[i] = false; continue; }
        dir[i] = repeat[i] == 0 || (repeat[i] > 24 && repeat[i] % 6 == 0);
        repeat[i]++;
    }
    m.up = dir[0] | key(0, VK_UP);
    m.down = dir[1] | key(1, VK_DOWN);
    m.left = dir[2] | key(2, VK_LEFT);
    m.right = dir[3] | key(3, VK_RIGHT);
    m.accept = edge(XINPUT_GAMEPAD_A) | key(4, VK_RETURN) | key(5, VK_SPACE);
    m.back = edge(XINPUT_GAMEPAD_B) | key(6, VK_BACK);
    m.toggle = edge(XINPUT_GAMEPAD_BACK) || kb_toggle;
    kb_toggle = false;
    last = g;
}

// The buttons that closed the menu must not reach the game.
void input_suppress_until_release() {
    held_mask = xs.Gamepad.wButtons;
    held_keys.clear();
    for (int vk : {VK_RETURN, VK_SPACE, VK_ESCAPE, VK_BACK, VK_F1})
        if (GetAsyncKeyState(vk) & 0x8000) held_keys.push_back(vk);
}

void input_set_rumble(float strong, float weak, const TriggerFx& l2, const TriggerFx& r2, uint32_t rgb) {
    float k = g_cfg.vibration / 100.0f;
    strong = std::clamp(strong * k, 0.0f, 1.0f);
    weak = std::clamp(weak * k, 0.0f, 1.0f);
    if (!focused) strong = weak = 0;
    static WORD ls = 0xFFFF, lw = 0xFFFF;
    static int li = -2;
    WORD s16 = (WORD)std::lround(strong * 65535), w16 = (WORD)std::lround(weak * 65535);
    if (xi_index >= 0 && (s16 != ls || w16 != lw || xi_index != li)) {
        XINPUT_VIBRATION v{s16, w16};
        XInputSetState((DWORD)xi_index, &v);
        ls = s16; lw = w16; li = xi_index;
    }
    if (hid.connected) {
        HidPadOutput o;
        o.strong = strong;
        o.weak = weak;
        o.triggers = true;
        bool fx = g_cfg.trigger_effects && focused;
        o.l2 = fx ? l2 : TriggerFx{};
        o.r2 = fx ? r2 : TriggerFx{};
        o.rgb = rgb;
        hidpad_output(o);
    }
}

void input_shutdown() {
    if (xi_index >= 0) {
        XINPUT_VIBRATION v{0, 0};
        XInputSetState((DWORD)xi_index, &v);
    }
    hidpad_shutdown();
}

void input_pad_report(int port, uint8_t* out, int maxlen, int* len) {
    if (port != 0 || maxlen < 8) { out[0] = 0xFF; *len = 1; return; }
    // While the settings menu is open (and until the buttons that closed it are
    // released) the game sees an idle pad.
    XINPUT_GAMEPAD saved = xs.Gamepad;
    if (ingame_menu_open()) xs.Gamepad = XINPUT_GAMEPAD{};
    xs.Gamepad.wButtons &= (WORD)~held_mask;
    struct Restore { XINPUT_GAMEPAD& d; XINPUT_GAMEPAD v; ~Restore() { d = v; } } restore{xs.Gamepad, saved};
    bool keys_ok = focused;
    if (ingame_menu_open()) focused = false;
    struct RestoreF { bool& d; bool v; ~RestoreF() { d = v; } } restore_f{focused, keys_ok};
    g_look_back_held = pressed("look_back");   // camera only (gameplay.cpp), not a PS1 button
    bool negcon = get("input.controller", "negcon") == "negcon";
    if (negcon) {
        float steer = binding("steer");
        steer += binding("steer_right") - binding("steer_left");
        float dz = getf("input.steer_deadzone", 0.08f);
        float mag = std::fabs(steer);
        mag = mag <= dz ? 0.0f : std::min(1.0f, (mag - dz) / (1.0f - dz));
        mag = std::pow(mag, std::max(0.1f, getf("input.steer_curve", 1.0f)));
        mag = std::min(1.0f, mag * getf("input.steer_range", 1.0f));
        steer = steer < 0 ? -mag : mag;
        float tdz = getf("input.trigger_deadzone", 0.02f);
        auto trig = [&](float v) { return v <= tdz ? 0.0f : (v - tdz) / (1.0f - tdz); };
        uint16_t btn = 0xFFFF;
        auto clr = [&](bool on, int bit) { if (on) btn &= (uint16_t)~(1u << bit); };
        clr(pressed("start"), 3);
        clr(pressed("up"), 4);
        clr(pressed("right"), 5);
        clr(pressed("down"), 6);
        clr(pressed("left"), 7);
        // Menus read only the d-pad, not the twist: let the steering keys
        // (and stick) move left / right there too.
        if (gameplay_menus_active()) {
            float s = binding("steer_right") - binding("steer_left");
            float st = binding("steer");
            if (std::fabs(st) > std::fabs(s)) s = st;
            clr(s >= 0.5f, 5);
            clr(s <= -0.5f, 7);
        }
        clr(pressed("r"), 11);
        // Throttle / brake: the game only sees I / II as pressed or not, so
        // they are reported fully pressed past the dead zone and the trigger's
        // travel scales the drive force (gameplay.cpp hook_player_controls).
        float thr = trig(binding("throttle")), brk = trig(binding("brake"));
        extern float g_pad_throttle, g_pad_brake;
        g_pad_throttle = thr > 0 ? std::max(0.12f, thr) : 1.0f;
        g_pad_brake = brk > 0 ? std::max(0.12f, brk) : 1.0f;
        float i_btn = thr > 0 ? 1.0f : 0.0f, ii_btn = brk > 0 ? 1.0f : 0.0f;
        // The game reads a NeGcon's I as Cross (select), II as Square, B as
        // Triangle (back) and A as Circle. In menus (front end, results, pit
        // stop) the pad's face buttons take those places (A select, Y back,
        // B circle, X square) so they match the button prompts; A also
        // accelerates in races.
        bool pad_a = xs_ok && (xs.Gamepad.wButtons & XINPUT_GAMEPAD_A);
        if (pad_a) { i_btn = 1.0f; g_pad_throttle = 1.0f; }
        if (gameplay_menus_active() && xs_ok) {
            WORD w = xs.Gamepad.wButtons;
            clr(w & XINPUT_GAMEPAD_Y, 12);
            clr(w & XINPUT_GAMEPAD_B, 13);
            if (w & XINPUT_GAMEPAD_X) { ii_btn = 1.0f; g_pad_brake = 1.0f; }
            // keyboard and other bindings of A / B still work
            clr(pressed("b") && !(w & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_X)), 12);
            clr(pressed("a") && !(w & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_X)), 13);
        } else {
            clr(pressed("b"), 12);
            clr(pressed("a"), 13);
        }
        out[0] = 0x00;
        out[1] = 0x23;                        // NeGcon
        out[2] = (uint8_t)btn;
        out[3] = (uint8_t)(btn >> 8);
        out[4] = (uint8_t)std::clamp((int)std::lround(128.0f + steer * 127.0f), 0, 255);   // twist
        out[5] = to_byte(i_btn);                                                              // I
        out[6] = to_byte(ii_btn);                                                             // II
        out[7] = to_byte(binding("l"));                                                       // L
        *len = 8;
        return;
    }
    static const char* names[16] = {"d_select", nullptr, nullptr, "d_start", "d_up", "d_right", "d_down", "d_left",
                                    "d_l2", "d_r2", "d_l1", "d_r1", "d_triangle", "d_circle", "d_cross", "d_square"};
    uint16_t btn = 0xFFFF;
    for (int bit = 0; bit < 16; bit++)
        if (names[bit] && pressed(names[bit])) btn &= (uint16_t)~(1u << bit);
    out[0] = 0x00;
    out[1] = 0x41;
    out[2] = (uint8_t)btn;
    out[3] = (uint8_t)(btn >> 8);
    *len = 4;
}
