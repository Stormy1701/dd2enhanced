// Dispatcher, scheduler, interrupt delivery, COP0 and syscalls.
#include "rt.h"
#include <algorithm>
#include <cstdarg>
#include <cstdlib>

CPU g_cpu;
uint32_t g_log_mask = 0;
uint32_t g_isolate_cache = 0;

static FILE* g_logfile;

void rt_log(uint32_t ch, const char* fmt, ...) {
    (void)ch;
    if (!g_logfile) g_logfile = fopen("dd2recomp.log", "w");
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", buf);
    if (g_logfile) { fprintf(g_logfile, "%s\n", buf); fflush(g_logfile); }
}

void rt_fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log(0, "FATAL: %s", buf);
    host_error_box(buf);
    rt_dump_state(&g_cpu);
    if (FILE* f = fopen("ram_dump.bin", "wb")) { fwrite(g_ram, 1, sizeof g_ram, f); fclose(f); }
    exit(1);
}

static const char* const kRegNames[32] = {
    "zr", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
    "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

void rt_dump_state(CPU* c) {
    for (int i = 0; i < 32; i += 4)
        rt_log(0, "  %s=%08x %s=%08x %s=%08x %s=%08x", kRegNames[i], c->r[i], kRegNames[i + 1],
               c->r[i + 1], kRegNames[i + 2], c->r[i + 2], kRegNames[i + 3], c->r[i + 3]);
    rt_log(0, "  pc=%08x sr=%08x cycles=%llu frame=%llu", c->pc, c->sr,
           (unsigned long long)c->cycles, (unsigned long long)(c->cycles / CYCLES_PER_FRAME));
}

// ------------------------------------------------------------------ dispatch

static bool module_loaded(const ModuleDesc& m) {
    if (m.sig_len == 0) return true;
    uint32_t p = m.sig_addr & 0x1FFFFF;
    return memcmp(g_ram + p, m.sig, m.sig_len) == 0;
}

RecompFunc dispatch_lookup(uint32_t addr, const char** module_name) {
    uint32_t a = addr | 0x80000000u;   // KUSEG/KSEG0/KSEG1 alias to the same code
    if ((addr & 0xE0000000u) == 0xA0000000u) a = (addr & 0x1FFFFFFFu) | 0x80000000u;
    for (int i = 0; i < g_module_count; i++) {
        const ModuleDesc& m = g_modules[i];
        if (a < m.base || a >= m.end) continue;
        if (i != 0 && !module_loaded(m)) continue;
        const FuncEntry* b = m.funcs;
        const FuncEntry* e = m.funcs + m.nfuncs;
        const FuncEntry* it = std::lower_bound(b, e, a, [](const FuncEntry& f, uint32_t v) { return f.addr < v; });
        if (it != e && it->addr == a) {
            if (module_name) *module_name = m.name;
            return it->fn;
        }
    }
    return nullptr;
}

static void missing_target(CPU* c, uint32_t target, const char* how) {
    // Record for the next recompiler run, then stop.
    FILE* f = fopen("missing_entries.txt", "a");
    if (f) { fprintf(f, "%08x %s ra=%08x\n", target, how, c->r[31]); fclose(f); }
    rt_fatal("%s to unknown code address %08x (ra=%08x)", how, target, c->r[31]);
}

void rt_call(CPU* c, uint32_t target) {
    uint32_t p = target & 0x1FFFFFFFu;
    if (p == 0xA0 || p == 0xB0 || p == 0xC0) {
        bios_call(c, p);
        return;
    }
    const char* mod = nullptr;
    RecompFunc fn = dispatch_lookup(target, &mod);
    if (!fn) missing_target(c, target, "call");
    if ((g_log_mask & LOG_DISPATCH) && c->in_irq) rt_log(LOG_DISPATCH, "irq-call %s:%08x stat=%03x", mod, target, irq_read(0));
    fn(c);
}

void rt_jump(CPU* c, uint32_t target, uint32_t site) {
    (void)site;
    rt_call(c, target);
}

void rt_break(CPU* c, uint32_t addr) {
    rt_log(LOG_BIOS, "break at %08x (ignored)", addr);
    (void)c;
}

void rt_invalid(CPU* c, uint32_t addr, uint32_t word) {
    c->pc = addr;
    rt_fatal("reached invalid instruction %08x at %08x", word, addr);
}

void rt_fell_off(CPU* c, uint32_t addr) {
    c->pc = addr;
    rt_fatal("execution fell off a recompiled function at %08x", addr);
}

// ------------------------------------------------------------------ scheduler

static uint64_t g_events[EV_COUNT];
static constexpr uint64_t NEVER = ~0ull;

uint64_t now() { return g_cpu.cycles; }

static void recompute_next() {
    uint64_t n = NEVER;
    for (uint64_t t : g_events) n = std::min(n, t);
    g_cpu.next_event = n;
}

void sched_at(EventId id, uint64_t when) {
    g_events[id] = when;
    recompute_next();
}
void sched_in(EventId id, uint64_t delta) { sched_at(id, g_cpu.cycles + delta); }
void sched_cancel(EventId id) {
    g_events[id] = NEVER;
    recompute_next();
}

static void vblank_event(uint64_t due) {
    static uint64_t frame = 0;
    frame++;
    sched_at(EV_VBLANK, due + CYCLES_PER_FRAME);
    timers_on_vblank(true);
    irq_raise(IRQ_VBLANK);
    gpu_vblank();
    bios_vblank(&g_cpu);
    hooks_vblank();
    spu_tick_frame();
    host_frame(true);
    if ((g_log_mask & LOG_TRACE) && frame % 30 == 0) rt_log(LOG_TRACE, "frame %llu: polling at %08x a0=%08x v0=%08x ra=%08x in_irq=%u sr=%08x stat=%03x mask=%03x", (unsigned long long)frame, g_cpu.pc, g_cpu.r[4], g_cpu.r[2], g_cpu.r[31], g_cpu.in_irq, g_cpu.sr, irq_read(0), irq_read(1));
    if (const char* df = getenv("DD2_DUMP_FRAME"))
        if (frame == strtoull(df, nullptr, 10))
            if (FILE* f = fopen("ram_frame.bin", "wb")) { fwrite(g_ram, 1, sizeof g_ram, f); fclose(f); }
    if (g_cfg.max_frames && frame >= (uint64_t)g_cfg.max_frames) {
        rt_log(0, "reached frame limit %d", g_cfg.max_frames);
        if (FILE* f = fopen("ram_exit.bin", "wb")) { fwrite(g_ram, 1, sizeof g_ram, f); fclose(f); }
        exit(0);
    }
    if (host_quit_requested()) exit(0);
}

void sched_run(CPU* c) {
    static bool running = false;
    if (running) return;
    running = true;
    for (;;) {
        int best = -1;
        uint64_t t = NEVER;
        for (int i = 0; i < EV_COUNT; i++)
            if (g_events[i] < t) { t = g_events[i]; best = i; }
        if (best < 0 || t > c->cycles) break;
        g_events[best] = NEVER;
        switch (best) {
        case EV_VBLANK: vblank_event(t); break;
        case EV_CDROM: cdrom_event(); break;
        case EV_CDROM_READ: cdrom_read_event(); break;
        case EV_DMA: dma_event(); break;
        case EV_TIMER: { extern void timers_event(); timers_event(); break; }
        case EV_MDEC: break;
        default: break;
        }
    }
    recompute_next();
    running = false;
}

void rt_event(CPU* c) {
    sched_run(c);
    cpu_check_irq(c);
}

// ------------------------------------------------------------------ interrupts

static uint32_t i_stat, i_mask;

void irq_raise(Irq n) {
    i_stat |= 1u << n;
    LOG(LOG_IRQ, "irq %d raised stat=%03x mask=%03x", n, i_stat, i_mask);
    // Delivery happens at the next safe point (POLL / MMIO write).
    if (g_cpu.next_event > g_cpu.cycles) g_cpu.next_event = g_cpu.cycles;
}

bool irq_pending() { return (i_stat & i_mask & 0x7FF) != 0; }

uint32_t irq_read(uint32_t off) { return off == 0 ? i_stat : i_mask; }

void irq_write(uint32_t off, uint32_t v) {
    if (off == 0) i_stat &= v;      // write 0 to acknowledge
    else i_mask = v & 0x7FF;
    if (irq_pending() && g_cpu.next_event > g_cpu.cycles) g_cpu.next_event = g_cpu.cycles;
}

void cpu_check_irq(CPU* c) {
    if (c->in_irq) return;
    if (!irq_pending()) return;
    if ((c->sr & 0x401) != 0x401) {
        static uint64_t last;
        if ((g_log_mask & LOG_IRQ) && c->cycles - last > CYCLES_PER_FRAME) { last = c->cycles; rt_log(LOG_IRQ, "irq blocked: sr=%08x at %08x", c->sr, c->pc); }
        return;
    }
    LOG(LOG_IRQ, "deliver irq stat=%03x mask=%03x at %08x", irq_read(0), irq_read(1), c->pc);
    bios_irq(c);
}

// ------------------------------------------------------------------ COP0

uint32_t cop0_read(CPU* c, int reg) {
    switch (reg) {
    case 12: return c->sr;
    case 13: return c->cause | (irq_pending() ? 0x400 : 0);
    case 14: return c->epc;
    case 15: return 0x00000002;
    default: return 0;
    }
}

void cop0_write(CPU* c, int reg, uint32_t v) {
    switch (reg) {
    case 12:
        c->sr = v;
        g_isolate_cache = (v >> 16) & 1;
        if (irq_pending() && c->next_event > c->cycles) c->next_event = c->cycles;
        break;
    case 13: c->cause = (c->cause & ~0x300u) | (v & 0x300); break;
    default: break;
    }
}

void cop0_rfe(CPU* c) {
    c->sr = (c->sr & ~0xFu) | ((c->sr >> 2) & 0xF);
}

// ------------------------------------------------------------------ syscalls

void rt_syscall(CPU* c) {
    uint32_t fn = c->r[4];
    switch (fn) {
    case 0: break;
    case 1:   // EnterCriticalSection
        c->r[2] = (c->sr & 0x404) == 0x404 ? 1 : 0;
        c->sr &= ~0x404u;
        break;
    case 2:   // ExitCriticalSection
        c->sr |= 0x404;
        if (irq_pending() && c->next_event > c->cycles) c->next_event = c->cycles;
        break;
    case 3:   // ChangeThreadSubFunction
        c->r[2] = 1;
        break;
    default:
        LOG(LOG_BIOS, "syscall %u", fn);
        break;
    }
}

#ifdef RT_WATCH
uint32_t g_watch_lo = 0xFFFFFFFF, g_watch_hi = 0;
static struct WatchInit {
    WatchInit() {
        if (const char* e = getenv("DD2_WATCH")) {
            unsigned lo = 0, hi = 0;
            if (sscanf(e, "%x:%x", &lo, &hi) == 2) { g_watch_lo = lo & 0x1FFFFF; g_watch_hi = hi & 0x1FFFFF; }
        }
    }
} watch_init;
void rt_watch_hit(uint32_t phys, uint32_t v, int width) {
    static int hits = 0;
    static bool dumped = false;
    static const uint64_t from = getenv("DD2_WATCH_FROM") ? strtoull(getenv("DD2_WATCH_FROM"), nullptr, 10) : 0;
    if (g_cpu.cycles / CYCLES_PER_FRAME < from) return;
    const char* at = getenv("DD2_WATCH_FUNC");
    if (!dumped && (!at || g_cpu.pc == (uint32_t)strtoul(at, nullptr, 16))) {
        dumped = true;
        if (FILE* f = fopen("ram_watch.bin", "wb")) { fwrite(g_ram, 1, sizeof g_ram, f); fclose(f); }
        FILE* f = fopen("regs_watch.txt", "w");
        if (f) { for (int i = 0; i < 32; i++) fprintf(f, "%08x\n", g_cpu.r[i]); fclose(f); }
    }
    if (hits++ < 40)
        rt_log(0, "WATCH write%d %08x = %08x in func %08x ra=%08x a0=%08x a1=%08x s0=%08x s1=%08x frame=%llu", width * 8, 0x80000000u | phys, v,
               g_cpu.pc, g_cpu.r[31], g_cpu.r[4], g_cpu.r[5], g_cpu.r[16], g_cpu.r[17], (unsigned long long)(g_cpu.cycles / CYCLES_PER_FRAME));
}
#endif
