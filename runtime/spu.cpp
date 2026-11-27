// SPU: 24 ADPCM voices with ADSR envelopes, noise, pitch modulation and the
// CD audio input, mixed to 44.1 kHz stereo and sent to the host. Reverb is not
// emulated yet (dry mix only).
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include "rt.h"

namespace {

uint8_t ram[512 * 1024];
uint16_t regs[0x200];          // shadow of 0x1F801C00..0x1F801FFF (halfword index)
uint32_t xfer_addr;
uint16_t spucnt, spustat;
uint32_t endx;
uint32_t pmon, non, eon;
uint64_t sample_cycles;        // cycles not yet converted to samples
int32_t noise_level = 1, noise_timer;

enum Phase { OFF, ATTACK, DECAY, SUSTAIN, RELEASE };

struct Voice {
    uint32_t start, repeat, cur;   // byte addresses in SPU RAM
    bool repeat_set;
    uint32_t counter;              // 4.12 sample position within decoded block
    int16_t block[28];
    int16_t hist[2];
    int16_t prev_tail[3];          // last samples of previous block (interpolation)
    bool block_valid;
    uint8_t block_flags;
    Phase phase = OFF;
    int32_t env;                   // 0..0x7FFF
    int32_t env_wait;
    int16_t out;                   // last output (for pitch modulation)
    bool kon_pending;
};
Voice v[24];

inline uint16_t vreg(int i, int r) { return regs[(i * 16 + r) >> 1]; }

const int f0[5] = {0, 60, 115, 98, 122};
const int f1[5] = {0, 0, -52, -55, -60};

void decode_block(Voice& vc) {
    const uint8_t* b = &ram[vc.cur & 0x7FFF0];
    int shift = b[0] & 15, filt = std::min((b[0] >> 4) & 7, 4);
    if (shift > 12) shift = 9;
    vc.block_flags = b[1];
    if (b[1] & 4) { if (!vc.repeat_set) vc.repeat = vc.cur & 0x7FFF0; }
    for (int i = 0; i < 28; i++) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int32_t s = (int16_t)(nib << 12) >> shift;
        s += (vc.hist[0] * f0[filt] + vc.hist[1] * f1[filt] + 32) >> 6;
        s = std::clamp(s, -32768, 32767);
        vc.hist[1] = vc.hist[0];
        vc.hist[0] = (int16_t)s;
        vc.block[i] = (int16_t)s;
    }
    vc.block_valid = true;
}

// Envelope rate step per psx-spx.
void env_step(Voice& vc, int rate, bool exp_mode, bool decrease, int target_check) {
    (void)target_check;
    int shift = rate >> 2;
    int step = decrease ? (-8 + (rate & 3)) : (7 - (rate & 3));
    int cycles = 1 << std::max(0, shift - 11);
    step <<= std::max(0, 11 - shift);
    if (exp_mode && !decrease && vc.env > 0x6000) cycles *= 4;
    if (exp_mode && decrease) step = (step * vc.env) >> 15;
    if (--vc.env_wait > 0) return;
    vc.env_wait = cycles;
    vc.env = std::clamp(vc.env + step, 0, 0x7FFF);
}

void tick_env(int i) {
    Voice& vc = v[i];
    uint16_t lo = vreg(i, 8), hi = vreg(i, 10);
    switch (vc.phase) {
    case ATTACK:
        env_step(vc, (lo >> 8) & 0x7F, lo & 0x8000, false, 0);
        if (vc.env >= 0x7FFF) { vc.env = 0x7FFF; vc.phase = DECAY; vc.env_wait = 0; }
        break;
    case DECAY: {
        env_step(vc, ((lo >> 4) & 15) * 4, true, true, 0);
        int sl = ((lo & 15) + 1) * 0x800;
        if (vc.env <= sl) { vc.phase = SUSTAIN; vc.env_wait = 0; }
        break;
    }
    case SUSTAIN:
        env_step(vc, (hi >> 6) & 0x7F, hi & 0x8000, hi & 0x4000, 0);
        break;
    case RELEASE:
        env_step(vc, (hi & 31) * 4, hi & 0x20, true, 0);
        if (vc.env <= 0) { vc.env = 0; vc.phase = OFF; }
        break;
    default: break;
    }
}

int32_t volume(uint16_t r) {
    if (r & 0x8000) return 0x3FFF;           // sweep mode: approximate as full
    return (int16_t)(r << 1) >> 1;           // 15-bit signed, 0x3FFF = full
}

void key_on(uint32_t mask) {
    for (int i = 0; i < 24; i++) {
        if (!(mask & (1u << i))) continue;
        Voice& vc = v[i];
        vc.start = (uint32_t)vreg(i, 6) * 8;
        vc.cur = vc.start;
        vc.repeat_set = false;
        vc.repeat = vc.start;
        vc.counter = 0;
        vc.hist[0] = vc.hist[1] = 0;
        vc.prev_tail[0] = vc.prev_tail[1] = vc.prev_tail[2] = 0;
        vc.block_valid = false;
        vc.phase = ATTACK;
        vc.env = 0;
        vc.env_wait = 0;
        endx &= ~(1u << i);
    }
}

void key_off(uint32_t mask) {
    for (int i = 0; i < 24; i++)
        if ((mask & (1u << i)) && v[i].phase != OFF) { v[i].phase = RELEASE; v[i].env_wait = 0; }
}

int16_t voice_sample(int i, int32_t mod_in) {
    Voice& vc = v[i];
    if (vc.phase == OFF) { vc.out = 0; return 0; }
    if (!vc.block_valid) decode_block(vc);
    uint32_t idx = vc.counter >> 12;
    int32_t frac = (int32_t)(vc.counter & 0xFFF);
    int16_t s0 = vc.block[std::min(idx, 27u)];
    int16_t s1 = idx + 1 < 28 ? vc.block[idx + 1] : s0;
    int32_t s = (non & (1u << i)) ? noise_level : s0 + (((s1 - s0) * frac) >> 12);

    int32_t pitch = vreg(i, 4);
    if (i > 0 && (pmon & (1u << i))) pitch = (pitch * (0x8000 + mod_in)) >> 15;
    pitch = std::min(pitch, 0x4000);
    vc.counter += (uint32_t)pitch;
    while ((vc.counter >> 12) >= 28) {
        vc.counter -= 28 << 12;
        uint8_t fl = vc.block_flags;
        if (fl & 1) {                      // end of sample
            endx |= 1u << i;
            if (fl & 2) vc.cur = vc.repeat;
            else { vc.cur = vc.repeat; vc.phase = RELEASE; vc.env = 0; }
        } else {
            vc.cur = (vc.cur + 16) & 0x7FFFF;
        }
        decode_block(vc);
    }
    tick_env(i);
    int32_t out = (s * vc.env) >> 15;
    vc.out = (int16_t)out;
    return (int16_t)out;
}

void tick_noise() {
    int shift = (spucnt >> 10) & 15, step = ((spucnt >> 8) & 3) + 4;
    noise_timer -= step;
    if (noise_timer < 0) {
        static const int tbl[4] = {0, 1, 1, 0};
        int parity = ((noise_level >> 15) ^ (noise_level >> 12) ^ (noise_level >> 11) ^ (noise_level >> 10) ^ 1) & 1;
        (void)tbl;
        noise_level = (int16_t)((noise_level << 1) | parity);
        noise_timer += 0x20000 >> shift;
    }
}

int16_t clamp16(int32_t x) { return (int16_t)std::clamp(x, -32768, 32767); }

}  // namespace

void spu_init() {
    memset(regs, 0, sizeof regs);
    spucnt = spustat = 0;
    endx = 0;
    for (auto& x : v) x = Voice{};
}

uint32_t spu_read16(uint32_t off) {
    uint32_t r = off >> 1;
    if (off < 0x180) {
        int i = (int)(off >> 4);
        if ((off & 0xF) == 0xC) return (uint32_t)v[i].env;
        if ((off & 0xF) == 0xE) return v[i].repeat >> 3;
    }
    switch (off) {
    case 0x1AA: return spucnt;
    case 0x1AE: return (spustat & ~0x3Fu) | (spucnt & 0x3F);
    case 0x1A6: return xfer_addr >> 3;
    case 0x19C: return endx & 0xFFFF;
    case 0x19E: return endx >> 16;
    default: break;
    }
    return regs[r & 0x1FF];
}

void spu_write16(uint32_t off, uint32_t val) {
    uint32_t r = off >> 1;
    if ((g_log_mask & LOG_SPU) && off < 0x180 && ((off & 0xF) == 8 || (off & 0xF) == 0xA)) {
        if (val) rt_log(LOG_SPU, "adsr write off=%03x val=%04x", off, val);
    }
    regs[r & 0x1FF] = (uint16_t)val;
    if (off < 0x180) {
        int i = (int)(off >> 4);
        if ((g_log_mask & LOG_SPU) && (off & 0xF) < 4) { static uint32_t n[2]; n[(val >> 15) & 1]++; if (((n[0] + n[1]) & 4095) == 0) rt_log(LOG_SPU, "voice vol writes: fixed=%u sweep=%u (last %04x)", n[0], n[1], val); }
        if ((off & 0xF) == 0xE) { v[i].repeat = (val & 0xFFFF) * 8; v[i].repeat_set = true; }
        return;
    }
    switch (off) {
    case 0x188: key_on(val & 0xFFFF); break;
    case 0x18A: key_on((val & 0xFF) << 16); break;
    case 0x18C: key_off(val & 0xFFFF); break;
    case 0x18E: key_off((val & 0xFF) << 16); break;
    case 0x190: pmon = (pmon & 0xFF0000) | (val & 0xFFFF); break;
    case 0x192: pmon = (pmon & 0xFFFF) | ((val & 0xFF) << 16); break;
    case 0x194: non = (non & 0xFF0000) | (val & 0xFFFF); break;
    case 0x196: non = (non & 0xFFFF) | ((val & 0xFF) << 16); break;
    case 0x198: eon = (eon & 0xFF0000) | (val & 0xFFFF); break;
    case 0x19A: eon = (eon & 0xFFFF) | ((val & 0xFF) << 16); break;
    case 0x1AA:
        spucnt = (uint16_t)val;
        spustat &= ~0x380u;
        if (((val >> 4) & 3) == 2) spustat |= 0x100;   // DMA write request
        if (((val >> 4) & 3) == 3) spustat |= 0x200;   // DMA read request
        break;
    case 0x1A6: xfer_addr = (val & 0xFFFF) * 8; break;
    case 0x1A8:
        ram[xfer_addr & 0x7FFFF] = (uint8_t)val;
        ram[(xfer_addr + 1) & 0x7FFFF] = (uint8_t)(val >> 8);
        xfer_addr = (xfer_addr + 2) & 0x7FFFF;
        break;
    default: break;
    }
}

void spu_dma_write(uint32_t val) {
    for (int i = 0; i < 4; i++) ram[(xfer_addr + i) & 0x7FFFF] = (uint8_t)(val >> (8 * i));
    xfer_addr = (xfer_addr + 4) & 0x7FFFF;
}

uint32_t spu_dma_read() {
    uint32_t val = 0;
    for (int i = 0; i < 4; i++) val |= (uint32_t)ram[(xfer_addr + i) & 0x7FFFF] << (8 * i);
    xfer_addr = (xfer_addr + 4) & 0x7FFFF;
    return val;
}

// Called once per video frame: synthesise the samples for the elapsed time.
void spu_tick_frame() {
    sample_cycles += CYCLES_PER_FRAME;
    int n = (int)(sample_cycles / 768);       // 33.8688 MHz / 768 = 44100 Hz
    sample_cycles -= (uint64_t)n * 768;
    static std::vector<int16_t> out, cd;
    out.assign((size_t)n * 2, 0);
    cd.assign((size_t)n * 2, 0);
    cdrom_audio_mix(cd.data(), n);
    static const char* solo = getenv("DD2_AUDIO_SOLO");   // debug: "spu" or "cd"
    bool enabled = (spucnt & 0x8000) && !(solo && solo[0] == 'c'), unmuted = spucnt & 0x4000;
    int32_t mvl = volume(regs[0x180 >> 1]), mvr = volume(regs[0x182 >> 1]);
    int32_t cvl = (int16_t)regs[0x1B0 >> 1], cvr = (int16_t)regs[0x1B2 >> 1];
    for (int s = 0; s < n; s++) {
        int32_t l = 0, rr = 0;
        if (enabled) {
            tick_noise();
            int32_t prev = 0;
            for (int i = 0; i < 24; i++) {
                int32_t smp = voice_sample(i, prev);
                prev = v[i].out;
                l += (smp * volume(vreg(i, 0))) >> 14;
                rr += (smp * volume(vreg(i, 2))) >> 14;
            }
            l = (clamp16(l) * mvl) >> 14;
            rr = (clamp16(rr) * mvr) >> 14;
        }
        if ((spucnt & 1) && !(solo && solo[0] == 's')) {   // CD audio input enable
            l += (cd[s * 2] * cvl) >> 15;
            rr += (cd[s * 2 + 1] * cvr) >> 15;
        }
        if (!unmuted) l = rr = 0;
        out[s * 2] = clamp16(l);
        out[s * 2 + 1] = clamp16(rr);
    }
    host_audio_push(out.data(), n);
    if (g_log_mask & LOG_SPU) {
        static int fr;
        if (++fr % 300 == 0) {
            for (int i = 0; i < 24; i++) if (v[i].phase != OFF)
                rt_log(LOG_SPU, "f%d v%02d ph=%d env=%04x volL=%04x volR=%04x pitch=%04x adsr=%04x/%04x start=%05x pm=%d nz=%d",
                       fr, i, v[i].phase, v[i].env, vreg(i, 0), vreg(i, 2), vreg(i, 4), vreg(i, 8), vreg(i, 10), v[i].start,
                       (pmon >> i) & 1, (non >> i) & 1);
            rt_log(LOG_SPU, "f%d main %04x/%04x cnt=%04x", fr, regs[0x180 >> 1], regs[0x182 >> 1], spucnt);
        }
    }
}
