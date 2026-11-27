// PlayStation controllers over raw HID (Windows does not expose them through
// XInput): DualSense, DualSense Edge and DualShock 4, USB or Bluetooth.
// Reads sticks/buttons/analogue triggers and drives rumble, the DualSense
// adaptive triggers and the light bar.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <hidsdi.h>
#include <setupapi.h>
#include <algorithm>
#include <cstring>
#include <string>
#include "pad_hid.h"
#include "rt.h"

namespace {

struct Dev {
    HANDLE h = INVALID_HANDLE_VALUE;
    int kind = 0;            // HidPad::DS4 / DUALSENSE
    bool bt = false;
    int in_len = 0, out_len = 0;
    OVERLAPPED rd{}, wr{};
    uint8_t rbuf[128]{};
    bool reading = false, writing = false;
    uint8_t wbuf[128]{};
    uint8_t seq = 0;
    bool full_reports = false;   // BT: extended reports enabled
    HidPadState st{};
    uint8_t last_out[128]{};
    DWORD last_out_tick = 0;
} dev;

DWORD next_scan = 0;

uint32_t crc32_table[256];
void crc_init() {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc32_table[i] = c;
    }
}
uint32_t crc32(uint32_t crc, const uint8_t* p, size_t n) {
    crc = ~crc;
    while (n--) crc = crc32_table[(crc ^ *p++) & 255] ^ (crc >> 8);
    return ~crc;
}

void close_dev() {
    if (dev.h != INVALID_HANDLE_VALUE) {
        CancelIo(dev.h);
        CloseHandle(dev.h);
    }
    if (dev.rd.hEvent) CloseHandle(dev.rd.hEvent);
    if (dev.wr.hEvent) CloseHandle(dev.wr.hEvent);
    dev = Dev{};
}

bool try_open(const wchar_t* path) {
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    HIDD_ATTRIBUTES a{sizeof a};
    int kind = 0;
    if (HidD_GetAttributes(h, &a) && a.VendorID == 0x054C) {
        if (a.ProductID == 0x0CE6 || a.ProductID == 0x0DF2) kind = HidPadState::DUALSENSE;
        else if (a.ProductID == 0x05C4 || a.ProductID == 0x09CC || a.ProductID == 0x0BA0) kind = HidPadState::DS4;
    }
    PHIDP_PREPARSED_DATA pp = nullptr;
    HIDP_CAPS caps{};
    if (!kind || !HidD_GetPreparsedData(h, &pp)) { CloseHandle(h); return false; }
    HidP_GetCaps(pp, &caps);
    HidD_FreePreparsedData(pp);
    if (caps.UsagePage != 1 || (caps.Usage != 5 && caps.Usage != 4)) { CloseHandle(h); return false; }
    dev.h = h;
    dev.kind = kind;
    dev.in_len = caps.InputReportByteLength;
    dev.out_len = caps.OutputReportByteLength;
    dev.bt = kind == HidPadState::DUALSENSE ? dev.in_len > 64 : dev.in_len > 64;
    dev.rd.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dev.wr.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (kind == HidPadState::DS4 && dev.bt) {
        // Reading feature report 0x02 switches a Bluetooth DS4 to full (0x11) reports.
        uint8_t f[64] = {0x02};
        HidD_GetFeature(h, f, sizeof f);
    }
    rt_log(0, "controller: %s over %s", kind == HidPadState::DUALSENSE ? "DualSense" : "DualShock 4", dev.bt ? "Bluetooth" : "USB");
    return true;
}

void scan() {
    GUID g;
    HidD_GetHidGuid(&g);
    HDEVINFO set = SetupDiGetClassDevsW(&g, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return;
    SP_DEVICE_INTERFACE_DATA ifd{sizeof ifd};
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &g, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::string mem(need, '\0');
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)mem.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr, nullptr)) continue;
        std::wstring p = det->DevicePath;
        std::wstring lower = p;
        for (auto& ch : lower) ch = (wchar_t)towlower(ch);
        if (lower.find(L"vid_054c") == std::wstring::npos && lower.find(L"054c") == std::wstring::npos) continue;
        if (try_open(p.c_str())) break;
    }
    SetupDiDestroyDeviceInfoList(set);
}

float stick(uint8_t v) { return std::clamp(((float)v - 128.0f) / 127.0f, -1.0f, 1.0f); }

void parse(const uint8_t* r, int n) {
    HidPadState& s = dev.st;
    const uint8_t* d = nullptr;   // points at the left stick X byte
    int layout = 0;               // 0: DualSense full (sticks, triggers, then buttons), 1: DS4-style (sticks, buttons, triggers)
    if (dev.kind == HidPadState::DUALSENSE) {
        if (r[0] == 0x01 && !dev.bt && n >= 11) { d = r + 1; layout = 0; }
        else if (r[0] == 0x31 && n >= 12) { d = r + 2; layout = 0; dev.full_reports = true; }
        else if (r[0] == 0x01 && n >= 10) { d = r + 1; layout = 1; }
    } else {
        if (r[0] == 0x01 && n >= 10) { d = r + 1; layout = 1; }
        else if (r[0] == 0x11 && n >= 12) { d = r + 3; layout = 1; dev.full_reports = true; }
    }
    if (!d) return;
    s.lx = stick(d[0]);
    s.ly = -stick(d[1]);
    s.rx = stick(d[2]);
    s.ry = -stick(d[3]);
    uint8_t b0, b1, b2, l2, r2;
    if (layout == 0) { l2 = d[4]; r2 = d[5]; b0 = d[7]; b1 = d[8]; b2 = d[9]; }
    else { b0 = d[4]; b1 = d[5]; b2 = d[6]; l2 = d[7]; r2 = d[8]; }
    s.lt = l2 / 255.0f;
    s.rt = r2 / 255.0f;
    uint32_t bt = 0;
    static const uint32_t hat[8] = {HidPadState::UP, HidPadState::UP | HidPadState::RIGHT, HidPadState::RIGHT,
                                    HidPadState::DOWN | HidPadState::RIGHT, HidPadState::DOWN,
                                    HidPadState::DOWN | HidPadState::LEFT, HidPadState::LEFT, HidPadState::UP | HidPadState::LEFT};
    if ((b0 & 15) < 8) bt |= hat[b0 & 15];
    if (b0 & 0x10) bt |= HidPadState::SQUARE;
    if (b0 & 0x20) bt |= HidPadState::CROSS;
    if (b0 & 0x40) bt |= HidPadState::CIRCLE;
    if (b0 & 0x80) bt |= HidPadState::TRIANGLE;
    if (b1 & 0x01) bt |= HidPadState::L1;
    if (b1 & 0x02) bt |= HidPadState::R1;
    if (b1 & 0x10) bt |= HidPadState::SHARE;
    if (b1 & 0x20) bt |= HidPadState::OPTIONS;
    if (b1 & 0x40) bt |= HidPadState::L3;
    if (b1 & 0x80) bt |= HidPadState::R3;
    if (b2 & 0x01) bt |= HidPadState::PS;
    if (b2 & 0x02) bt |= HidPadState::TOUCHPAD;
    s.buttons = bt;
    s.connected = true;
    s.kind = dev.kind;
}

bool send(const uint8_t* buf, int len) {
    if (dev.h == INVALID_HANDLE_VALUE) return false;
    if (dev.writing) {
        if (!HasOverlappedIoCompleted(&dev.wr)) return false;
        dev.writing = false;
    }
    memcpy(dev.wbuf, buf, len);
    ResetEvent(dev.wr.hEvent);
    DWORD n = 0;
    if (WriteFile(dev.h, dev.wbuf, (DWORD)len, &n, &dev.wr)) return true;
    if (GetLastError() == ERROR_IO_PENDING) { dev.writing = true; return true; }
    return false;
}

void put_effect(uint8_t* p, const TriggerFx& fx) {
    memset(p, 0, 11);
    switch (fx.mode) {
    case TriggerFx::OFF: p[0] = 0x05; break;
    case TriggerFx::FEEDBACK: {
        // Resistance from zone `start` (0-9) on, strength 1-8.
        int pos = std::clamp(fx.start, 0, 9), str = std::clamp(fx.strength, 1, 8);
        uint32_t zones = 0, force = 0;
        for (int i = pos; i < 10; i++) { zones |= 1u << i; force |= (uint32_t)(str - 1) << (3 * i); }
        p[0] = 0x21;
        p[1] = (uint8_t)zones; p[2] = (uint8_t)(zones >> 8);
        p[3] = (uint8_t)force; p[4] = (uint8_t)(force >> 8); p[5] = (uint8_t)(force >> 16); p[6] = (uint8_t)(force >> 24);
        break;
    }
    case TriggerFx::VIBRATION: {
        int pos = std::clamp(fx.start, 0, 9), amp = std::clamp(fx.strength, 1, 8);
        uint32_t zones = 0, force = 0;
        for (int i = pos; i < 10; i++) { zones |= 1u << i; force |= (uint32_t)(amp - 1) << (3 * i); }
        p[0] = 0x26;
        p[1] = (uint8_t)zones; p[2] = (uint8_t)(zones >> 8);
        p[3] = (uint8_t)force; p[4] = (uint8_t)(force >> 8); p[5] = (uint8_t)(force >> 16); p[6] = (uint8_t)(force >> 24);
        p[9] = (uint8_t)std::clamp(fx.frequency, 1, 255);
        break;
    }
    }
}

}  // namespace

void hidpad_poll(HidPadState& out) {
    static bool init = false;
    if (!init) { crc_init(); init = true; }
    if (dev.h == INVALID_HANDLE_VALUE) {
        DWORD now = GetTickCount();
        if ((int32_t)(now - next_scan) >= 0) {
            next_scan = now + 2000;
            scan();
        }
        if (dev.h == INVALID_HANDLE_VALUE) { out = HidPadState{}; return; }
    }
    for (int guard = 0; guard < 32; guard++) {
        if (!dev.reading) {
            ResetEvent(dev.rd.hEvent);
            DWORD n = 0;
            if (ReadFile(dev.h, dev.rbuf, (DWORD)std::min<int>(dev.in_len, sizeof dev.rbuf), &n, &dev.rd)) {
                parse(dev.rbuf, (int)n);
                continue;
            }
            if (GetLastError() != ERROR_IO_PENDING) { rt_log(0, "controller disconnected"); close_dev(); out = HidPadState{}; return; }
            dev.reading = true;
        }
        DWORD n = 0;
        if (!GetOverlappedResult(dev.h, &dev.rd, &n, FALSE)) {
            if (GetLastError() == ERROR_IO_INCOMPLETE) break;
            rt_log(0, "controller disconnected");
            close_dev();
            out = HidPadState{};
            return;
        }
        dev.reading = false;
        parse(dev.rbuf, (int)n);
    }
    out = dev.st;
}

void hidpad_output(const HidPadOutput& o) {
    if (dev.h == INVALID_HANDLE_VALUE) return;
    uint8_t rep[128] = {};
    int len = 0;
    uint8_t strong = (uint8_t)std::clamp((int)(o.strong * 255.0f + 0.5f), 0, 255);
    uint8_t weak = (uint8_t)std::clamp((int)(o.weak * 255.0f + 0.5f), 0, 255);
    if (dev.kind == HidPadState::DUALSENSE) {
        uint8_t* c;
        if (dev.bt) {
            rep[0] = 0x31;
            rep[1] = 0;   // sequence number, set when sent
            rep[2] = 0x10;
            c = rep + 3;
            len = 78;
        } else {
            rep[0] = 0x02;
            c = rep + 1;
            len = 48;
        }
        c[0] = 0x01 | 0x02 | (o.triggers ? 0x0C : 0);   // compatible vibration, haptics select, trigger effects
        c[1] = 0x04 | 0x10;                             // light bar, player LEDs
        c[2] = weak;                                    // right motor (high frequency)
        c[3] = strong;                                  // left motor (low frequency)
        if (o.triggers) {
            put_effect(c + 10, o.r2);
            put_effect(c + 21, o.l2);
        }
        c[38] = 0x02 | 0x04;                            // light bar setup, compatible vibration v2
        c[41] = 0x02;                                   // fade out the start-up light
        c[42] = 0x00;                                   // brightness: high
        c[43] = 0x04;                                   // player LED: centre
        c[44] = (uint8_t)(o.rgb & 255);
        c[45] = (uint8_t)((o.rgb >> 8) & 255);
        c[46] = (uint8_t)((o.rgb >> 16) & 255);
    } else {
        if (dev.bt) {
            rep[0] = 0x11;
            rep[1] = 0xC4;
            rep[3] = 0x07;
            rep[6] = weak; rep[7] = strong;
            rep[8] = (uint8_t)(o.rgb & 255); rep[9] = (uint8_t)((o.rgb >> 8) & 255); rep[10] = (uint8_t)((o.rgb >> 16) & 255);
            len = 78;
        } else {
            rep[0] = 0x05;
            rep[1] = 0x07;
            rep[4] = weak; rep[5] = strong;
            rep[6] = (uint8_t)(o.rgb & 255); rep[7] = (uint8_t)((o.rgb >> 8) & 255); rep[8] = (uint8_t)((o.rgb >> 16) & 255);
            len = 32;
        }
    }
    if (dev.out_len > 0 && len > dev.out_len) len = dev.out_len;
    // Only send changes (and a keep-alive each second; BT DualSense needs one report to start full input reports).
    DWORD now = GetTickCount();
    bool changed = memcmp(rep, dev.last_out, len) != 0 || (dev.bt && !dev.full_reports);
    if (!changed && now - dev.last_out_tick < 1000) return;
    uint8_t plain[128];
    memcpy(plain, rep, len);
    if (dev.bt) {
        if (dev.kind == HidPadState::DUALSENSE) { rep[1] = (uint8_t)(dev.seq << 4); dev.seq = (dev.seq + 1) & 15; }
        uint8_t seed = 0xA2;
        uint32_t crc = crc32(0, &seed, 1);
        // crc32 continues over the report (without the CRC itself)
        crc = ~crc;
        for (int i = 0; i < len - 4; i++) crc = crc32_table[(crc ^ rep[i]) & 255] ^ (crc >> 8);
        crc = ~crc;
        memcpy(rep + len - 4, &crc, 4);
    }
    if (send(rep, len)) {
        memcpy(dev.last_out, plain, len);
        dev.last_out_tick = now;
    }
}

void hidpad_shutdown() {
    if (dev.h == INVALID_HANDLE_VALUE) return;
    HidPadOutput off;
    off.triggers = true;
    off.rgb = 0x000000;
    dev.last_out_tick = 0;
    memset(dev.last_out, 0xFF, sizeof dev.last_out);
    hidpad_output(off);
    if (dev.writing) WaitForSingleObject(dev.wr.hEvent, 100);
    close_dev();
}
