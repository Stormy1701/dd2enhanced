// Gameplay options and controller feedback (gameplay.cpp).
#pragma once
#include <string>

void gameplay_race_start();   // race-start zone setup (hooks.cpp)
void gameplay_race_end();     // race-end zone unload (hooks.cpp)
void autosave_tick();         // per vblank
void look_back_tick();        // per vblank (DD2_LOOK_BACK test frames)
// Look-back button held (set by the host's input each poll; false headless).
extern bool g_look_back_held;
// Front end / results / pit menu on screen (the pad's face buttons drive menus).
bool gameplay_menus_active();
// Front end or results screens (FRONTEND.BIN / RESULTS.BIN loaded), not racing.
bool gameplay_front_end();

// Controller feedback for the frame, from the player's car.
struct Feedback {
    bool in_race = false, paused = false;
    float strong = 0, weak = 0;   // rumble 0..1
    float speed = 0;              // 0..1 of top speed
    float kick = 0;               // impact strength this frame (trigger kick-back)
    float damage = 0;             // 0..1 overall damage (light bar)
};
void feedback_tick(Feedback& out);   // once per vblank

// A short on-screen message (windowed build; no-op headless).
void gameplay_notify(const std::string& text);
