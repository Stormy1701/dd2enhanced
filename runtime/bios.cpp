// High-level emulation of the PS1 BIOS/kernel functions used by DD2.
#include "rt.h"
#include <csetjmp>
#include <string>

static inline uint32_t rd32(uint32_t a) { return mem_r32(a); }
static inline void wr32(uint32_t a, uint32_t v) { mem_w32(a, v); }
static inline uint8_t rd8(uint32_t a) { return (uint8_t)mem_r8(a); }
static inline void wr8(uint32_t a, uint32_t v) { mem_w8(a, v); }

static std::string read_cstr(uint32_t a, size_t max = 4096) {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        char ch = (char)rd8(a + (uint32_t)i);
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}

// ------------------------------------------------------------------ events
struct Event { uint32_t cls = 0, spec = 0, mode = 0, func = 0, status = 0; };
static constexpr int MAX_EVENTS = 32;
static Event events[MAX_EVENTS];
enum { EV_FREE = 0, EV_DISABLED = 0x1000, EV_ENABLED = 0x2000, EV_READY = 0x4000 };

static void deliver_event(CPU* c, uint32_t cls, uint32_t spec) {
    for (auto& e : events) {
        if (e.status != EV_ENABLED || e.cls != cls || e.spec != spec) continue;
        if (e.mode == 0x2000) {
            e.status = EV_READY;
        } else if (e.mode == 0x1000 && e.func) {
            CPU saved = *c;
            rt_call(c, e.func);
            uint64_t cyc = c->cycles, nev = c->next_event;
            *c = saved;
            c->cycles = cyc;
            c->next_event = nev;
        }
    }
}

// ------------------------------------------------------------------ exceptions
static uint32_t custom_exit;            // jmp_buf address from SetCustomExitFromException
static jmp_buf irq_return;
static bool irq_active;
static uint32_t clear_rcnt_mask = 0xF;  // ChangeClearRCnt: BIOS acks these root counters
static bool clear_pad = true;

bool bios_irq(CPU* c) {
    CPU saved = *c;
    c->in_irq = 1;
    c->sr = (c->sr & ~0x3Fu) | ((c->sr << 2) & 0x3Cu);
    irq_active = true;

    // BIOS-internal handlers: root counter events (RCnt0-2 = timers, RCnt3 = vblank)
    uint32_t stat = irq_read(0), mask = irq_read(1);
    static const Irq rc_irq[4] = {IRQ_TMR0, IRQ_TMR1, IRQ_TMR2, IRQ_VBLANK};
    for (int n = 0; n < 4; n++) {
        if (!(stat & mask & (1u << rc_irq[n]))) continue;
        deliver_event(c, 0xF2000000u | n, 0x0002);
        if ((clear_rcnt_mask >> n) & 1) irq_write(0, ~(1u << rc_irq[n]));
    }
    if (clear_pad && (stat & 1)) irq_write(0, ~1u);

    if (custom_exit && irq_pending()) {
        if (setjmp(irq_return) == 0) {
            uint32_t b = custom_exit;
            c->r[31] = rd32(b + 0);
            c->r[29] = rd32(b + 4);
            c->r[30] = rd32(b + 8);
            for (int i = 0; i < 8; i++) c->r[16 + i] = rd32(b + 12 + 4 * i);
            c->r[28] = rd32(b + 44);
            c->r[2] = 1;
            rt_call(c, c->r[31]);
        }
    }
    irq_active = false;
    uint64_t cyc = c->cycles, nev = c->next_event;
    *c = saved;
    c->cycles = cyc;
    c->next_event = nev;
    c->in_irq = 0;
    return true;
}

// ------------------------------------------------------------------ pads
static uint32_t pad_buf[2], pad_len[2];
static bool pad_started;

void bios_vblank(CPU* c) {
    (void)c;
    if (!pad_started) return;
    for (int port = 0; port < 2; port++) {
        if (!pad_buf[port]) continue;
        uint8_t data[34];
        int len = 0;
        host_pad_read(port, data, (int)sizeof data, &len);
        uint32_t n = std::min<uint32_t>(pad_len[port], (uint32_t)len);
        for (uint32_t i = 0; i < n; i++) wr8(pad_buf[port] + i, data[i]);
    }
}

// ------------------------------------------------------------------ heap
// Allocator metadata lives on the host so guest buffer overruns (sector-rounded
// CD reads are common) cannot corrupt it. Placement follows the BIOS: first
// fit from the heap start, 4-byte header gap before each returned pointer.
struct HeapBlock { uint32_t addr, size; bool used; };   // addr = header address
static std::vector<HeapBlock> heap;
static uint32_t heap_base, heap_end;

static void heap_init(uint32_t base, uint32_t size) {
    heap_base = (base + 3) & ~3u;
    heap_end = (base + size) & ~3u;
    // Retail units have 2MB; the game sizes its heap for 8MB. Keep the top
    // 64KB for the stack.
    uint32_t cap = 0x801F0000u;
    if ((heap_base & 0xFF000000u) == 0x80000000u && heap_end > cap) heap_end = cap;
    heap.clear();
    heap.push_back({heap_base, heap_end - heap_base, false});
    // Overflow arena in extension RAM: only used once the real heap is full
    // (e.g. extra cached models when the whole track is drawn).
    if ((heap_base & 0xFF000000u) == 0x80000000u) heap.push_back({EXT_HEAP, EXT_HEAP_END - EXT_HEAP, false});
}

static uint32_t heap_used_bytes() {
    uint32_t u = 0;
    for (auto& b : heap) if (b.used) u += b.size;
    return u;
}

static uint32_t heap_alloc(uint32_t n) {
    uint32_t need = ((n + 3) & ~3u) + 4;
    for (size_t i = 0; i < heap.size(); i++) {
        HeapBlock& b = heap[i];
        if (b.used || b.size < need) continue;
        if (b.size - need >= 16) {
            HeapBlock rest{b.addr + need, b.size - need, false};
            b.size = need;
            heap.insert(heap.begin() + (ptrdiff_t)i + 1, rest);
        }
        heap[i].used = true;
        LOG(LOG_BIOS, "malloc(%u) = %08x", n, heap[i].addr + 4);
        return heap[i].addr + 4;
    }
    uint32_t largest = 0;
    for (auto& b : heap) if (!b.used) largest = std::max(largest, b.size);
    rt_log(LOG_BIOS, "malloc(%u) failed: used=%u free_largest=%u blocks=%u", n, heap_used_bytes(), largest,
           (unsigned)heap.size());
    static int dumps = 0;
    if (dumps++ < 1)
        for (auto& b : heap) rt_log(LOG_BIOS, "  block %08x size %u %s", b.addr, b.size, b.used ? "used" : "free");
    return 0;
}

static int heap_find(uint32_t a) {
    for (size_t i = 0; i < heap.size(); i++)
        if (heap[i].addr + 4 == a && heap[i].used) return (int)i;
    return -1;
}

static void heap_free(uint32_t a) {
    if (!a) return;
    int i = heap_find(a);
    if (i < 0) { LOG(LOG_BIOS, "free(%08x): not an allocation", a); return; }
    heap[i].used = false;
    auto adjacent = [](const HeapBlock& a, const HeapBlock& b) { return a.addr + a.size == b.addr; };
    if ((size_t)i + 1 < heap.size() && !heap[i + 1].used && adjacent(heap[i], heap[i + 1])) {
        heap[i].size += heap[i + 1].size;
        heap.erase(heap.begin() + i + 1);
    }
    if (i > 0 && !heap[i - 1].used && adjacent(heap[i - 1], heap[i])) {
        heap[i - 1].size += heap[i].size;
        heap.erase(heap.begin() + i);
    }
    LOG(LOG_BIOS, "free(%08x)", a);
}

static uint32_t heap_block_size(uint32_t a) {
    int i = heap_find(a);
    return i < 0 ? 0 : heap[i].size - 4;
}

// ------------------------------------------------------------------ printf
static std::string format(CPU* c, uint32_t fmt, int first_arg) {
    std::string f = read_cstr(fmt), out;
    int argi = first_arg;
    auto arg = [&]() -> uint32_t {
        int i = argi++;
        if (i < 4) return c->r[4 + i];
        return rd32(c->r[29] + 4 * i);
    };
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] != '%') { out.push_back(f[i]); continue; }
        std::string spec = "%";
        while (++i < f.size() && strchr("-+ #0123456789.lh", f[i])) if (f[i] != 'l' && f[i] != 'h') spec.push_back(f[i]);
        if (i >= f.size()) break;
        char t = f[i];
        char buf[256];
        switch (t) {
        case 'd': case 'i': spec += 'd'; snprintf(buf, sizeof buf, spec.c_str(), (int)arg()); out += buf; break;
        case 'u': case 'x': case 'X': case 'o': spec += t; snprintf(buf, sizeof buf, spec.c_str(), arg()); out += buf; break;
        case 'p': snprintf(buf, sizeof buf, "%08x", arg()); out += buf; break;
        case 'c': out.push_back((char)arg()); break;
        case 's': { spec += 's'; std::string s = read_cstr(arg()); snprintf(buf, sizeof buf, spec.c_str(), s.c_str()); out += buf; break; }
        case '%': out.push_back('%'); break;
        default: out.push_back(t); break;
        }
    }
    return out;
}

// ------------------------------------------------------------------ files (memory card)
// Memory card (runtime/memcard.cpp)
void mc_init(const std::string& p);
bool mc_present(uint32_t port);
int mc_open(const std::string& full, uint32_t mode);
int mc_read(int fd, uint32_t buf, uint32_t len);
int mc_write(int fd, uint32_t buf, uint32_t len);
int mc_lseek(int fd, int32_t off, int whence);
int mc_close(int fd);
uint32_t mc_firstfile(const std::string& full, uint32_t dirent);
uint32_t mc_nextfile(uint32_t dirent);
bool mc_erase(const std::string& full);
bool mc_format();
void mc_raw_write(uint32_t sector, uint32_t buf);
void mc_raw_read(uint32_t sector, uint32_t buf);

// Pending completion spec for the software (F4000001) and hardware
// (F0000011) card event classes: 0x0004 done, 0x0100 timeout (no card).
static uint32_t card_pending_sw, card_pending_hw;
static void card_complete(uint32_t port) {
    uint32_t spec = mc_present(port) ? 0x0004 : 0x0100;
    card_pending_sw = card_pending_hw = spec;
}
static void card_check_event(Event& e) {
    if (e.status != EV_ENABLED) return;
    if (e.cls == 0xF4000001u && card_pending_sw && e.spec == card_pending_sw) { e.status = EV_READY; card_pending_sw = 0; }
    if (e.cls == 0xF0000011u && card_pending_hw && e.spec == card_pending_hw) { e.status = EV_READY; card_pending_hw = 0; }
}

// ------------------------------------------------------------------ dispatch
static uint32_t rand_state = 0x24040001;

static void a0(CPU* c, uint32_t fn) {
    uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6];
    uint32_t& v0 = c->r[2];
    switch (fn) {
    case 0x10: { std::string s = read_cstr(a0); v0 = (uint32_t)atoi(s.c_str()); break; }
    case 0x13:   // setjmp
        wr32(a0 + 0, c->r[31]); wr32(a0 + 4, c->r[29]); wr32(a0 + 8, c->r[30]);
        for (int i = 0; i < 8; i++) wr32(a0 + 12 + 4 * i, c->r[16 + i]);
        wr32(a0 + 44, c->r[28]);
        v0 = 0;
        break;
    case 0x15: { uint32_t d = a0; while (rd8(d)) d++; uint32_t s = a1; uint8_t ch; do { ch = rd8(s++); wr8(d++, ch); } while (ch); v0 = a0; break; }
    case 0x17: { std::string x = read_cstr(a0), y = read_cstr(a1); int r = strcmp(x.c_str(), y.c_str()); v0 = (uint32_t)(r < 0 ? -1 : r > 0 ? 1 : 0); break; }
    case 0x18: { std::string x = read_cstr(a0, a2), y = read_cstr(a1, a2); int r = strncmp(x.c_str(), y.c_str(), a2); v0 = (uint32_t)(r < 0 ? -1 : r > 0 ? 1 : 0); break; }
    case 0x19: { uint32_t d = a0, s = a1; uint8_t ch; do { ch = rd8(s++); wr8(d++, ch); } while (ch); v0 = a0; break; }
    case 0x1B: { uint32_t n = 0; while (rd8(a0 + n)) n++; v0 = n; break; }
    case 0x25: v0 = (uint32_t)toupper((int)(a0 & 0xFF)); break;
    case 0x26: v0 = (uint32_t)tolower((int)(a0 & 0xFF)); break;
    case 0x2A: for (uint32_t i = 0; i < a2; i++) wr8(a0 + i, rd8(a1 + i)); v0 = a0; break;  // memcpy
    case 0x2B: for (uint32_t i = 0; i < a2; i++) wr8(a0 + i, a1); v0 = a0; break;           // memset
    case 0x2E: { v0 = 0; for (uint32_t i = 0; i < a2; i++) if (rd8(a0 + i) == (a1 & 0xFF)) { v0 = a0 + i; break; } break; }
    case 0x2F: rand_state = rand_state * 0x41C64E6D + 0x3039; v0 = (rand_state >> 16) & 0x7FFF; break;
    case 0x30: rand_state = a0; break;
    case 0x33: v0 = heap_alloc(a0); LOG(LOG_BIOS, "  malloc caller2=%08x", rd32(c->r[29] + 16)); break;
    case 0x34: LOG(LOG_BIOS, "  free caller2=%08x", rd32(c->r[29] + 16)); heap_free(a0); break;
    case 0x37: { v0 = heap_alloc(a0 * a1); for (uint32_t i = 0; v0 && i < a0 * a1; i++) wr8(v0 + i, 0); break; }
    case 0x38: {   // realloc
        if (!a0) { v0 = heap_alloc(a1); break; }
        if (!a1) { heap_free(a0); v0 = 0; break; }
        uint32_t old = heap_block_size(a0);
        if (old >= a1) {
            // BIOS realloc frees then re-allocates first-fit, which lands in
            // place: shrink the block and return the tail to the heap.
            int bi = heap_find(a0);
            uint32_t need = ((a1 + 3) & ~3u) + 4;
            if (bi >= 0 && heap[bi].size - need >= 16) {
                HeapBlock rest{heap[bi].addr + need, heap[bi].size - need, false};
                heap[bi].size = need;
                heap.insert(heap.begin() + bi + 1, rest);
                if ((size_t)bi + 2 < heap.size() && !heap[bi + 2].used) {
                    heap[bi + 1].size += heap[bi + 2].size;
                    heap.erase(heap.begin() + bi + 2);
                }
            }
            v0 = a0;
            break;
        }
        uint32_t n = heap_alloc(a1);
        for (uint32_t i = 0; n && i < std::min(old, a1); i++) wr8(n + i, rd8(a0 + i));
        heap_free(a0);
        v0 = n;
        break;
    }
    case 0x39: heap_init(a0, a1); LOG(LOG_BIOS, "InitHeap(%08x, %x)", a0, a1); break;
    case 0x3F: { std::string s = format(c, a0, 1); rt_log(LOG_BIOS, "[printf] %s", s.c_str()); v0 = (uint32_t)s.size(); break; }
    case 0x43: bios_exec_child(c, a0, a1, a2); break;
    case 0x44: v0 = 0; break;                              // FlushCache
    case 0x49: gpu_gp1(0x04000000); gpu_gp0(a0); break;   // GPU_cw
    case 0x70: case 0x71: case 0x72: v0 = 0; break;      // _bu_init / _96_init / CdRemove
    case 0xAB: card_complete(a0); v0 = 1; LOG(LOG_BIOS, "_card_info(%x)", a0); break;
    case 0xAC: card_complete(a0); v0 = 1; LOG(LOG_BIOS, "_card_load(%x)", a0); break;
    case 0xAD: v0 = 0; break;                             // _card_auto
    default:
        rt_log(LOG_BIOS, "unimplemented A0:%02X (a0=%08x a1=%08x ra=%08x)", fn, a0, a1, c->r[31]);
        v0 = 0;
        break;
    }
}

static void b0(CPU* c, uint32_t fn) {
    uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6], a3 = c->r[7];
    uint32_t& v0 = c->r[2];
    switch (fn) {
    case 0x07: deliver_event(c, a0, a1); v0 = 1; break;
    case 0x08: {   // OpenEvent
        v0 = 0xFFFFFFFF;
        for (int i = 0; i < MAX_EVENTS; i++) {
            if (events[i].status != EV_FREE) continue;
            events[i] = {a0, a1, a2, a3, EV_DISABLED};
            v0 = 0xF1000000u | i;
            break;
        }
        LOG(LOG_BIOS, "OpenEvent(%08x, %04x, %04x, %08x) = %08x", a0, a1, a2, a3, v0);
        break;
    }
    case 0x09: events[a0 & 0xFF % MAX_EVENTS].status = EV_FREE; v0 = 1; break;
    case 0x0A: {   // WaitEvent
        Event& e = events[(a0 & 0xFF) % MAX_EVENTS];
        int guard = 0;
        card_check_event(e);
        while (e.status != EV_READY && guard++ < 600) {
            c->cycles = c->next_event;
            rt_event(c);
        }
        if (e.status == EV_READY) e.status = EV_ENABLED;
        v0 = 1;
        break;
    }
    case 0x0B: {   // TestEvent
        Event& e = events[(a0 & 0xFF) % MAX_EVENTS];
        card_check_event(e);
        if (e.status == EV_READY) { e.status = EV_ENABLED; v0 = 1; } else v0 = 0;
        break;
    }
    case 0x0C: events[(a0 & 0xFF) % MAX_EVENTS].status = EV_ENABLED; v0 = 1; break;
    case 0x0D: events[(a0 & 0xFF) % MAX_EVENTS].status = EV_DISABLED; v0 = 1; break;
    case 0x12: pad_buf[0] = a0; pad_len[0] = a1; pad_buf[1] = a2; pad_len[1] = a3;
        LOG(LOG_PAD, "InitPad(%08x,%u,%08x,%u)", a0, a1, a2, a3); v0 = 2; break;
    case 0x13: pad_started = true; c->sr |= 0x401; v0 = 1; break;
    case 0x14: pad_started = false; v0 = 1; break;
    case 0x15: pad_buf[0] = a0; pad_len[0] = 34; pad_buf[1] = a0 + 34; pad_len[1] = 34; pad_started = true; v0 = 1; break;
    case 0x16: v0 = 0xFFFFFFFF; break;
    case 0x17:   // ReturnFromException
        if (irq_active) longjmp(irq_return, 1);
        break;
    case 0x18: custom_exit = 0; break;
    case 0x19: custom_exit = a0; LOG(LOG_BIOS, "SetCustomExitFromException(%08x) ra=%08x", a0, rd32(a0)); break;
    case 0x32: {
        std::string n = read_cstr(a0);
        v0 = (uint32_t)mc_open(n, a1);
        if ((int)v0 >= 0) card_complete(0);
        rt_log(LOG_BIOS, "open(\"%s\", %x) = %d", n.c_str(), a1, (int)v0);
        break;
    }
    case 0x33: v0 = (uint32_t)mc_lseek((int)a0, (int32_t)a1, (int)a2); break;
    case 0x34: v0 = (uint32_t)mc_read((int)a0, a1, a2); if ((int)v0 >= 0) card_complete(0); break;
    case 0x35: v0 = (uint32_t)mc_write((int)a0, a1, a2); if ((int)v0 >= 0) card_complete(0);
        rt_log(LOG_BIOS, "write(fd %d, %u bytes) = %d", (int)a0, a2, (int)v0); break;
    case 0x36: v0 = (uint32_t)mc_close((int)a0); break;
    case 0x3F: rt_log(LOG_BIOS, "[puts] %s", read_cstr(a0).c_str()); break;
    case 0x41: v0 = mc_format() ? 1 : 0; rt_log(LOG_BIOS, "format(\"%s\")", read_cstr(a0).c_str()); break;
    case 0x42: v0 = mc_firstfile(read_cstr(a0), a1); LOG(LOG_BIOS, "firstfile(\"%s\") = %08x", read_cstr(a0).c_str(), v0); break;
    case 0x43: v0 = mc_nextfile(a0); break;
    case 0x45: v0 = mc_erase(read_cstr(a0)) ? 1 : 0; rt_log(LOG_BIOS, "erase(\"%s\") = %u", read_cstr(a0).c_str(), v0); break;
    case 0x4A: case 0x4B: case 0x4C: v0 = 1; break; // Init/Start/StopCARD
    case 0x4E: if (mc_present(a0)) mc_raw_write(a1, a2); card_complete(a0); v0 = 1; break;   // _card_write
    case 0x4F: if (mc_present(a0)) mc_raw_read(a1, a2); card_complete(a0); v0 = 1; break;    // _card_read
    case 0x50: v0 = 1; break;
    case 0x5B: clear_pad = a0 != 0; v0 = 1; break;  // ChangeClearPad
    default:
        rt_log(LOG_BIOS, "unimplemented B0:%02X (a0=%08x a1=%08x ra=%08x)", fn, a0, a1, c->r[31]);
        v0 = 0;
        break;
    }
}

static void c0(CPU* c, uint32_t fn) {
    uint32_t a0 = c->r[4], a1 = c->r[5];
    uint32_t& v0 = c->r[2];
    switch (fn) {
    case 0x0A: {   // ChangeClearRCnt(t, flag) -> old flag
        uint32_t t = a0 & 3;
        v0 = (clear_rcnt_mask >> t) & 1;
        clear_rcnt_mask = (clear_rcnt_mask & ~(1u << t)) | ((a1 ? 1u : 0u) << t);
        break;
    }
    default:
        rt_log(LOG_BIOS, "unimplemented C0:%02X (a0=%08x ra=%08x)", fn, a0, c->r[31]);
        v0 = 0;
        break;
    }
}

void bios_call(CPU* c, uint32_t table) {
    uint32_t fn = c->r[9] & 0xFF;
    LOG(LOG_BIOS, "BIOS %02X:%02X a0=%08x a1=%08x a2=%08x ra=%08x", table, fn, c->r[4], c->r[5], c->r[6], c->r[31]);
    switch (table) {
    case 0xA0: a0(c, fn); break;
    case 0xB0: b0(c, fn); break;
    default: c0(c, fn); break;
    }
}

void bios_exec_child(CPU* c, uint32_t hdr, uint32_t argc, uint32_t argv) {
    uint32_t pc0 = rd32(hdr + 0), gp0 = rd32(hdr + 4);
    uint32_t b_addr = rd32(hdr + 0x18), b_size = rd32(hdr + 0x1C);
    uint32_t s_addr = rd32(hdr + 0x20), s_size = rd32(hdr + 0x24);
    rt_log(LOG_BIOS, "Exec pc=%08x gp=%08x bss=%08x+%x stack=%08x+%x", pc0, gp0, b_addr, b_size, s_addr, s_size);
    if (pc0 == 0x80100E8Cu) {
        // NTSCINTR/NTSCXTRO movie players: the stream name is at +0x68
        // (e.g. "\INTRO.STR;1"). Play it natively instead of running the player.
        std::string n = read_cstr(0x80100068, 32);
        size_t a = n.find_last_of('\\'), b = n.find(';');
        n = n.substr(a == std::string::npos ? 0 : a + 1, b == std::string::npos ? std::string::npos : b - (a == std::string::npos ? 0 : a + 1));
        void fmv_play(const std::string& file);
        if (!g_cfg.skip_fmv) fmv_play(n);
        else rt_log(LOG_BIOS, "Exec: skipping FMV %s", n.c_str());
        c->r[2] = 1;
        return;
    }
    for (uint32_t i = 0; i < b_size; i += 4) wr32(b_addr + i, 0);
    CPU saved = *c;
    if (s_addr) c->r[29] = c->r[30] = s_addr + s_size;
    c->r[28] = gp0;
    c->r[4] = argc;
    c->r[5] = argv;
    c->r[31] = 0;   // child returns via jr ra -> back here
    rt_call(c, pc0);
    uint32_t ret = c->r[2];
    uint64_t cyc = c->cycles, nev = c->next_event;
    uint32_t sr = c->sr;
    *c = saved;
    c->cycles = cyc;
    c->next_event = nev;
    c->sr = sr;
    c->r[2] = ret ? ret : 1;
}

void bios_init() {
    for (auto& e : events) e = Event{};
    custom_exit = 0;
    mc_init(g_cfg.save_dir + "/card1.mcd");
    // Kernel memory: leave the low 64KB zeroed. Some libraries peek at the
    // A0/B0/C0 vectors; point them at harmless `jr ra` stubs.
    wr32(0xA0, 0x03E00008); wr32(0xA4, 0);
    wr32(0xB0, 0x03E00008); wr32(0xB4, 0);
    wr32(0xC0, 0x03E00008); wr32(0xC4, 0);
}
