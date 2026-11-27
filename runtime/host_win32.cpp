// Windowed host: Win32 window, D3D11 presentation, frame pacing, input.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include "gameplay.h"
#include "pad_hid.h"
#include "render.h"
#include "rt.h"
#include "ui.h"

void headless_frame();
void headless_pad_read(int port, uint8_t* out, int maxlen, int* len);
bool headless_has_script();
std::vector<int> g_shot_frames;
void d3d11_resize(int w, int h);
void input_poll();
void input_set_focus(bool f);
void input_pad_report(int port, uint8_t* out, int maxlen, int* len);
void input_menu_state(MenuInput& m);
void input_keyboard_toggle();
void input_suppress_until_release();
void input_set_rumble(float strong, float weak, const TriggerFx& l2, const TriggerFx& r2, uint32_t rgb);
void input_shutdown();
int config_int(const char* key, int def);
extern bool g_capture_next;
extern std::string g_capture_path;
int g_screenshot_frame = 0;
std::string g_screenshot_path;

namespace {
HWND hwnd;
bool quit;
bool fullscreen;
RECT windowed_rect;
LARGE_INTEGER qpf, next_frame;
uint64_t frames;
bool fast_forward;
int shot_no;

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE: quit = true; return 0;
    case WM_SIZE: if (wp != SIZE_MINIMIZED) d3d11_resize(LOWORD(lp), HIWORD(lp)); return 0;
    case WM_ACTIVATE: input_set_focus(LOWORD(wp) != WA_INACTIVE); return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) { PostMessage(h, WM_KEYDOWN, VK_F11, 0); return 0; }
        break;
    case WM_KEYDOWN:
        if (wp == VK_F11) {
            fullscreen = !fullscreen;
            if (fullscreen) {
                GetWindowRect(h, &windowed_rect);
                MONITORINFO mi{sizeof mi};
                GetMonitorInfo(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
                SetWindowLongPtr(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
            } else {
                SetWindowLongPtr(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
                SetWindowPos(h, nullptr, windowed_rect.left, windowed_rect.top, windowed_rect.right - windowed_rect.left,
                             windowed_rect.bottom - windowed_rect.top, SWP_FRAMECHANGED | SWP_NOZORDER);
            }
            return 0;
        }
        if (wp == VK_F12) {
            CreateDirectoryA("screenshots", nullptr);
            char name[64];
            snprintf(name, sizeof name, "screenshots/dd2_%03d.bmp", shot_no++);
            g_capture_path = name;
            g_capture_next = true;
            return 0;
        }
        if (wp == VK_TAB) { fast_forward = true; return 0; }
        if ((wp == VK_ESCAPE || wp == VK_F1) && !(lp & (1 << 30))) { input_keyboard_toggle(); return 0; }
        break;
    case WM_KEYUP:
        if (wp == VK_TAB) { fast_forward = false; return 0; }
        break;
    }
    return DefWindowProc(h, msg, wp, lp);
}
}  // namespace

void host_error_box(const char* msg) {
    if (!g_cfg.headless) MessageBoxA(nullptr, msg, "Destruction Derby 2 recomp", MB_OK | MB_ICONERROR);
}

void host_init(int) {
    if (g_cfg.headless) return;
    atexit(input_shutdown);
    timeBeginPeriod(1);
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&next_frame);
    HINSTANCE inst = GetModuleHandle(nullptr);
    WNDCLASSA wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "DD2Recomp";
    RegisterClassA(&wc);

    // Window size: configured, else the largest 16:9 (or 4:3) client that fits.
    RECT work;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &work, 0);
    int ww = config_int("video.window_width", 0), wh = config_int("video.window_height", 0);
    if (ww <= 0 || wh <= 0) {
        float aspect = g_cfg.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
        int maxw = (work.right - work.left) * 9 / 10, maxh = (work.bottom - work.top) * 9 / 10;
        ww = std::min(maxw, (int)(maxh * aspect));
        wh = (int)(ww / aspect);
    }
    RECT r{0, 0, ww, wh};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowA("DD2Recomp", "Destruction Derby 2 (recomp)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                         CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    RECT cr;
    GetClientRect(hwnd, &cr);
    g_renderer = make_d3d11_renderer(hwnd, cr.right - cr.left, cr.bottom - cr.top);
    if (config_int("video.fullscreen", 0)) PostMessage(hwnd, WM_KEYDOWN, VK_F11, 0);
}

bool host_quit_requested() { return quit; }

void host_request_quit() { quit = true; }

void gameplay_notify(const std::string& text) { ui_toast(text); }

namespace {
// Rumble, DualSense trigger effects and light bar from the player's car.
void controller_feedback() {
    Feedback f;
    feedback_tick(f);
    TriggerFx l2, r2;
    uint32_t rgb = 0x0060FF;   // orange (0xBBGGRR) outside races
    if (f.in_race && !f.paused) {
        // throttle: light resistance growing with speed; brake: firm from the first third
        r2 = {TriggerFx::FEEDBACK, 2, 1 + (int)std::lround(f.speed * 3), 0};
        l2 = {TriggerFx::FEEDBACK, 3, 5, 0};
        if (f.kick > 0.15f) {
            int amp = 3 + (int)std::lround(f.kick * 5);
            r2 = {TriggerFx::VIBRATION, 1, amp, 28};
            l2 = {TriggerFx::VIBRATION, 1, amp, 22};
        }
        // light bar: green when healthy, through yellow to red when wrecked
        float d = f.damage;
        int rr = (int)std::lround(255 * std::min(1.0f, d * 2)), gg = (int)std::lround(255 * std::min(1.0f, (1 - d) * 2));
        rgb = (uint32_t)rr | ((uint32_t)gg << 8);
    }
    static const bool log_fb = getenv("DD2_FBLOG") != nullptr;
    if (log_fb && f.in_race && (f.strong > 0.05f || f.kick > 0))
        rt_log(0, "feedback: strong %.2f weak %.2f kick %.2f speed %.2f damage %.2f", f.strong, f.weak, f.kick, f.speed, f.damage);
    input_set_rumble(f.strong, f.weak, l2, r2, rgb);
}

void run_menu() {
    TriggerFx off;
    input_set_rumble(0, 0, off, off, 0x0060FF);
    while (ingame_menu_open() && !quit) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
        input_poll();
        MenuInput mi{};
        input_menu_state(mi);
        ingame_menu_update(mi);
        ingame_menu_build();
        ui_redraw();
        Sleep(15);
    }
    input_suppress_until_release();
    ingame_menu_build();
    QueryPerformanceCounter(&next_frame);
}
}  // namespace


void host_frame(bool) {
    if (g_cfg.headless) { headless_frame(); return; }
    frames++;
    headless_frame();   // frame counter for scripted input (--press)
    MSG msg;
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    input_poll();
    {
        MenuInput mi{};
        input_menu_state(mi);
        if (ingame_menu_update(mi)) {
            ingame_menu_build();
            run_menu();
        }
    }
    // Debug: DD2_MENU_TEST=F[,ROW[,CONFIRM]] screenshots the settings menu at frame F (menu_test.bmp).
    if (const char* mt = getenv("DD2_MENU_TEST")) {
        int f = 0, row = 0, conf = 0;
        sscanf(mt, "%d,%d,%d", &f, &row, &conf);
        if (frames == (uint64_t)f) {
            MenuInput t{};
            t.toggle = true;
            ingame_menu_update(t);
            for (int i = 0; i < row; i++) { MenuInput d{}; d.down = true; ingame_menu_update(d); }
            if (conf) { MenuInput d{}; d.accept = true; ingame_menu_update(d); }
            ingame_menu_build();
            g_capture_path = "menu_test.bmp";
            g_capture_next = true;
            ui_redraw();
            while (ingame_menu_open()) { MenuInput d{}; d.back = true; ingame_menu_update(d); }
            ui_toast("Pit stop: car fully repaired");
        }
    }
    controller_feedback();
    ui_toast_tick();
    ingame_menu_build();
    if (g_screenshot_frame && frames + 1 == (uint64_t)g_screenshot_frame) {
        g_capture_path = g_screenshot_path;
        g_capture_next = true;
    }
    for (int f : g_shot_frames)
        if (frames + 1 == (uint64_t)f) {
            char name[64];
            snprintf(name, sizeof name, "shot_%05d.bmp", f);
            g_capture_path = name;
            g_capture_next = true;
        }
    // Pace to the PS1's NTSC field rate (~59.83 Hz) unless fast-forwarding.
    if (!fast_forward && !g_cfg.unthrottled) {
        double period = (double)CYCLES_PER_FRAME / (double)CPU_HZ;
        next_frame.QuadPart += (LONGLONG)(period * (double)qpf.QuadPart);
        LARGE_INTEGER now_t;
        QueryPerformanceCounter(&now_t);
        LONGLONG ahead = next_frame.QuadPart - now_t.QuadPart;
        if (ahead < -(LONGLONG)(qpf.QuadPart / 10)) next_frame = now_t;   // fell far behind: resync
        while (ahead > 0) {
            LONGLONG ms = ahead * 1000 / qpf.QuadPart;
            if (ms > 2) Sleep((DWORD)(ms - 1));
            QueryPerformanceCounter(&now_t);
            ahead = next_frame.QuadPart - now_t.QuadPart;
        }
    }
    static LARGE_INTEGER last_title;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    static uint64_t last_frames;
    if (t.QuadPart - last_title.QuadPart > qpf.QuadPart) {
        double fps = (double)(frames - last_frames) * (double)qpf.QuadPart / (double)(t.QuadPart - last_title.QuadPart);
        char title[128];
        snprintf(title, sizeof title, "Destruction Derby 2 (recomp) - %.1f fps%s", fps, fast_forward ? " [>>]" : "");
        SetWindowTextA(hwnd, title);
        last_title = t;
        last_frames = frames;
    }
}

void host_pad_read(int port, uint8_t* out, int maxlen, int* len) {
    if (g_cfg.headless) { headless_pad_read(port, out, maxlen, len); return; }
    if (headless_has_script()) { headless_pad_read(port, out, maxlen, len); return; }
    input_pad_report(port, out, maxlen, len);
}
