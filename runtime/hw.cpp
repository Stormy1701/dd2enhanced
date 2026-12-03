// Memory map, DMA controller, root counters, serial port stub.
#include "rt.h"

alignas(64) uint8_t g_ram[0x200000];
alignas(64) uint8_t g_scratch[0x400];
// Extension RAM (not on the PS1): host-side storage the enhancement hooks
// hand to game code, e.g. every track zone kept resident at once.
alignas(64) uint8_t g_ext_ram[EXT_RAM_SIZE];
static uint32_t memctl[16];
static uint32_t ram_size = 0x00000B88;
static uint32_t cache_ctl;
uint32_t g_dma_packet, g_dma_ot_entry, g_dma_list_no, g_dma_word_addr;
bool g_dma_backdrop;

// ------------------------------------------------------------------ MMIO

static uint32_t io_read(uint32_t p, int width) {
    uint32_t off = p - 0x1F801000;
    if (off < 0x24) return memctl[off >> 2];
    if (off >= 0x40 && off < 0x60) return sio_read(off - 0x40, width);
    if (off == 0x60) return ram_size;
    if (off == 0x70 || off == 0x74) return irq_read((off - 0x70) >> 2);
    if (off >= 0x80 && off < 0x100) return dma_read(off - 0x80);
    if (off >= 0x100 && off < 0x130) return timers_read(off - 0x100);
    if (off >= 0x800 && off < 0x804) {
        uint32_t v = cdrom_read(off - 0x800);
        if (width >= 2) v |= cdrom_read(off - 0x800 + 1) << 8;   // rarely used
        return v;
    }
    if (off == 0x810 || off == 0x814) return gpu_read(off - 0x810);
    if (off == 0x820 || off == 0x824) return mdec_read(off - 0x820);
    if (off >= 0xC00 && off < 0x1000) {
        uint32_t v = spu_read16((off - 0xC00) & ~1u);
        if (width == 4) v |= spu_read16(off - 0xC00 + 2) << 16;
        else if (off & 1) v >>= 8;
        return v;
    }
    LOG(LOG_MEM, "unhandled io read%d %08x", width * 8, p);
    return 0;
}

static void io_write(uint32_t p, uint32_t v, int width) {
    uint32_t off = p - 0x1F801000;
    if (off < 0x24) { memctl[off >> 2] = v; return; }
    if (off >= 0x40 && off < 0x60) { sio_write(off - 0x40, v, width); return; }
    if (off == 0x60) { ram_size = v; return; }
    if (off == 0x70 || off == 0x74) { irq_write((off - 0x70) >> 2, v); cpu_check_irq(&g_cpu); return; }
    if (off >= 0x80 && off < 0x100) { dma_write(off - 0x80, v); cpu_check_irq(&g_cpu); return; }
    if (off >= 0x100 && off < 0x130) { timers_write(off - 0x100, v); return; }
    if (off >= 0x800 && off < 0x804) { cdrom_write(off - 0x800, v & 0xFF); return; }
    if (off == 0x810 || off == 0x814) { gpu_write(off - 0x810, v); return; }
    if (off == 0x820 || off == 0x824) { mdec_write(off - 0x820, v); return; }
    if (off >= 0xC00 && off < 0x1000) {
        if (width == 1) LOG(LOG_SPU, "spu byte write %03x = %02x", off - 0xC00, v & 0xFF);
        spu_write16(off - 0xC00, v & 0xFFFF);
        if (width == 4) spu_write16(off - 0xC00 + 2, v >> 16);
        return;
    }
    LOG(LOG_MEM, "unhandled io write%d %08x = %08x", width * 8, p, v);
}

static uint32_t slow_read(uint32_t p, int width) {
    if (p - EXT_RAM_BASE < EXT_RAM_SIZE) {
        uint32_t v = 0;
        memcpy(&v, g_ext_ram + ((p - EXT_RAM_BASE) & ~(uint32_t)(width - 1)), (size_t)width);
        return v;
    }
    if (p >= 0x1F801000 && p < 0x1F803000) return io_read(p, width);
    if (p >= 0x1F000000 && p < 0x1F800000) return width == 1 ? 0xFF : width == 2 ? 0xFFFF : 0xFFFFFFFF;
    if (p >= 0x1FC00000 && p < 0x1FC80000) return 0;   // no BIOS ROM image (HLE)
    if (p == 0x1FFE0130) return cache_ctl;
    LOG(LOG_MEM, "unmapped read%d %08x", width * 8, p);
    return 0;
}
static void slow_write(uint32_t p, uint32_t v, int width) {
    if (p - EXT_RAM_BASE < EXT_RAM_SIZE) {
        memcpy(g_ext_ram + ((p - EXT_RAM_BASE) & ~(uint32_t)(width - 1)), &v, (size_t)width);
        if (g_pgxp_pending && width >= 2) {   // a packet corner in the extended primitive arenas
            uint32_t w;
            memcpy(&w, g_ext_ram + ((p - EXT_RAM_BASE) & ~3u), 4);
            pgxp_pending_write(p & ~3u, w);
        }
        return;
    }
    if (p >= 0x1F801000 && p < 0x1F803000) { io_write(p, v, width); return; }
    if (p == 0x1FFE0130) { cache_ctl = v; return; }
    LOG(LOG_MEM, "unmapped write%d %08x = %08x", width * 8, p, v);
}

extern "C" {
uint32_t mem_read8_slow(uint32_t p) { return slow_read(p, 1) & 0xFF; }
uint32_t mem_read16_slow(uint32_t p) { return slow_read(p, 2) & 0xFFFF; }
uint32_t mem_read32_slow(uint32_t p) { return slow_read(p, 4); }
void mem_write8_slow(uint32_t p, uint32_t v) { slow_write(p, v, 1); }
void mem_write16_slow(uint32_t p, uint32_t v) { slow_write(p, v, 2); }
void mem_write32_slow(uint32_t p, uint32_t v) { slow_write(p, v, 4); }
}

// ------------------------------------------------------------------ DMA

struct DmaCh { uint32_t madr, bcr, chcr; };
static DmaCh dch[7];
static uint32_t dpcr = 0x07654321, dicr;

static inline uint32_t ram_r32(uint32_t a) { uint32_t v; memcpy(&v, g_ram + (a & 0x1FFFFC), 4); return v; }
static inline void ram_w32(uint32_t a, uint32_t v) { memcpy(g_ram + (a & 0x1FFFFC), &v, 4); pgxp_mem_write(a & 0x1FFFFC); }

static void dicr_update_master() {
    bool force = dicr & (1u << 15);
    bool en = dicr & (1u << 23);
    uint32_t flags = (dicr >> 24) & 0x7F, enables = (dicr >> 16) & 0x7F;
    bool m = force || (en && (flags & enables));
    bool was = dicr & 0x80000000u;
    dicr = (dicr & 0x7FFFFFFF) | (m ? 0x80000000u : 0);
    if (m && !was) irq_raise(IRQ_DMA);
}

static void dma_finish(int ch) {
    dch[ch].chcr &= ~0x11000000u;
    if (dicr & (1u << (16 + ch))) dicr |= 1u << (24 + ch);
    dicr_update_master();
}

size_t mdec_out_words();
static bool mdec_out_pending;

static void dma_run(int ch) {
    DmaCh& d = dch[ch];
    uint32_t mode = (d.chcr >> 9) & 3;
    if (ch == 1) {
        // MDEC output: wait until the decoder has produced the whole block.
        uint32_t bs = d.bcr & 0xFFFF, ba = d.bcr >> 16;
        uint32_t need = mode == 0 ? (bs ? bs : 0x10000) : (bs ? bs : 0x10000) * ba;
        if (mdec_out_words() < need) { mdec_out_pending = true; return; }
        mdec_out_pending = false;
    }
    bool to_dev = d.chcr & 1;
    int step = (d.chcr & 2) ? -4 : 4;
    uint32_t addr = d.madr & 0x1FFFFC;

    if (ch == 2 && mode == 2) {          // GPU linked list
        g_dma_list_no++;
        gpu_dma_list(addr);
        gpu_list_end();
        d.madr = 0x00FFFFFF;
        dma_finish(ch);
        return;
    }
    if (ch == 6) {                        // OTC: clear ordering table backwards
        uint32_t n = d.bcr & 0xFFFF;
        if (!n) n = 0x10000;
        ot_cleared(addr, n);
        for (uint32_t i = 0; i < n; i++) {
            ram_w32(addr, i == n - 1 ? 0x00FFFFFF : ((addr - 4) & 0x1FFFFF));
            addr -= 4;
        }
        dma_finish(ch);
        return;
    }
    uint32_t words;
    if (mode == 0) { words = d.bcr & 0xFFFF; if (!words) words = 0x10000; }
    else { uint32_t bs = d.bcr & 0xFFFF, ba = d.bcr >> 16; if (!bs) bs = 0x10000; words = bs * ba; }

    LOG(LOG_DMA, "dma%d %s %08x words=%u mode=%u vblank=%llu", ch, to_dev ? "to dev" : "to ram", addr, words, mode, (unsigned long long)(now() / CYCLES_PER_FRAME));
    if (!to_dev && addr < 0x7A000 && addr + words * 4 > 0x10000)
        rt_log(LOG_DMA, "WARNING: dma%d writes %08x..%08x inside the executable (chcr=%08x bcr=%08x)", ch, addr, addr + words * 4, d.chcr, d.bcr);
    for (uint32_t i = 0; i < words; i++, addr = (addr + step) & 0x1FFFFC) {
        switch (ch) {
        case 0: mdec_dma_in(ram_r32(addr)); break;
        case 1: ram_w32(addr, mdec_dma_out()); break;
        case 2: if (to_dev) { g_dma_word_addr = addr; gpu_gp0(ram_r32(addr)); g_dma_word_addr = 0; } else ram_w32(addr, gpu_gpuread()); break;
        case 3: ram_w32(addr, cdrom_dma_read_word()); break;
        case 4: if (to_dev) spu_dma_write(ram_r32(addr)); else ram_w32(addr, spu_dma_read()); break;
        default: break;
        }
    }
    if (mode != 0) { d.madr = addr; d.bcr &= 0xFFFF; }
    dma_finish(ch);
}

uint32_t dma_read(uint32_t off) {
    if (off == 0x70) return dpcr;
    if (off == 0x74) return dicr;
    int ch = off >> 4;
    if (ch > 6) return 0;
    switch (off & 0xF) {
    case 0: return dch[ch].madr;
    case 4: return dch[ch].bcr;
    case 8: return dch[ch].chcr;
    default: return 0;
    }
}

void dma_write(uint32_t off, uint32_t v) {
    if (off == 0x70) { dpcr = v; return; }
    if (off == 0x74) {
        dicr = (dicr & 0xFF000000u & ~(v & 0x7F000000u)) | (v & 0x00FF803F);
        dicr_update_master();
        return;
    }
    int ch = off >> 4;
    if (ch > 6) return;
    switch (off & 0xF) {
    case 0: dch[ch].madr = v & 0xFFFFFF; break;
    case 4: dch[ch].bcr = v; break;
    case 8: {
        dch[ch].chcr = ch == 6 ? (v & 0x51000000u) | 2 : v;
        bool enabled = (dpcr >> (ch * 4 + 3)) & 1;
        uint32_t mode = (v >> 9) & 3;
        bool start = v & 0x01000000u;
        if (mode == 0 && ch != 3 && ch != 6) start = start && (v & 0x10000000u);
        if (start && enabled) dma_run(ch);
        else if (start && !enabled) dma_run(ch);   // be permissive: games rely on enable order
        break;
    }
    }
}

void dma_event() {}

void dma_mdec_out_ready() {
    if (mdec_out_pending && (dch[1].chcr & 0x01000000u)) dma_run(1);
}

// ------------------------------------------------------------------ root counters

struct Timer {
    uint32_t mode = 0, target = 0;
    uint64_t base = 0;       // cycle at which value was 0
    uint32_t held = 0;       // value when paused
    bool irq_done = false;
};
static Timer tmr[3];

static uint64_t timer_div(int i) {
    uint32_t src = (tmr[i].mode >> 8) & 3;
    switch (i) {
    case 0: return (src & 1) ? 5 : 1;              // dot clock ~6.7MHz for 320px
    case 1: return (src & 1) ? CYCLES_PER_LINE : 1;
    default: return (src & 2) ? 8 : 1;
    }
}

static uint32_t timer_value(int i) {
    Timer& t = tmr[i];
    uint64_t ticks = (now() - t.base) / timer_div(i);
    uint32_t wrap = (t.mode & 8) ? (t.target ? t.target + 1 : 0x10000) : 0x10000;
    return (uint32_t)(ticks % wrap);
}

static void timer_flags(int i) {
    Timer& t = tmr[i];
    uint64_t ticks = (now() - t.base) / timer_div(i);
    if (t.target && ticks >= t.target) t.mode |= 1u << 11;
    if (ticks >= 0xFFFF) t.mode |= 1u << 12;
}

void timers_init() {
    for (auto& t : tmr) t = Timer{};
}

uint32_t timers_read(uint32_t off) {
    int i = off >> 4;
    if (i > 2) return 0;
    switch (off & 0xF) {
    case 0: return timer_value(i);
    case 4: { timer_flags(i); uint32_t m = tmr[i].mode | 0x400; tmr[i].mode &= ~0x1800u; return m; }
    case 8: return tmr[i].target;
    }
    return 0;
}

static void timer_schedule();

void timers_write(uint32_t off, uint32_t v) {
    int i = off >> 4;
    if (i > 2) return;
    switch (off & 0xF) {
    case 0: tmr[i].base = now() - (uint64_t)(v & 0xFFFF) * timer_div(i); break;
    case 4: tmr[i].mode = v & 0x3FF; tmr[i].base = now(); tmr[i].irq_done = false; break;
    case 8: tmr[i].target = v & 0xFFFF; break;
    }
    timer_schedule();
}

// Timer IRQs: compute the next target hit for counters with IRQ-on-target.
static void timer_schedule() {
    uint64_t best = ~0ull;
    for (int i = 0; i < 3; i++) {
        Timer& t = tmr[i];
        bool on_target = t.mode & 0x10, on_ffff = t.mode & 0x20;
        if (!on_target && !on_ffff) continue;
        uint64_t div = timer_div(i);
        uint64_t period = on_target && t.target ? (uint64_t)t.target : 0xFFFF;
        uint64_t ticks = (now() - t.base) / div;
        uint64_t wrap = (t.mode & 8) && t.target ? t.target + 1 : 0x10000;
        uint64_t next_tick = (ticks / wrap) * wrap + period;
        if (next_tick <= ticks) next_tick += wrap;
        uint64_t when = t.base + next_tick * div;
        if (when < best) best = when;
    }
    if (best != ~0ull) sched_at(EV_TIMER, best);
    else sched_cancel(EV_TIMER);
}

void timers_event() {
    for (int i = 0; i < 3; i++) {
        Timer& t = tmr[i];
        bool on_target = t.mode & 0x10, on_ffff = t.mode & 0x20;
        if (!on_target && !on_ffff) continue;
        uint64_t div = timer_div(i);
        uint64_t ticks = (now() - t.base) / div;
        uint64_t wrap = (t.mode & 8) && t.target ? t.target + 1 : 0x10000;
        uint64_t period = on_target && t.target ? (uint64_t)t.target : 0xFFFF;
        if (ticks % wrap >= period || (ticks % wrap) == 0) {
            if (!(t.mode & 0x40) && t.irq_done) continue;   // one-shot
            t.irq_done = true;
            t.mode |= on_target ? (1u << 11) : (1u << 12);
            irq_raise((Irq)(IRQ_TMR0 + i));
        }
    }
    timer_schedule();
}

void timers_on_vblank(bool) {}

// ------------------------------------------------------------------ SIO (stub)
// Pads are serviced by the HLE BIOS pad driver; direct SIO reports no device.

static uint16_t sio_ctrl, sio_mode, sio_baud;
uint32_t sio_read(uint32_t off, int) {
    switch (off) {
    case 0x0: return 0xFF;                 // RX data: nothing connected
    case 0x4: return 0x5;                  // TX ready, TX finished
    case 0x8: return sio_mode;
    case 0xA: return sio_ctrl;
    case 0xE: return sio_baud;
    }
    return 0;
}
void sio_write(uint32_t off, uint32_t v, int) {
    switch (off) {
    case 0x8: sio_mode = v; break;
    case 0xA: sio_ctrl = v & ~0x10u; break;
    case 0xE: sio_baud = v; break;
    }
}
