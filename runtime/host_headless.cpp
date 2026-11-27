// Headless host: no window or audio. Supports scripted pad input and periodic
// frame dumps for automated boot testing.
#include "rt.h"
#include "render.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

DisplayInfo g_last_display;
void soft_dump_bmp(const char* path, bool whole_vram);

namespace {
uint64_t frame_no;
struct Press { uint64_t frame; uint16_t mask; uint32_t len; };
std::vector<Press> script;
}  // namespace

int g_dump_every = 0;

#ifdef DD2_HEADLESS_ONLY
void host_error_box(const char*) {}
#endif

static uint16_t button_mask(const std::string& n) {
    // Active-low digital pad bit numbers
    static const struct { const char* n; int bit; } map[] = {
        {"select", 0}, {"l3", 1}, {"r3", 2}, {"start", 3}, {"up", 4}, {"right", 5}, {"down", 6}, {"left", 7},
        {"l2", 8}, {"r2", 9}, {"l1", 10}, {"r1", 11}, {"triangle", 12}, {"circle", 13}, {"cross", 14}, {"square", 15}};
    for (auto& m : map) if (n == m.n) return (uint16_t)(1u << m.bit);
    return 0;
}

// "start@300,cross@420+10" : press button at frame for N frames (default 6)
void headless_set_script(const std::string& s) {
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find(',', p);
        std::string item = s.substr(p, e == std::string::npos ? std::string::npos : e - p);
        size_t at = item.find('@');
        if (at != std::string::npos) {
            Press pr;
            pr.mask = button_mask(item.substr(0, at));
            std::string rest = item.substr(at + 1);
            size_t plus = rest.find('+');
            pr.frame = std::stoull(rest.substr(0, plus));
            pr.len = plus == std::string::npos ? 6 : (uint32_t)std::stoul(rest.substr(plus + 1));
            script.push_back(pr);
        }
        if (e == std::string::npos) break;
        p = e + 1;
    }
}

bool headless_has_script() { return !script.empty(); }

uint16_t headless_buttons() {
    uint16_t m = 0;
    for (auto& p : script)
        if (frame_no >= p.frame && frame_no < p.frame + p.len) m |= p.mask;
    return m;
}

void headless_frame() {
    frame_no++;
    if (g_dump_every && frame_no % (uint64_t)g_dump_every == 0) {
        char name[64];
        snprintf(name, sizeof name, "frame_%05llu.bmp", (unsigned long long)frame_no);
        soft_dump_bmp(name, false);
        snprintf(name, sizeof name, "vram_%05llu.bmp", (unsigned long long)frame_no);
        soft_dump_bmp(name, true);
    }
}

void headless_pad_read(int port, uint8_t* out, int maxlen, int* len) {
    if (port != 0 || maxlen < 4) { out[0] = 0xFF; *len = 1; return; }
    // Debug: DD2_FAKE_NEGCON=F,I,II reports a NeGcon from frame F on (I/II analogue 0-255).
    if (const char* e = getenv("DD2_FAKE_NEGCON")) {
        unsigned long long f0 = 0;
        int i = 0, ii = 0;
        if (sscanf(e, "%llu,%d,%d", &f0, &i, &ii) == 3 && maxlen >= 8) {
            // before F the script's buttons drive it (cross = I, square = II)
            uint16_t p = headless_buttons();
            uint16_t b = (uint16_t)~(p & 0x00F8);   // start + d-pad keep their bits
            if (p & (1u << 12)) b &= (uint16_t)~(1u << 12);   // triangle -> B
            if (p & (1u << 13)) b &= (uint16_t)~(1u << 13);   // circle -> A
            bool late = frame_no >= f0;
            out[0] = 0x00; out[1] = 0x23; out[2] = (uint8_t)b; out[3] = (uint8_t)(b >> 8);
            out[4] = 128;
            // like the pad layer: pressed past the dead zone, travel passed on
            extern float g_pad_throttle, g_pad_brake;
            g_pad_throttle = late && i > 0 ? i / 255.0f : 1.0f;
            g_pad_brake = late && ii > 0 ? ii / 255.0f : 1.0f;
            out[5] = late ? (i > 5 ? 255 : 0) : (p & (1u << 14)) ? 255 : 0;
            out[6] = late ? (ii > 5 ? 255 : 0) : (p & (1u << 15)) ? 255 : 0;
            out[7] = 0;
            *len = 8;
            return;
        }
    }
    uint16_t pressed = headless_buttons();
    uint16_t b = (uint16_t)~pressed;
    out[0] = 0x00;           // status OK
    out[1] = 0x41;           // digital pad
    out[2] = (uint8_t)b;
    out[3] = (uint8_t)(b >> 8);
    *len = 4;
}

#ifdef DD2_HEADLESS_ONLY
void host_init(int) {}
bool host_quit_requested() { return false; }
void host_frame(bool) { headless_frame(); }
void host_pad_read(int port, uint8_t* out, int maxlen, int* len) { headless_pad_read(port, out, maxlen, len); }
#endif

#ifdef DD2_HEADLESS_ONLY
void gameplay_notify(const std::string& t) { rt_log(0, "%s", t.c_str()); }
#endif
