// In-game settings menu: opened with the pad's Back / View / Create button
// (or Esc / F1), drawn over the paused game with the HD overlay's vector font.
// Settings take effect at once and are written to dd2recomp.ini on close.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include "rt.h"
#include "ui.h"

void config_save_features(const std::string& path);

namespace {

bool open_ = false;
int cur = 0;
bool confirm_exit = false;
int confirm_sel = 1;   // 0 Yes, 1 No
bool dirty = false;

struct Toast { std::string text; int frames; };
Toast toast{"", 0};

struct Row {
    const char* label;
    const char* help;
    std::vector<const char*> values;   // empty: an action
    int* ival;
    bool* bval;
};

int vib_step() { return std::clamp((g_cfg.vibration + 12) / 25, 0, 4); }

std::vector<Row> rows() {
    static int vib, diff, cu, prompts;
    vib = vib_step();
    diff = g_cfg.ai_difficulty;
    cu = g_cfg.catch_up;
    prompts = g_cfg.prompts;
    return {
        {"Resume", "Back to the game.", {}, nullptr, nullptr},
        {"AI Difficulty", "How hard the computer drivers push. Medium is the game's own setting.",
         {"Easy", "Medium", "Hard"}, &diff, nullptr},
        {"AI Catch-Up", "Wrecking Racing: drivers far ahead of you ease off, drivers far behind push harder. Experimental.",
         {"Off", "Mild", "Strong"}, &cu, nullptr},
        {"AI Pit Stops", "Computer drivers with a flashing damage arrow pull into the pits once a race to be repaired. Experimental.",
         {"Off", "On"}, nullptr, &g_cfg.ai_pits},
        {"Pit Stop Repair", "Automatic: driving into the pits repairs every part of the car at once.",
         {"Manual", "Automatic"}, nullptr, &g_cfg.auto_repair},
        {"Chalk Canyon Sand", "Firmer: more grip in the sand at the first jump, so a car that lands in it can drive out.",
         {"Original", "Firmer"}, nullptr, &g_cfg.sand_grip},
        {"Autosave", "Championship progress is saved to the memory card (file AUTOSAVE) after each race.",
         {"Off", "On"}, nullptr, &g_cfg.autosave},
        {"Speed Units", "Speed shown on the race HUD.", {"MPH", "KPH"}, nullptr, &g_cfg.speed_kph},
        {"Opponent Car Detail", "Full: every car is drawn with its full-detail model at any distance.",
         {"Original", "Full"}, nullptr, &g_cfg.full_detail_cars},
        {"Vibration", "Controller rumble for crashes, scrapes and the engine.",
         {"Off", "25%", "50%", "75%", "100%"}, &vib, nullptr},
        {"Adaptive Triggers", "DualSense: resistance on throttle and brake, kick-back on impacts.",
         {"Off", "On"}, nullptr, &g_cfg.trigger_effects},
        {"Button Prompts", "Controller buttons shown in menus. Auto follows the pad you use.",
         {"Auto", "Xbox", "PlayStation"}, &prompts, nullptr},
        {"Exit Game", "Quit to the desktop. Unsaved progress since the last save is lost.", {}, nullptr, nullptr},
    };
}

void apply(int row, int value) {
    switch (row) {
    case 1: g_cfg.ai_difficulty = value; break;
    case 2: g_cfg.catch_up = value; break;
    case 3: g_cfg.ai_pits = value != 0; break;
    case 4: g_cfg.auto_repair = value != 0; break;
    case 5: g_cfg.sand_grip = value != 0; break;
    case 6: g_cfg.autosave = value != 0; break;
    case 7: g_cfg.speed_kph = value != 0; break;
    case 8: g_cfg.full_detail_cars = value != 0; break;
    case 9: g_cfg.vibration = value * 25; break;
    case 10: g_cfg.trigger_effects = value != 0; break;
    case 11: g_cfg.prompts = value; break;
    }
    dirty = true;
}

int value_of(const Row& r) { return r.ival ? *r.ival : r.bval ? (*r.bval ? 1 : 0) : 0; }

void close_menu() {
    open_ = false;
    confirm_exit = false;
    if (dirty) config_save_features("dd2recomp.ini");
    dirty = false;
    g_ui.clear();
}

uint32_t rgba(int r, int g, int b, int a = 255) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

void add(UiItem::Kind k, float x0, float y0, float x1, float y1, float r, uint32_t c0, uint32_t c1) {
    UiItem it;
    it.kind = k; it.x0 = x0; it.y0 = y0; it.x1 = x1; it.y1 = y1; it.r = r; it.c0 = c0; it.c1 = c1;
    g_ui.push_back(it);
}
void text(const std::string& s, float x, float y, float cap, uint32_t c0, uint32_t c1, int align, float shadow = 0) {
    UiItem it;
    it.kind = UiItem::TEXT; it.x0 = x; it.y0 = y; it.r = cap; it.c0 = c0; it.c1 = c1; it.align = align;
    it.shadow = shadow; it.text = s;
    g_ui.push_back(it);
}

}  // namespace

// A controller face button glyph: which = 0 accept (A / Cross), 1 back (B / Circle).
float ui_button_glyph(int which, float cx, float cy, float r) {
    int style = prompt_style();
    if (style == 1) {
        uint32_t col = which == 0 ? rgba(84, 182, 62) : rgba(214, 58, 52);
        add(UiItem::DISC, cx, cy, 0, 0, r, col, col);
        text(which == 0 ? "A" : "B", cx, cy, r * 1.05f, rgba(255, 255, 255), rgba(255, 255, 255), 0);
    } else {
        uint32_t base = rgba(34, 36, 44);
        add(UiItem::DISC, cx, cy, 0, 0, r, base, base);
        if (which == 0) {
            uint32_t c = rgba(124, 168, 255);
            float d = r * 0.42f;
            add(UiItem::LINE, cx - d, cy - d, cx + d, cy + d, r * 0.22f, c, c);
            add(UiItem::LINE, cx - d, cy + d, cx + d, cy - d, r * 0.22f, c, c);
        } else {
            uint32_t c = rgba(255, 102, 112);
            add(UiItem::DISC, cx, cy, 0, 0, r * 0.52f, c, c);
            add(UiItem::DISC, cx, cy, 0, 0, r * 0.31f, base, base);
        }
    }
    return r * 2;
}

int prompt_style() {
    if (g_cfg.prompts == 1 || g_cfg.prompts == 2) return g_cfg.prompts;
    static int last = 1;
    int t = input_active_pad_type();
    if (t == 1 || t == 2) last = t;
    return last;
}

bool ingame_menu_open() { return open_; }

bool ingame_menu_update(const MenuInput& in) {
    if (!open_) {
        if (in.toggle) {
            open_ = true;
            cur = 0;
            confirm_exit = false;
        }
        return open_;
    }
    std::vector<Row> rs = rows();
    if (confirm_exit) {
        if (in.left || in.right || in.up || in.down) confirm_sel ^= 1;
        if (in.back || in.toggle) confirm_exit = false;
        else if (in.accept) {
            if (confirm_sel == 0) {
                close_menu();
                host_request_quit();
                return false;
            }
            confirm_exit = false;
        }
        return true;
    }
    if (in.toggle || in.back) { close_menu(); return false; }
    if (in.up) cur = (cur + (int)rs.size() - 1) % (int)rs.size();
    if (in.down) cur = (cur + 1) % (int)rs.size();
    const Row& r = rs[cur];
    if (!r.values.empty()) {
        int n = (int)r.values.size(), v = value_of(r);
        if (in.left) apply(cur, (v + n - 1) % n);
        if (in.right || in.accept) apply(cur, (v + 1) % n);
    } else if (in.accept) {
        if (cur == 0) { close_menu(); return false; }
        confirm_exit = true;
        confirm_sel = 1;
    }
    return true;
}

void ingame_menu_build() {
    g_ui.clear();
    int W, H;
    ui_output_size(W, H);
    float u = H / 1080.0f;   // layout unit: 1 px at 1080p
    if (open_) {
        std::vector<Row> rs = rows();
        add(UiItem::RECT, 0, 0, (float)W, (float)H, 0, rgba(0, 0, 0, 150), rgba(0, 0, 0, 190));
        float pw = std::min((float)W - 40 * u, 1000 * u);
        float rowh = std::min(56 * u, (H - 330 * u) / rs.size());   // 14 rows still fit at 16:9
        float ph = 150 * u + rowh * rs.size() + 150 * u;
        float px = (W - pw) * 0.5f, py = (H - ph) * 0.5f;
        add(UiItem::RRECT, px + 8 * u, py + 10 * u, px + pw + 8 * u, py + ph + 10 * u, 22 * u, rgba(0, 0, 0, 120), rgba(0, 0, 0, 120));
        add(UiItem::RRECT, px, py, px + pw, py + ph, 22 * u, rgba(36, 40, 52, 245), rgba(14, 16, 22, 245));
        add(UiItem::RECT, px + 40 * u, py + 112 * u, px + pw - 40 * u, py + 116 * u, 0, rgba(255, 122, 24), rgba(255, 122, 24));
        text("SETTINGS", px + 44 * u, py + 66 * u, 40 * u, rgba(255, 255, 255), rgba(255, 170, 70), -1, 3 * u);
        text("Game paused", px + pw - 44 * u, py + 70 * u, 24 * u, rgba(170, 176, 190), rgba(150, 156, 170), 1);
        float y = py + 150 * u;
        for (size_t i = 0; i < rs.size(); i++) {
            const Row& r = rs[i];
            bool sel = (int)i == cur;
            float cy = y + rowh * 0.5f;
            if (sel)
                add(UiItem::RRECT, px + 28 * u, y + 4 * u, px + pw - 28 * u, y + rowh - 4 * u, 12 * u,
                    rgba(255, 122, 24, 230), rgba(196, 72, 8, 230));
            uint32_t tc = sel ? rgba(255, 255, 255) : rgba(214, 220, 232);
            text(r.label, px + 52 * u, cy, 26 * u, tc, tc, -1, sel ? 2 * u : 0);
            if (!r.values.empty()) {
                std::string v = r.values[value_of(r)];
                float vx = px + pw - 190 * u;   // centre of the value column
                text(v, vx, cy, 26 * u, tc, tc, 0);
                if (sel) {
                    float w = ui_text_width(v, 26 * u) * 0.5f + 26 * u;
                    uint32_t ac = rgba(255, 255, 255, 230);
                    add(UiItem::LINE, vx - w, cy, vx - w + 12 * u, cy - 12 * u, 4 * u, ac, ac);
                    add(UiItem::LINE, vx - w, cy, vx - w + 12 * u, cy + 12 * u, 4 * u, ac, ac);
                    add(UiItem::LINE, vx + w, cy, vx + w - 12 * u, cy - 12 * u, 4 * u, ac, ac);
                    add(UiItem::LINE, vx + w, cy, vx + w - 12 * u, cy + 12 * u, 4 * u, ac, ac);
                }
            }
            y += rowh;
        }
        // help line for the selected row
        text(rs[cur].help, W * 0.5f, y + 42 * u, 20 * u, rgba(186, 192, 206), rgba(186, 192, 206), 0);
        // button hints
        float hy = py + ph - 40 * u, hx = px + pw - 52 * u;
        std::string back = "Back", sel = rs[cur].values.empty() ? "Select" : "Change";
        hx -= ui_text_width(back, 22 * u);
        text(back, hx, hy, 22 * u, rgba(230, 234, 242), rgba(230, 234, 242), -1);
        ui_button_glyph(1, hx - 26 * u, hy, 18 * u);
        hx -= 70 * u + ui_text_width(sel, 22 * u);
        text(sel, hx, hy, 22 * u, rgba(230, 234, 242), rgba(230, 234, 242), -1);
        ui_button_glyph(0, hx - 26 * u, hy, 18 * u);
        if (confirm_exit) {
            add(UiItem::RECT, 0, 0, (float)W, (float)H, 0, rgba(0, 0, 0, 120), rgba(0, 0, 0, 120));
            float cw = 640 * u, ch = 250 * u, cx = (W - cw) * 0.5f, cy = (H - ch) * 0.5f;
            add(UiItem::RRECT, cx, cy, cx + cw, cy + ch, 20 * u, rgba(48, 52, 66, 250), rgba(20, 22, 30, 250));
            text("Exit to the desktop?", W * 0.5f, cy + 70 * u, 32 * u, rgba(255, 255, 255), rgba(255, 200, 140), 0);
            const char* opts[2] = {"Yes", "No"};
            for (int k = 0; k < 2; k++) {
                float bx = W * 0.5f + (k == 0 ? -130 : 130) * u, by = cy + 170 * u;
                bool s = k == confirm_sel;
                if (s) add(UiItem::RRECT, bx - 90 * u, by - 30 * u, bx + 90 * u, by + 30 * u, 12 * u, rgba(255, 122, 24), rgba(196, 72, 8));
                else add(UiItem::RRECT, bx - 90 * u, by - 30 * u, bx + 90 * u, by + 30 * u, 12 * u, rgba(70, 74, 88), rgba(50, 54, 66));
                text(opts[k], bx, by, 26 * u, rgba(255, 255, 255), rgba(255, 255, 255), 0);
            }
        }
    }
    if (toast.frames > 0) {
        float a = std::min(1.0f, toast.frames / 30.0f);
        float tw = ui_text_width(toast.text, 24 * u) + 60 * u, th = 56 * u;
        float tx = W - tw - 40 * u, ty = H - th - 40 * u;
        add(UiItem::RRECT, tx, ty, tx + tw, ty + th, 14 * u, rgba(20, 22, 30, (int)(220 * a)), rgba(10, 12, 16, (int)(220 * a)));
        add(UiItem::RECT, tx + 14 * u, ty + th - 8 * u, tx + tw - 14 * u, ty + th - 5 * u, 0, rgba(255, 122, 24, (int)(255 * a)),
            rgba(255, 122, 24, (int)(255 * a)));
        text(toast.text, tx + 30 * u, ty + th * 0.45f, 24 * u, rgba(255, 255, 255, (int)(255 * a)), rgba(230, 234, 242, (int)(255 * a)), -1);
    }
}

void ui_toast(const std::string& t) { toast = {t, 180}; }

void ui_toast_tick() {
    if (toast.frames > 0) toast.frames--;
}
