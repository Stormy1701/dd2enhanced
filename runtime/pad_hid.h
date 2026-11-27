// PlayStation controllers over raw HID (pad_hid.cpp).
#pragma once
#include <cstdint>

struct HidPadState {
    enum Kind { NONE = 0, DS4 = 1, DUALSENSE = 2 };
    enum : uint32_t {
        CROSS = 1u << 0, CIRCLE = 1u << 1, SQUARE = 1u << 2, TRIANGLE = 1u << 3,
        L1 = 1u << 4, R1 = 1u << 5, L3 = 1u << 6, R3 = 1u << 7,
        SHARE = 1u << 8, OPTIONS = 1u << 9, PS = 1u << 10, TOUCHPAD = 1u << 11,
        UP = 1u << 12, DOWN = 1u << 13, LEFT = 1u << 14, RIGHT = 1u << 15,
    };
    bool connected = false;
    int kind = NONE;
    float lx = 0, ly = 0, rx = 0, ry = 0;   // -1..1, y up
    float lt = 0, rt = 0;                   // 0..1
    uint32_t buttons = 0;
};

// One adaptive-trigger effect (DualSense).
struct TriggerFx {
    enum Mode { OFF, FEEDBACK, VIBRATION } mode = OFF;
    int start = 0;       // zone 0-9 where it begins
    int strength = 1;    // 1-8
    int frequency = 0;   // VIBRATION: Hz
    bool operator==(const TriggerFx& o) const {
        return mode == o.mode && start == o.start && strength == o.strength && frequency == o.frequency;
    }
};

struct HidPadOutput {
    float strong = 0, weak = 0;    // rumble 0..1 (low / high frequency motor)
    bool triggers = false;         // send trigger effects (DualSense)
    TriggerFx l2, r2;
    uint32_t rgb = 0x1060FF;       // light bar 0xBBGGRR
};

void hidpad_poll(HidPadState& out);
void hidpad_output(const HidPadOutput& o);
void hidpad_shutdown();
