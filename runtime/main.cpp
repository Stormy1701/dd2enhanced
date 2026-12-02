// Entry point: mount the disc, load the boot executable into RAM from the
// user's own disc image, initialise devices and run the recompiled code.
#include "rt.h"
#include "render.h"
#include "pgxp.h"
#include <cstdlib>
#include <filesystem>
#include <string>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

HostConfig g_cfg;
void config_load(const std::string& path);
extern int g_screenshot_frame;
extern std::string g_screenshot_path;
bool iso_read_file(const std::string& name, std::vector<uint8_t>& out);
void headless_set_script(const std::string& s);
extern int g_dump_every;
extern std::string g_record_wav;
extern DisplayInfo g_last_display;

static void usage() {
    fprintf(stderr,
            "usage: dd2recomp --disc <game.cue|game.chd> [options]\n"
            "  --headless            no window (software renderer)\n"
            "  --frames N            exit after N frames\n"
            "  --dump-every N        headless: write frame/VRAM BMPs every N frames\n"
            "  --press LIST          headless: scripted input, e.g. start@300,cross@420+10\n"
            "  --log MASK            log channels (hex): 1 bios 2 cd 4 dma 8 irq 10 gpu 20 spu 40 mem 80 dispatch\n"
            "  --data DIR            keep settings, saves, screenshots and the log in DIR\n"
            "  --no-widescreen --no-pgxp --no-filter\n");
}

// Look for a .cue or .chd in the exe's folder and the folders directly inside it.
std::string find_disc() {
    namespace fs = std::filesystem;
    std::vector<fs::path> roots;
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    if (GetModuleFileNameW(nullptr, buf, MAX_PATH)) roots.push_back(fs::path(buf).parent_path());
#else
    roots.push_back(fs::current_path());
#endif
    std::string fallback;
    for (const fs::path& r : roots) {
        std::error_code ec;
        std::vector<fs::path> dirs{r};
        for (fs::directory_iterator it(r, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_directory(ec)) dirs.push_back(it->path());
        for (const fs::path& d : dirs) {
            std::error_code ec2;
            for (fs::directory_iterator it(d, ec2), end; !ec2 && it != end; it.increment(ec2)) {
                fs::path p = it->path();
                std::string ext = p.extension().string();
                for (char& ch : ext) ch = (char)tolower((unsigned char)ch);
                if (ext != ".cue" && ext != ".chd") continue;
                if (disc_check_game(p.string()) == DISC_GAME_OK) return p.string();
                std::string name = p.filename().string();
                if (fallback.empty() || (name.find("Derby") != std::string::npos &&
                                         fs::path(fallback).filename().string().find("Derby") == std::string::npos))
                    fallback = p.string();
            }
        }
    }
    return fallback;
}

int main(int argc, char** argv) {
    // One folder for everything the game writes (settings, saves, screenshots, the log),
    // which are all relative to the working directory: --data DIR, or the folder
    // RecompLauncher passes in RECOMPLAUNCHER_DATA. Without either, nothing changes.
    {
        std::string data;
        if (const char* e = getenv("RECOMPLAUNCHER_DATA")) data = e;
        for (int i = 1; i + 1 < argc; i++)
            if (std::string(argv[i]) == "--data") data = argv[i + 1];
        if (!data.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(data, ec);
            std::filesystem::current_path(data, ec);
            if (ec) fprintf(stderr, "cannot use data folder %s: %s\n", data.c_str(), ec.message().c_str());
        }
    }
#ifndef DD2_HEADLESS_ONLY
    config_load("dd2recomp.ini");
    // Settings launcher, unless the command line already says what to run.
    {
        bool force = false, skip = false;
        for (int i = 1; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--launcher") force = true;
            else if (a == "--no-launcher" || a == "--disc" || a == "--headless" || a == "--press" || a == "--shots" ||
                     a == "--test-func" || a == "--mc-selftest" || a == "--mc-selftest-keep" || a == "--frames")
                skip = true;
        }
        int config_int(const char* key, int def);
        bool run_launcher(const std::string& ini_path);
        if (force || (!skip && config_int("launcher.show", 1))) {
            if (!run_launcher("dd2recomp.ini")) return 0;
            config_load("dd2recomp.ini");
        }
    }
#endif
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { if (i + 1 >= argc) { usage(); exit(2); } return argv[++i]; };
        if (a == "--disc") g_cfg.disc_path = next();
        else if (a == "--headless") g_cfg.headless = true;
        else if (a == "--frames") g_cfg.max_frames = std::stoi(next());
        else if (a == "--dump-every") g_dump_every = std::stoi(next());
        else if (a == "--press") headless_set_script(next());
        else if (a == "--log") g_log_mask = (uint32_t)std::stoul(next(), nullptr, 16);
        else if (a == "--no-widescreen") g_cfg.widescreen = false;
        else if (a == "--launcher" || a == "--no-launcher") {}
        else if (a == "--data") next();  // used above
        else if (a == "--no-full-track") g_cfg.full_track = false;
        else if (a == "--unlock-tracks") g_cfg.unlock_all_tracks = true;
        else if (a == "--no-pgxp") g_cfg.pgxp = false;
        else if (a == "--no-filter") g_cfg.texture_filter = false;
        else if (a == "--play-fmv") g_cfg.skip_fmv = false;
        else if (a == "--skip-fmv") g_cfg.skip_fmv = true;
        else if (a == "--unthrottled") g_cfg.unthrottled = true;
        else if (a == "--record-wav") g_record_wav = next();
        else if (a == "--test-func") {
            // --test-func ADDR ram.bin regs.txt : run one recompiled function on a snapshot
            uint32_t addr = (uint32_t)std::stoul(next(), nullptr, 16);
            FILE* f = fopen(next().c_str(), "rb");
            if (!f || fread(g_ram, 1, sizeof g_ram, f) != sizeof g_ram) { usage(); return 2; }
            fclose(f);
            std::vector<uint8_t> before(g_ram, g_ram + sizeof g_ram);
            FILE* rf = fopen(next().c_str(), "r");
            for (int k = 0; rf && k < 32; k++) { unsigned v = 0; if (fscanf(rf, "%x", &v) == 1) g_cpu.r[k] = v; }
            if (rf) fclose(rf);
            g_cpu.next_event = ~0ull;
            RecompFunc fn = dispatch_lookup(addr, nullptr);
            if (!fn) { rt_log(0, "no function at %08x", addr); return 1; }
            fn(&g_cpu);
            size_t changed = 0;
            for (size_t k = 0; k < sizeof g_ram; k++) changed += g_ram[k] != before[k];
            rt_log(0, "returned: v0=%08x a1=%08x changed bytes=%zu", g_cpu.r[2], g_cpu.r[5], changed);
            FILE* o = fopen("ram_after.bin", "wb"); fwrite(g_ram, 1, sizeof g_ram, o); fclose(o);
            return 0;
        }
        else if (a == "--mc-selftest" || a == "--mc-selftest-keep") {
            int mc_selftest(bool keep);
            void mc_init(const std::string& p);
            mc_init(g_cfg.save_dir + "/card1.mcd");
            int f = mc_selftest(a == "--mc-selftest-keep");
            rt_log(0, "memory card self-test: %s", f ? "FAILED" : "passed");
            return f ? 1 : 0;
        }
#ifndef DD2_HEADLESS_ONLY
        else if (a == "--shots") {
            // --shots 1000,1200,... : windowed screenshots (shot_NNNNN.bmp) at those frames
            extern std::vector<int> g_shot_frames;
            std::string l = next();
            for (size_t p = 0; p < l.size();) {
                size_t e = l.find(',', p);
                g_shot_frames.push_back(std::stoi(l.substr(p, e - p)));
                if (e == std::string::npos) break;
                p = e + 1;
            }
        }
        else if (a == "--screenshot-at") { g_screenshot_frame = std::stoi(next()); g_screenshot_path = next(); }
#endif
        else { usage(); return 2; }
    }
    if (g_cfg.disc_path.empty()) g_cfg.disc_path = find_disc();
    if (g_cfg.disc_path.empty()) {
        usage();
        host_error_box("No disc image found.\n\nSet disc= under [game] in dd2recomp.ini to the path of your "
                       "Destruction Derby 2 (USA) .cue or .chd file, or put the disc folder next to dd2recomp.exe.");
        return 2;
    }
    rt_log(0, "disc: %s", g_cfg.disc_path.c_str());
    {
        std::string serial;
        DiscCheck id = disc_check_game(g_cfg.disc_path, &serial);
        const char* why = nullptr;
        std::string other;
        switch (id) {
        case DISC_GAME_OK: break;
        case DISC_GAME_UNREADABLE: why = "The disc image could not be read: a track file it lists is missing or unreadable."; break;
        case DISC_GAME_NOT_PS1: why = "This is not a PlayStation game disc."; break;
        case DISC_GAME_OTHER:
            other = "This disc is " + (serial.empty() ? std::string("another game or release") : serial) + ".";
            why = other.c_str();
            break;
        case DISC_GAME_OTHER_VERSION: why = "This SCUS-94350 image is modified or a different revision."; break;
        }
        if (why) {
            rt_log(0, "wrong disc (%d, %s): %s", (int)id, serial.c_str(), g_cfg.disc_path.c_str());
            host_error_box((std::string(why) + "\n\nThis build only runs Destruction Derby 2 (USA, Canada), serial "
                                               "SCUS-94350. Choose the .cue or .chd of that disc image.\n\n" +
                            g_cfg.disc_path).c_str());
            return id == DISC_GAME_UNREADABLE ? 2 : 3;
        }
    }
    if (!g_disc.open(g_cfg.disc_path)) rt_fatal("cannot open disc image %s", g_cfg.disc_path.c_str());

    std::vector<uint8_t> exe;
    if (!iso_read_file("SCUS_943.50", exe) || exe.size() < 0x800 || memcmp(exe.data(), "PS-X EXE", 8) != 0)
        rt_fatal("SCUS_943.50 not found: this build targets Destruction Derby 2 (NTSC-U)");
    uint32_t pc, gp, taddr, tsize, sp_base, sp_off;
    memcpy(&pc, &exe[0x10], 4); memcpy(&gp, &exe[0x14], 4);
    memcpy(&taddr, &exe[0x18], 4); memcpy(&tsize, &exe[0x1C], 4);
    memcpy(&sp_base, &exe[0x30], 4); memcpy(&sp_off, &exe[0x34], 4);

    // Confirm the disc's executable is the one this build was recompiled from.
    const ModuleDesc& m0 = g_modules[0];
    if (taddr != m0.base || taddr + tsize != m0.end)
        rt_fatal("executable layout differs from the recompiled build (wrong region/revision?)");
    memcpy(g_ram + (taddr & 0x1FFFFF), exe.data() + 0x800, std::min<size_t>(tsize, exe.size() - 0x800));

    host_init(0);
    gpu_init();
    spu_init();
    cdrom_init();
    mdec_init();
    timers_init();
    bios_init();
    pgxp_set_ws_scale(g_cfg.widescreen ? 0.75 : 1.0);

    CPU* c = &g_cpu;
    c->sr = 0x401;
    c->r[29] = sp_base ? sp_base + sp_off : 0x801FFFF0;
    c->r[30] = c->r[29];
    c->r[28] = gp;
    c->r[31] = 0;
    sched_at(EV_VBLANK, CYCLES_PER_FRAME);
    rt_log(0, "booting %08x", pc);
    rt_call(c, pc);
    rt_log(0, "main returned");
    return 0;
}
