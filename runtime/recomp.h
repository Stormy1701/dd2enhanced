/* Interface between recompiled game code (C) and the runtime (C++). */
#pragma once
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CPU {
    uint32_t r[32];
    uint32_t hi, lo;
    uint32_t pc;              /* only updated at syscalls / diagnostics */
    uint64_t cycles;
    uint64_t next_event;
    uint32_t sr, cause, epc;  /* COP0 */
    uint32_t in_irq;
} CPU;

typedef void (*RecompFunc)(CPU*);

typedef struct FuncEntry {
    uint32_t addr;
    RecompFunc fn;
} FuncEntry;

typedef struct ModuleDesc {
    const char* name;
    uint32_t base, end;
    uint32_t sig_addr;
    const uint8_t* sig;
    uint32_t sig_len;
    const FuncEntry* funcs;
    uint32_t nfuncs;
} ModuleDesc;

extern const ModuleDesc g_modules[];
extern const int g_module_count;

extern uint8_t g_ram[0x200000];
extern uint8_t g_scratch[0x400];

/* ---- slow paths (runtime) ---- */
uint32_t mem_read8_slow(uint32_t phys);
uint32_t mem_read16_slow(uint32_t phys);
uint32_t mem_read32_slow(uint32_t phys);
void mem_write8_slow(uint32_t phys, uint32_t v);
void mem_write16_slow(uint32_t phys, uint32_t v);
void mem_write32_slow(uint32_t phys, uint32_t v);
#define pgxp_mem_write(p) ((void)0)  /* PGXP uses a per-frame value cache instead */
/* Geometry correction (pgxp.h): corners of the polygon the GTE just handled,
   waiting for the game to store them into its GPU packet. */
extern int g_pgxp_pending;
void pgxp_pending_write(uint32_t addr, uint32_t value);

static inline uint32_t mem_r8(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) return g_ram[p & 0x1FFFFF];
    if ((p & 0xFFFFFC00) == 0x1F800000) return g_scratch[p & 0x3FF];
    return mem_read8_slow(p);
}
static inline uint32_t mem_r16(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF;
    uint16_t v;
    if (p < 0x800000) { memcpy(&v, g_ram + (p & 0x1FFFFE), 2); return v; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(&v, g_scratch + (p & 0x3FE), 2); return v; }
    return mem_read16_slow(p);
}
static inline uint32_t mem_r32(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF;
    uint32_t v;
    if (p < 0x800000) { memcpy(&v, g_ram + (p & 0x1FFFFC), 4); return v; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(&v, g_scratch + (p & 0x3FC), 4); return v; }
    return mem_read32_slow(p);
}
extern uint32_t g_isolate_cache;
#ifdef RT_WATCH
void rt_watch_hit(uint32_t phys, uint32_t v, int width);
extern uint32_t g_watch_lo, g_watch_hi;
#define WATCH(p, v, w) do { if ((p) >= g_watch_lo && (p) < g_watch_hi) rt_watch_hit((p), (v), (w)); } while (0)
#define TRACE_ENTRY(a) (c->pc = (a))
#else
#define WATCH(p, v, w) ((void)0)
#define TRACE_ENTRY(a) ((void)0)
#endif
static inline void mem_w8(uint32_t a, uint32_t v) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) { WATCH(p & 0x1FFFFF, v, 1); if (!g_isolate_cache) { g_ram[p & 0x1FFFFF] = (uint8_t)v; pgxp_mem_write(p & 0x1FFFFC); } return; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { g_scratch[p & 0x3FF] = (uint8_t)v; return; }
    mem_write8_slow(p, v);
}
static inline void mem_w16(uint32_t a, uint32_t v) {
    uint32_t p = a & 0x1FFFFFFF;
    uint16_t x = (uint16_t)v;
    if (p < 0x800000) {
        WATCH(p & 0x1FFFFE, v, 2);
        if (!g_isolate_cache) {
            memcpy(g_ram + (p & 0x1FFFFE), &x, 2);
            if (g_pgxp_pending) {   /* x and y of a packet corner stored as halves */
                uint32_t w;
                memcpy(&w, g_ram + (p & 0x1FFFFC), 4);
                pgxp_pending_write(p & 0x1FFFFC, w);
            }
        }
        return;
    }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(g_scratch + (p & 0x3FE), &x, 2); return; }
    mem_write16_slow(p, v);
}
static inline void mem_w32(uint32_t a, uint32_t v) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) { WATCH(p & 0x1FFFFC, v, 4); if (!g_isolate_cache) { memcpy(g_ram + (p & 0x1FFFFC), &v, 4); if (g_pgxp_pending) pgxp_pending_write(p & 0x1FFFFC, v); } return; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(g_scratch + (p & 0x3FC), &v, 4); return; }
    mem_write32_slow(p, v);
}

static inline uint32_t mem_lwl(uint32_t rt, uint32_t a) {
    uint32_t w = mem_r32(a & ~3u);
    switch (a & 3) {
    case 0: return (rt & 0x00FFFFFF) | (w << 24);
    case 1: return (rt & 0x0000FFFF) | (w << 16);
    case 2: return (rt & 0x000000FF) | (w << 8);
    default: return w;
    }
}
static inline uint32_t mem_lwr(uint32_t rt, uint32_t a) {
    uint32_t w = mem_r32(a & ~3u);
    switch (a & 3) {
    case 0: return w;
    case 1: return (rt & 0xFF000000) | (w >> 8);
    case 2: return (rt & 0xFFFF0000) | (w >> 16);
    default: return (rt & 0xFFFFFF00) | (w >> 24);
    }
}
static inline void mem_swl(uint32_t a, uint32_t rt) {
    uint32_t al = a & ~3u, w = mem_r32(al);
    switch (a & 3) {
    case 0: w = (w & 0xFFFFFF00) | (rt >> 24); break;
    case 1: w = (w & 0xFFFF0000) | (rt >> 16); break;
    case 2: w = (w & 0xFF000000) | (rt >> 8); break;
    default: w = rt; break;
    }
    mem_w32(al, w);
}
static inline void mem_swr(uint32_t a, uint32_t rt) {
    uint32_t al = a & ~3u, w = mem_r32(al);
    switch (a & 3) {
    case 0: w = rt; break;
    case 1: w = (w & 0x000000FF) | (rt << 8); break;
    case 2: w = (w & 0x0000FFFF) | (rt << 16); break;
    default: w = (w & 0x00FFFFFF) | (rt << 24); break;
    }
    mem_w32(al, w);
}

/* ---- control flow / system ---- */
void rt_call(CPU* c, uint32_t target);
void rt_jump(CPU* c, uint32_t target, uint32_t site);
void rt_event(CPU* c);
void rt_syscall(CPU* c);
void rt_break(CPU* c, uint32_t addr);
void rt_invalid(CPU* c, uint32_t addr, uint32_t word);
void rt_fell_off(CPU* c, uint32_t addr);
uint32_t cop0_read(CPU* c, int reg);
void cop0_write(CPU* c, int reg, uint32_t v);
void cop0_rfe(CPU* c);

/* ---- GTE ---- */
uint32_t gte_mfc2(CPU* c, int reg);
uint32_t gte_cfc2(CPU* c, int reg);
void gte_mtc2(CPU* c, int reg, uint32_t v);
void gte_ctc2(CPU* c, int reg, uint32_t v);
void gte_cmd(CPU* c, uint32_t op);
void gte_lwc2(CPU* c, int reg, uint32_t addr);
void gte_swc2(CPU* c, int reg, uint32_t addr);

/* ---- macros used by generated code ---- */
#define R(n) (c->r[n])
#define RD8(a) mem_r8(a)
#define RD16(a) mem_r16(a)
#define RD32(a) mem_r32(a)
#define WR8(a, v) mem_w8((a), (v))
#define WR16(a, v) mem_w16((a), (v))
#define WR32(a, v) mem_w32((a), (v))
#define LWL(rt, a) mem_lwl((rt), (a))
#define LWR(rt, a) mem_lwr((rt), (a))
#define SWL(a, rt) mem_swl((a), (rt))
#define SWR(a, rt) mem_swr((a), (rt))
#define CYC(n) (c->cycles += (n))
#define POLL() do { if (c->cycles >= c->next_event) rt_event(c); } while (0)
#define POLL_AT(a) do { if (c->cycles >= c->next_event) { c->pc = (a); rt_event(c); } } while (0)
#define CALL_DYN(t) rt_call(c, (t))
#define JR_DYN(t, site) rt_jump(c, (t), (site))
#define GTE_LWC2(c, r, a) gte_lwc2((c), (r), (a))
#define GTE_SWC2(c, r, a) gte_swc2((c), (r), (a))

#define MULT(a, b) do { int64_t m_ = (int64_t)(int32_t)(a) * (int64_t)(int32_t)(b); \
    c->lo = (uint32_t)m_; c->hi = (uint32_t)((uint64_t)m_ >> 32); } while (0)
#define MULTU(a, b) do { uint64_t m_ = (uint64_t)(uint32_t)(a) * (uint64_t)(uint32_t)(b); \
    c->lo = (uint32_t)m_; c->hi = (uint32_t)(m_ >> 32); } while (0)
#define DIV(a, b) do { int32_t n_ = (int32_t)(a), d_ = (int32_t)(b); \
    if (d_ == 0) { c->hi = (uint32_t)n_; c->lo = n_ >= 0 ? 0xFFFFFFFFu : 1u; } \
    else if ((uint32_t)n_ == 0x80000000u && d_ == -1) { c->hi = 0; c->lo = 0x80000000u; } \
    else { c->lo = (uint32_t)(n_ / d_); c->hi = (uint32_t)(n_ % d_); } } while (0)
#define DIVU(a, b) do { uint32_t n_ = (a), d_ = (b); \
    if (d_ == 0) { c->hi = n_; c->lo = 0xFFFFFFFFu; } \
    else { c->lo = n_ / d_; c->hi = n_ % d_; } } while (0)

#ifdef __cplusplus
}
#endif
