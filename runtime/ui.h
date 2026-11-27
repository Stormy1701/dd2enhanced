// Runtime UI drawn over the game's picture (in-game settings menu, toasts).
#pragma once
#include <string>
#include <vector>
#include "hud_hd.h"

extern std::vector<UiItem> g_ui;           // drawn over every presented frame (output pixels)
void ui_redraw();                          // present the last frame again with g_ui on top
float ui_text_width(const std::string& s, float cap);
void ui_output_size(int& w, int& h);

// ---- in-game settings menu (ingame_menu.cpp) ----
struct MenuInput {
    bool up, down, left, right, accept, back, toggle;   // edge-triggered
};
bool ingame_menu_open();
// One step of the menu; returns true while it is open (the game is paused).
bool ingame_menu_update(const MenuInput& in);
void ingame_menu_build();                  // fills g_ui (empty when closed)
// Button prompt style in effect: 1 Xbox, 2 PlayStation (setting, or the pad used last).
int prompt_style();
int input_active_pad_type();               // 0 keyboard / none, 1 XInput, 2 PlayStation (HID)
void host_request_quit();
// A short message shown for a few seconds (e.g. "Progress saved").
void ui_toast(const std::string& text);
void ui_toast_tick();                      // per presented frame
