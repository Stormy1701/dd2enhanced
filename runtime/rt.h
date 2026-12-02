// Internal runtime interfaces shared by the hardware/BIOS modules.
#pragma once
#include "recomp.h"
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

constexpr uint64_t CPU_HZ = 33868800;
constexpr uint64_t NTSC_LINES = 263;
constexpr uint64_t CYCLES_PER_LINE = 2152;                 // ~33.8688MHz / 15734Hz
constexpr uint64_t CYCLES_PER_FRAME = CYCLES_PER_LINE * NTSC_LINES;

extern CPU g_cpu;

// ---- extension RAM ----
// Physical 0x00800000-0x00FFFFFF (KSEG0 0x80800000+): unused on the PS1, backed
// by host memory for enhancements. The 2MB main RAM keeps its mirroring.
constexpr uint32_t EXT_RAM_BASE = 0x00800000, EXT_RAM_SIZE = 0x00800000;
constexpr uint32_t EXT_ZONES = 0x80800000, EXT_ZONES_END = 0x80A00000;   // track zones (hooks.cpp)
// Race primitive arenas (hooks.cpp). GPU packets link with 24-bit
// addresses, so these must stay below 0x81000000.
constexpr uint32_t EXT_PRIM = 0x80A00000, EXT_PRIM_SIZE = 0x00100000;     // two arenas
constexpr uint32_t EXT_HEAP = 0x80C00000, EXT_HEAP_END = 0x81000000;     // malloc overflow arena (bios.cpp)
extern uint8_t g_ext_ram[EXT_RAM_SIZE];

// ---- logging ----
enum LogCh : uint32_t {
    LOG_BIOS = 1, LOG_CD = 2, LOG_DMA = 4, LOG_IRQ = 8, LOG_GPU = 16, LOG_SPU = 32,
    LOG_MEM = 64, LOG_DISPATCH = 128, LOG_PAD = 256, LOG_MDEC = 512, LOG_TRACE = 0x1000,
};
extern uint32_t g_log_mask;
void rt_log(uint32_t ch, const char* fmt, ...);
[[noreturn]] void rt_fatal(const char* fmt, ...);
#define LOG(ch, ...) do { if (g_log_mask & (ch)) rt_log((ch), __VA_ARGS__); } while (0)

// ---- interrupts ----
enum Irq : uint32_t {
    IRQ_VBLANK = 0, IRQ_GPU = 1, IRQ_CDROM = 2, IRQ_DMA = 3, IRQ_TMR0 = 4,
    IRQ_TMR1 = 5, IRQ_TMR2 = 6, IRQ_PAD = 7, IRQ_SIO = 8, IRQ_SPU = 9,
};
void irq_raise(Irq n);
uint32_t irq_read(uint32_t off);
void irq_write(uint32_t off, uint32_t v);
bool irq_pending();               // I_STAT & I_MASK
void cpu_check_irq(CPU* c);       // deliver now if enabled

// ---- scheduler ----
enum EventId { EV_VBLANK, EV_HBLANK_TMR, EV_CDROM, EV_CDROM_READ, EV_DMA, EV_SPU, EV_GPU, EV_MDEC, EV_TIMER, EV_COUNT };
void sched_at(EventId id, uint64_t when);
void sched_in(EventId id, uint64_t delta);
void sched_cancel(EventId id);
void sched_run(CPU* c);
uint64_t now();

// ---- devices ----
void timers_init();
uint32_t timers_read(uint32_t off);
void timers_write(uint32_t off, uint32_t v);
void timers_on_vblank(bool start);

uint32_t dma_read(uint32_t off);
void dma_write(uint32_t off, uint32_t v);
void dma_event();
extern uint32_t g_dma_packet;     // RAM address of the GPU packet being sent by linked-list DMA (0 otherwise)
extern uint32_t g_dma_word_addr;  // RAM address of the GP0 word being sent by DMA (0 otherwise)
extern uint32_t g_dma_ot_entry;   // last empty (ordering-table) packet passed in the current list
extern uint32_t g_dma_list_no;    // linked-list DMA transfers started so far
extern bool g_in_race;            // between race-start and race-end zone setup (hooks.cpp)
extern bool g_dma_backdrop;       // packet is linked at an ordering table's deepest entry (the sky)

void cdrom_init();
uint32_t cdrom_read(uint32_t off);
void cdrom_write(uint32_t off, uint32_t v);
void cdrom_event();
void cdrom_read_event();
uint32_t cdrom_dma_read_word();
void cdrom_audio_mix(int16_t* out, int frames);   // CD-DA/XA into SPU

void gpu_init();
uint32_t gpu_read(uint32_t off);
void gpu_write(uint32_t off, uint32_t v);
void gpu_gp0(uint32_t v);
void gpu_gp1(uint32_t v);
uint32_t gpu_gpuread();
void gpu_vblank();
void gpu_list_end();
void gpu_dma_list(uint32_t addr);              // walk a linked list (otsort.cpp)
void ot_cleared(uint32_t top, uint32_t n);    // ordering table cleared by OTC DMA
uint32_t gpu_stat();

void spu_init();
uint32_t spu_read16(uint32_t off);
void spu_write16(uint32_t off, uint32_t v);
void spu_dma_write(uint32_t v);
uint32_t spu_dma_read();
void spu_tick_frame();

void mdec_init();
uint32_t mdec_read(uint32_t off);
void mdec_write(uint32_t off, uint32_t v);
void mdec_dma_in(uint32_t v);
uint32_t mdec_dma_out();
bool mdec_out_ready();

uint32_t sio_read(uint32_t off, int width);
void sio_write(uint32_t off, uint32_t v, int width);

// ---- BIOS HLE ----
void bios_init();
void bios_call(CPU* c, uint32_t table);
void bios_vblank(CPU* c);
void hooks_vblank();                     // per-frame game patches (hooks.cpp)
bool bios_irq(CPU* c);             // returns true if delivered
void bios_exec_child(CPU* c, uint32_t header, uint32_t argc, uint32_t argv);

// ---- disc ----
struct Disc {
    bool open(const std::string& path);                 // a .cue sheet or a .chd
    bool read_sector(uint32_t lba, uint8_t* out2352);   // lba = absolute (MSF - 150)
    int track_count() const { return (int)tracks.size(); }
    uint32_t track_start(int t) const;                  // absolute LBA of INDEX 01
    uint32_t lead_out() const { return total_sectors; }
    bool is_audio_at(uint32_t lba) const;
    void close();

    // All LBAs absolute. A track covers [start, start + sectors); its sectors
    // come from files[file] at (lba - file_lba) * 2352, except those before
    // data_lba (a cue PREGAP, not stored in the file), which read as silence.
    // Fits both one BIN per track and one combined BIN for the whole disc.
    // For a CHD, a stored sector is frame chd_frame + (lba - data_lba) instead.
    struct Track { int file = 0; bool audio = false;
                   uint32_t start = 0, sectors = 0, index1 = 0, file_lba = 0, data_lba = 0, chd_frame = 0; };
    std::vector<Track> tracks;
    std::vector<FILE*> files;
    uint32_t total_sectors = 0;

private:
    bool open_cue(const std::string& cue_path);
    bool open_chd(const std::string& chd_path);
    bool read_chd_frame(uint32_t frame, bool audio, uint8_t* out2352);
    struct _chd_file* chd = nullptr;
    std::vector<uint8_t> hunk;          // the last hunk decoded
    uint32_t hunk_num = ~0u, frames_per_hunk = 0, chd_frames = 0;
};
extern Disc g_disc;

// Is the image at cue_path the disc this build was recompiled from, Destruction
// Derby 2 (USA, Canada), SCUS-94350? serial gets the boot serial the disc names.
enum DiscCheck { DISC_GAME_OK, DISC_GAME_UNREADABLE, DISC_GAME_NOT_PS1, DISC_GAME_OTHER, DISC_GAME_OTHER_VERSION };
DiscCheck disc_check_game(const std::string& cue_path, std::string* serial = nullptr);

// ---- host / frontend ----
void host_init(int scale_hint);
void host_frame(bool present);           // pump events, present, pace
bool host_quit_requested();
void host_pad_read(int port, uint8_t* out, int maxlen, int* len);
void host_audio_push(const int16_t* stereo, int frames);
void host_error_box(const char* msg);    // visible error for windowed builds (no console)
struct HostConfig {
    int render_width = 2560, render_height = 1440;
    bool widescreen = true;
    bool pgxp = true;
    bool texture_filter = true;   // bilinear filtering of 3D textures
    float draw_distance = 2.0f;
    bool full_track = true;       // keep every track zone resident and drawn (no pop-in)
    bool unlock_all_tracks = false;   // dev: every race + bonus track selectable
    // gameplay / controller features (in-game settings menu, [game] and [input])
    int ai_difficulty = 1;        // 0 easy, 1 medium (the game's own), 2 hard
    int catch_up = 1;             // AI catch-up (rubber band): 0 off (the game's own), 1 mild, 2 strong
    bool ai_pits = true;          // computer drivers make one pit stop per race when damaged
    bool auto_repair = false;     // pit stop repairs every zone at once
    bool sand_grip = true;        // Chalk Canyon: more grip in the sand pit at the first jump
    bool autosave = true;         // championship progress written to the memory card
    bool full_detail_cars = true; // opponents' cars use the near model at every distance
    int vibration = 100;          // rumble strength, percent (0 = off)
    bool trigger_effects = true;  // DualSense adaptive triggers
    int prompts = 0;              // button prompts: 0 auto (last pad used), 1 Xbox, 2 PlayStation
    bool speed_kph = true;        // race HUD speed in km/h (false: the game's mph)
    bool hd_sky = true;           // races: HD sky panorama (hd/sky_<track>.png) instead of the game's dome
    bool headless = false;
    bool skip_fmv = false;
    bool unthrottled = false;
    int max_frames = 0;
    std::string disc_path;
    std::string save_dir = "saves";
};
extern HostConfig g_cfg;

// ---- dispatch helpers ----
RecompFunc dispatch_lookup(uint32_t addr, const char** module_name);
void rt_dump_state(CPU* c);
