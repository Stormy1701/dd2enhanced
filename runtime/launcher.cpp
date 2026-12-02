// Startup launcher: pick the disc image and the main settings (written back to
// dd2recomp.ini), check for updates, then boot. A custom-drawn Direct2D window:
// header with the game's status and version, a tab strip (Game / Video /
// System), card sections, a status line and the Play button. Mouse, keyboard
// (arrows, Tab, Enter, Esc, Ctrl+Tab) and controller (D-pad / stick, A, B,
// LB / RB, Start) all work; a .cue or .chd file dropped on the window is taken
// as the disc image.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <wincodec.h>
#include <xinput.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "rt.h"
#include "updater.h"

std::string config_str(const char* key, const char* def);
int config_int(const char* key, int def);
bool config_set(const std::string& path, const std::string& section, const std::string& key, const std::string& value);
std::string find_disc();

namespace {

// ------------------------------------------------------------------ theme
namespace C {
const UINT32 BG = 0x0f131a, HEAD_A = 0x1e2635, HEAD_B = 0x141a24, HEAD_R = 0x0d1118, CARD = 0x161c26,
             CARD_EDGE = 0x2a3446, RULE = 0x232b39, TEXT = 0xd5dbe5, DIM = 0x8892a5, LIT = 0xffffff, OFF = 0x566074,
             EDGE = 0x7cb6ec, AMBER = 0xf0aa1e, CRIMSON = 0xc41a1e, CRIMSON_HI = 0xdc2b2b, CRIMSON_LO = 0x9a1216,
             GOOD = 0x6cc04f, GOOD_WASH = 0x1a271c, GOOD_EDGE = 0x4b8f33, BAD = 0xe8645a, BAD_WASH = 0x2c1a1d,
             BAD_EDGE = 0x8f3b33, WARN = 0xe8b04a, WARN_WASH = 0x2b2516, WARN_EDGE = 0x8a6a28, CTRL = 0x1f2735,
             CTRL_HOVER = 0x28334a, CTRL_EDGE = 0x36425a, CTRL_PRESS = 0x18202c, PANEL = 0x151a23;
}

constexpr float W = 800, H = 840;
constexpr float HEADER_H = 108, TABS_Y = 116, TABS_H = 38, PAGE_Y = 168;
constexpr float CARD_X = 24, CARD_R = W - 24, LABEL_X = 48, CTRL_X = 404, CTRL_R = W - 48, ROW_H = 41;
constexpr float BAR_Y = H - 120, PILL_T = H - 102, PILL_B = H - 68, PLAY_T = H - 58, PLAY_B = H - 12;

enum Id {
    ID_NONE, ID_TAB0, ID_TAB1, ID_TAB2, ID_BROWSE, ID_FIND, ID_CONTROLLER, ID_SKIP_INTRO, ID_SHOW, ID_EDIT_CONTROLS, ID_CATCH_UP, ID_AI_PITS,
    ID_RES, ID_DISPLAY, ID_WIDESCREEN, ID_HUD, ID_DRAW, ID_PGXP, ID_FILTER, ID_HUD_STYLE, ID_MENU_HD, ID_MENU_ART,
    ID_CHECK, ID_INSTALL, ID_AUTOCHECK, ID_OPEN_FOLDER, ID_OPEN_INI, ID_ABOUT, ID_PROJECT, ID_PLAY,
};
enum Page { PG_GAME, PG_VIDEO, PG_SYSTEM, PG_COUNT, PG_ALL = -1 };
enum Kind { K_TAB, K_BUTTON, K_PRIMARY, K_PLAY, K_TOGGLE, K_CHOICE, K_LINK };

struct Widget {
    Kind kind;
    int id;
    int page;
    D2D1_RECT_F r;
    std::wstring text;
    std::vector<std::wstring> opts;
    int val = 0;
    bool enabled = true;
};
struct Card { int page; D2D1_RECT_F r; std::wstring title; };
struct Row { int page; float y; std::wstring label, hint; int id; };

struct Res { const wchar_t* name; int w, h; };
const Res kRes[] = {
    {L"Native (320 x 240)", 320, 240},   {L"2x (640 x 480)", 640, 480},       {L"720p (1280 x 720)", 1280, 720},
    {L"1080p (1920 x 1080)", 1920, 1080}, {L"1440p (2560 x 1440)", 2560, 1440}, {L"4K (3840 x 2160)", 3840, 2160},
};

// ------------------------------------------------------------------ state
std::string g_ini;
HWND wnd;
bool play, quit_for_update;
float scale = 1;
int page = PG_GAME;
std::vector<Widget> ws;
std::vector<Card> cards;
std::vector<Row> rows;
int hover = -1, pressed = -1, focus = -1;
bool kb_nav;   // focus ring shown only after keyboard / controller use
struct { int w = -1, hl = 0; D2D1_RECT_F r{}; } dd;  // open choice list

std::string disc;
enum DiscState { DISC_OK, DISC_NONE, DISC_BAD } disc_state;
std::wstring disc_msg, disc_detail;
bool hd_present;
D2D1_RECT_F disc_box, upd_box, search_note;

enum UpdState { U_IDLE, U_CHECKING, U_CHECKED, U_DOWNLOADING, U_DL_FAILED } ustate;
UpdateInfo uinfo;
std::wstring uerror;
std::atomic<uint64_t> dl_done, dl_total;
std::atomic<bool> dl_cancel;
std::wstring dl_path;
std::wstring flash;     // one-off status message
UINT32 flash_tone;

enum { WM_APP_CHECKED = WM_APP + 1, WM_APP_PROGRESS, WM_APP_DOWNLOADED };

// ------------------------------------------------------------------ Direct2D
ID2D1Factory* d2f;
IDWriteFactory* dwf;
IWICImagingFactory* wic;
ID2D1HwndRenderTarget* rt;
ID2D1SolidColorBrush* br;
ID2D1Bitmap* icon_bmp;
IDWriteTextFormat *f_title, *f_sub, *f_state, *f_ver, *f_tab, *f_card, *f_body, *f_bodyb, *f_hint, *f_btn, *f_play,
    *f_link;

template <class T> void release(T*& p) { if (p) p->Release(), p = nullptr; }

std::wstring widen(const std::string& s, UINT cp = CP_ACP) {
    std::wstring w(MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}
std::wstring utf8w(const std::string& s) { return widen(s, CP_UTF8); }

D2D1_COLOR_F col(UINT32 c, float a = 1) { return D2D1::ColorF(c, a); }
ID2D1SolidColorBrush* B(UINT32 c, float a = 1) { br->SetColor(col(c, a)); return br; }
D2D1_RECT_F Rf(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
bool inside(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

IDWriteTextFormat* make_font(const wchar_t* fam, float size, DWRITE_FONT_WEIGHT w, bool italic) {
    IDWriteTextFormat* f = nullptr;
    dwf->CreateTextFormat(fam, nullptr, w, italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                          DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    IDWriteInlineObject* ell = nullptr;
    dwf->CreateEllipsisTrimmingSign(f, &ell);
    DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    f->SetTrimming(&tr, ell);
    if (ell) ell->Release();
    return f;
}

enum Align { LEFT, CENTER, RIGHT };
void text(const std::wstring& s, IDWriteTextFormat* f, D2D1_RECT_F r, UINT32 c, Align a = LEFT, bool wrap = false,
          float alpha = 1) {
    f->SetTextAlignment(a == LEFT ? DWRITE_TEXT_ALIGNMENT_LEADING
                        : a == CENTER ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
    f->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    rt->DrawText(s.c_str(), (UINT32)s.size(), f, r, B(c, alpha), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}
float text_width(const std::wstring& s, IDWriteTextFormat* f) {
    IDWriteTextLayout* l = nullptr;
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (FAILED(dwf->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 4000, 100, &l))) return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    l->Release();
    return m.widthIncludingTrailingWhitespace;
}

void round_rect(D2D1_RECT_F r, float rad, UINT32 fill, UINT32 edge = 0, float ew = 1, float fa = 1) {
    D2D1_ROUNDED_RECT rr{r, rad, rad};
    rt->FillRoundedRectangle(rr, B(fill, fa));
    if (edge) {
        D2D1_ROUNDED_RECT e{Rf(r.left + ew / 2, r.top + ew / 2, r.right - ew / 2, r.bottom - ew / 2), rad, rad};
        rt->DrawRoundedRectangle(e, B(edge), ew);
    }
}
ID2D1PathGeometry* poly(const D2D1_POINT_2F* p, int n) {
    ID2D1PathGeometry* g = nullptr;
    ID2D1GeometrySink* s = nullptr;
    d2f->CreatePathGeometry(&g);
    g->Open(&s);
    s->BeginFigure(p[0], D2D1_FIGURE_BEGIN_FILLED);
    s->AddLines(p + 1, n - 1);
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    s->Release();
    return g;
}
void fill_poly(std::initializer_list<D2D1_POINT_2F> pts, ID2D1Brush* b) {
    ID2D1PathGeometry* g = poly(pts.begin(), (int)pts.size());
    rt->FillGeometry(g, b);
    g->Release();
}
ID2D1LinearGradientBrush* gradient(D2D1_POINT_2F a, D2D1_POINT_2F b, UINT32 c0, UINT32 c1, float a0 = 1, float a1 = 1) {
    D2D1_GRADIENT_STOP st[2] = {{0, col(c0, a0)}, {1, col(c1, a1)}};
    ID2D1GradientStopCollection* sc = nullptr;
    rt->CreateGradientStopCollection(st, 2, &sc);
    ID2D1LinearGradientBrush* g = nullptr;
    rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a, b), sc, &g);
    sc->Release();
    return g;
}
void check_mark(float x, float y, float s, UINT32 c, float w = 2.4f) {
    rt->DrawLine({x, y + s * 0.55f}, {x + s * 0.38f, y + s * 0.9f}, B(c), w);
    rt->DrawLine({x + s * 0.38f, y + s * 0.9f}, {x + s, y + s * 0.12f}, B(c), w);
}
void cross_mark(float x, float y, float s, UINT32 c) {
    rt->DrawLine({x, y}, {x + s, y + s}, B(c), 2.4f);
    rt->DrawLine({x + s, y}, {x, y + s}, B(c), 2.4f);
}
void chevron(float x, float y, float s, UINT32 c, bool up = false) {
    float d = up ? -1 : 1, cy = y + (up ? s * 0.25f : -s * 0.25f);
    rt->DrawLine({x - s, cy}, {x, cy + d * s * 0.5f}, B(c), 1.8f);
    rt->DrawLine({x, cy + d * s * 0.5f}, {x + s, cy}, B(c), 1.8f);
}

void make_icon_bitmap() {
    if (icon_bmp || !wic) return;
    HICON hi = (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 256, 256, 0);
    if (!hi) return;
    IWICBitmap* wb = nullptr;
    IWICFormatConverter* cv = nullptr;
    if (SUCCEEDED(wic->CreateBitmapFromHICON(hi, &wb)) && SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(wb, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                 WICBitmapPaletteTypeCustom)))
        rt->CreateBitmapFromWicBitmap(cv, nullptr, &icon_bmp);
    release(cv);
    release(wb);
    DestroyIcon(hi);
}

bool make_target() {
    if (rt) return true;
    RECT rc;
    GetClientRect(wnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties();
    p.dpiX = p.dpiY = 96.0f * scale;
    if (FAILED(d2f->CreateHwndRenderTarget(p, D2D1::HwndRenderTargetProperties(wnd, D2D1::SizeU(rc.right, rc.bottom)),
                                           &rt)))
        return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->CreateSolidColorBrush(col(C::TEXT), &br);
    make_icon_bitmap();
    return true;
}
void drop_target() {
    release(icon_bmp);
    release(br);
    release(rt);
}

// ------------------------------------------------------------------ model
Widget* find(int id) {
    for (Widget& w : ws)
        if (w.id == id) return &w;
    return nullptr;
}
int val(int id) { Widget* w = find(id); return w ? w->val : 0; }
bool visible(const Widget& w) { return w.page == PG_ALL || w.page == page; }
bool usable(const Widget& w) { return visible(w) && w.enabled; }
void redraw() { InvalidateRect(wnd, nullptr, FALSE); }

std::string exe_dir() {
    char b[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, b, MAX_PATH);
    std::string s(b, n);
    return s.substr(0, s.find_last_of("\\/") + 1);
}
bool exists(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
bool is_dir(const std::string& p) {
    DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// The image must exist and, for a .cue, every file it lists must be beside it.
static bool is_chd_path(const std::string& p) {
    return p.size() > 4 && _stricmp(p.c_str() + p.size() - 4, ".chd") == 0;
}

void check_disc() {
    disc_detail = widen(disc);
    if (disc.empty()) {
        disc_state = DISC_NONE;
        disc_msg = L"Choose your disc image to begin.";
        disc_detail = L"The .cue or .chd of Destruction Derby 2 (USA, Canada), SCUS-94350, or drop it here.";
        return;
    }
    FILE* f = fopen(disc.c_str(), "rb");
    if (!f) {
        disc_state = DISC_BAD;
        disc_msg = L"The disc image is not where it was.";
        return;
    }
    std::string dir = disc.substr(0, disc.find_last_of("\\/") + 1), missing;
    int files = 0;
    char line[1024];
    if (is_chd_path(disc)) files = 1;   // one self-contained file: nothing to look for beside it
    else while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t' || *p == '\xEF' || *p == '\xBB' || *p == '\xBF') p++;
        if (_strnicmp(p, "FILE", 4) || (p[4] != ' ' && p[4] != '\t')) continue;
        p += 5;
        while (*p == ' ' || *p == '\t') p++;
        std::string name;
        if (*p == '"') {
            char* e = strchr(p + 1, '"');
            if (!e) continue;
            name.assign(p + 1, e);
        } else {
            char* e = p;
            while (*e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n') e++;
            name.assign(p, e);
        }
        files++;
        std::string full = (name.size() > 1 && name[1] == ':') ? name : dir + name;
        if (missing.empty() && !exists(full)) missing = name;
    }
    fclose(f);
    if (!files) {
        disc_state = DISC_BAD;
        disc_msg = L"This file is not a disc image's .cue sheet or a .chd.";
    } else if (!missing.empty()) {
        disc_state = DISC_BAD;
        disc_msg = L"Part of the disc image is missing: " + widen(missing);
    } else {
        std::string serial;
        DiscCheck id = disc_check_game(disc, &serial);
        disc_state = id == DISC_GAME_OK ? DISC_OK : DISC_BAD;
        switch (id) {
        case DISC_GAME_OK: disc_msg = L"Your disc image is ready. No disc is needed in the drive."; break;
        case DISC_GAME_UNREADABLE: disc_msg = L"The disc image could not be read."; break;
        case DISC_GAME_NOT_PS1: disc_msg = L"This is not a PlayStation game disc."; break;
        case DISC_GAME_OTHER:
            disc_msg = serial.empty() ? L"This is another game or release: it needs SCUS-94350."
                                      : L"This is " + widen(serial) + L", not SCUS-94350 (USA, Canada).";
            break;
        case DISC_GAME_OTHER_VERSION:
            disc_msg = L"This SCUS-94350 image is modified or a different revision.";
            break;
        }
    }
}

void set_disc(const std::string& p) {
    disc = p;
    check_disc();
    if (Widget* w = find(ID_PLAY)) w->enabled = disc_state == DISC_OK;
    redraw();
}

void browse() {
    // Open in the current disc's folder with its file name filled in. The dialog
    // refuses a starting name with forward slashes (the ini stores F:/...), so
    // use backslashes, and fall back to an empty name if it still objects.
    std::string cur = disc;
    std::replace(cur.begin(), cur.end(), '/', '\\');
    size_t slash = cur.find_last_of('\\');
    std::string dir = slash == std::string::npos ? std::string() : cur.substr(0, slash);
    std::string name = slash == std::string::npos ? cur : cur.substr(slash + 1);
    if (!dir.empty() && !is_dir(dir)) dir.clear(), name.clear();
    char path[MAX_PATH] = {};
    snprintf(path, sizeof path, "%s", name.c_str());
    OPENFILENAMEA o{};
    o.lStructSize = sizeof o;
    o.hwndOwner = wnd;
    o.lpstrFilter = "Disc image (*.cue, *.chd)\0*.cue;*.chd\0All files\0*.*\0";
    o.lpstrFile = path;
    o.nMaxFile = MAX_PATH;
    o.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    o.lpstrTitle = "Choose your Destruction Derby 2 (USA, Canada) SCUS-94350 disc image";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    BOOL ok = GetOpenFileNameA(&o);
    if (!ok && CommDlgExtendedError() == 0x3002 /* FNERR_INVALIDFILENAME */) {
        path[0] = 0;
        ok = GetOpenFileNameA(&o);
    }
    if (ok) set_disc(path);
}

bool save() {
    auto set = [](const char* sec, const char* key, const std::string& v) { config_set(g_ini, sec, key, v); };
    auto b = [](int v) { return std::string(v ? "1" : "0"); };
    set("game", "disc", disc);
    set("game", "skip_intro", b(val(ID_SKIP_INTRO)));
    const Res& r = kRes[std::clamp(val(ID_RES), 0, 5)];
    set("video", "render_width", std::to_string(r.w));
    set("video", "render_height", std::to_string(r.h));
    set("video", "fullscreen", b(val(ID_DISPLAY) == 1));
    set("video", "widescreen", b(val(ID_WIDESCREEN)));
    set("video", "hud", std::to_string(val(ID_HUD)));
    set("video", "hud_style", std::to_string(val(ID_HUD_STYLE)));
    set("video", "menu_style", b(val(ID_MENU_HD)));
    set("video", "menu_art", b(val(ID_MENU_ART)));
    set("video", "pgxp", b(val(ID_PGXP)));
    set("video", "texture_filter", b(val(ID_FILTER)));
    int d = val(ID_DRAW);
    set("video", "full_track", b(d == 3));
    if (d < 3) set("video", "draw_distance", d == 0 ? "1.0" : d == 1 ? "2.0" : "4.0");
    set("input", "controller", val(ID_CONTROLLER) == 1 ? "digital" : "negcon");
    set("launcher", "show", b(val(ID_SHOW)));
    // catch-up: on keeps the level chosen in the in-game menu (Mild if none)
    int cu = std::clamp(config_int("game.catch_up", 1), 0, 2);
    set("game", "catch_up", std::to_string(val(ID_CATCH_UP) ? (cu ? cu : 1) : 0));
    set("game", "ai_pits", b(val(ID_AI_PITS)));
    set("update", "check", b(val(ID_AUTOCHECK)));
    return true;
}

// ------------------------------------------------------------------ updates
void start_check() {
    if (managed_by_recomplauncher()) return;  // RecompLauncher installs the updates
    if (ustate == U_CHECKING || ustate == U_DOWNLOADING) return;
    ustate = U_CHECKING;
    uerror.clear();
    redraw();
    HWND h = wnd;
    std::string repo = update_repo();
    std::thread([h, repo] {
        auto* u = new UpdateInfo(update_check(repo));
        if (!PostMessage(h, WM_APP_CHECKED, 0, (LPARAM)u)) delete u;
    }).detach();
}

void start_download() {
    if (managed_by_recomplauncher()) return;
    if (ustate == U_DOWNLOADING || !uinfo.newer) return;
    if (!app_is_installed() || uinfo.asset_url.empty()) {
        // a copy that was not installed (a build folder, a portable copy):
        // the release page has the files
        if (!uinfo.page_url.empty()) ShellExecuteW(wnd, L"open", utf8w(uinfo.page_url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"DD2Recomp";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring name = utf8w(uinfo.asset_name);
    for (wchar_t& c : name)
        if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    dl_path = dir + L"\\" + name;
    dl_done = 0;
    dl_total = uinfo.asset_size;
    dl_cancel = false;
    ustate = U_DOWNLOADING;
    uerror.clear();
    redraw();
    HWND h = wnd;
    UpdateInfo u = uinfo;
    std::wstring dest = dl_path;
    std::thread([h, u, dest] {
        std::string err;
        DWORD last = 0;
        bool ok = update_download(u, dest, [&](uint64_t d, uint64_t t) {
            dl_done = d, dl_total = t;
            DWORD now = GetTickCount();
            if (now - last > 50) { last = now; PostMessage(h, WM_APP_PROGRESS, 0, 0); }
            return !dl_cancel.load();
        }, err);
        auto* e = new std::string(err);
        if (!PostMessage(h, WM_APP_DOWNLOADED, ok, (LPARAM)e)) delete e;
    }).detach();
}

std::wstring fmt_mb(uint64_t b) {
    wchar_t s[32];
    swprintf(s, 32, L"%.1f MB", b / 1048576.0);
    return s;
}

// First lines of the release notes, Markdown marks dropped.
std::wstring notes_excerpt(const std::string& md, int max_lines) {
    std::wstring out;
    int n = 0;
    size_t p = 0;
    while (p < md.size() && n < max_lines) {
        size_t e = md.find('\n', p);
        std::string l = md.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? md.size() : e + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        size_t s = l.find_first_not_of(" #>*-\t");
        if (s == std::string::npos) continue;
        bool bullet = l.find_first_of("*-") < s && l.find_first_of("*-") != std::string::npos && l[0] != '#';
        l = l.substr(s);
        std::string clean;
        for (char c : l)
            if (c != '*' && c != '`' && c != '_') clean += c;
        if (!out.empty()) out += L"\n";
        out += (bullet ? L"• " : L"") + utf8w(clean);
        n++;
    }
    return out;
}

// ------------------------------------------------------------------ layout
Widget& add(Kind k, int id, int pg, D2D1_RECT_F r, const std::wstring& t, int v = 0) {
    ws.push_back({k, id, pg, r, t, {}, v});
    return ws.back();
}
float card(int pg, float y, const wchar_t* title) {
    cards.push_back({pg, Rf(CARD_X, y, CARD_R, y), title});
    return y + 46;
}
float card_end(float y) {
    cards.back().r.bottom = y + 10;
    return y + 22;
}
float row_toggle(int pg, float y, int id, const wchar_t* label, const wchar_t* hint, bool on) {
    rows.push_back({pg, y, label, hint ? hint : L"", id});
    add(K_TOGGLE, id, pg, Rf(CARD_X + 10, y + 2, CARD_R - 10, y + ROW_H - 2), label, on);
    return y + ROW_H;
}
float row_choice(int pg, float y, int id, const wchar_t* label, const wchar_t* hint,
                 std::initializer_list<const wchar_t*> opts, int v) {
    rows.push_back({pg, y, label, hint ? hint : L"", id});
    Widget& w = add(K_CHOICE, id, pg, Rf(CTRL_X, y + 5, CTRL_R, y + ROW_H - 5), L"", v);
    for (auto o : opts) w.opts.push_back(o);
    w.val = std::clamp(v, 0, (int)w.opts.size() - 1);
    return y + ROW_H;
}
float row_button(int pg, float y, int id, const wchar_t* label, const wchar_t* hint, const wchar_t* btn) {
    rows.push_back({pg, y, label, hint ? hint : L"", id});
    add(K_BUTTON, id, pg, Rf(CTRL_X, y + 5, CTRL_X + 210, y + ROW_H - 5), btn);
    return y + ROW_H;
}

void build() {
    // current settings
    disc = config_str("game.disc", "");
    if (disc.size() >= 2 && disc.front() == '"' && disc.back() == '"') disc = disc.substr(1, disc.size() - 2);
    if (disc.empty()) disc = find_disc();
    check_disc();
    int rw = config_int("video.render_width", 2560), rh = config_int("video.render_height", 1440), res = 4;
    for (int i = 0; i < 6; i++)
        if (kRes[i].w == rw && kRes[i].h == rh) res = i;
    int draw = config_int("video.full_track", 1) ? 3 : 0;
    if (!draw) {
        float d = (float)atof(config_str("video.draw_distance", "2.0").c_str());
        draw = d >= 3.0f ? 2 : d > 1.01f ? 1 : 0;
    }
    hd_present = is_dir("hd") || is_dir(exe_dir() + "hd");

    // tabs
    const wchar_t* tabs[] = {L"GAME", L"VIDEO", L"SYSTEM"};
    float tx = CARD_X;
    for (int i = 0; i < 3; i++) {
        float tw = text_width(tabs[i], f_tab) + 36;
        add(K_TAB, ID_TAB0 + i, PG_ALL, Rf(tx, TABS_Y, tx + tw, TABS_Y + TABS_H), tabs[i]);
        tx += tw + 4;
    }

    // ---- Game
    float y = card(PG_GAME, PAGE_Y, L"YOUR GAME DISC");
    disc_box = Rf(LABEL_X, y, CTRL_R, y + 84);
    add(K_BUTTON, ID_BROWSE, PG_GAME, Rf(CTRL_R - 180, y + 8, CTRL_R - 14, y + 39), L"Choose image...");
    add(K_BUTTON, ID_FIND, PG_GAME, Rf(CTRL_R - 180, y + 45, CTRL_R - 14, y + 76), L"Search again");
    search_note = Rf(LABEL_X + 2, y + 90, CTRL_R, y + 124);
    y = card_end(y + 116) - 4;
    y = card(PG_GAME, y, L"GAME");
    y = row_choice(PG_GAME, y, ID_CONTROLLER, L"Controller", L"What the game is told is plugged in",
                   {L"NeGcon (analogue steering)", L"Digital pad"}, config_str("input.controller", "negcon") == "digital");
    y = row_toggle(PG_GAME, y, ID_SKIP_INTRO, L"Skip the intro movie", nullptr, config_int("game.skip_intro", 0) != 0);
    y = row_toggle(PG_GAME, y, ID_SHOW, L"Show this window at startup",
                   L"Off: the game starts at once (--launcher shows it)",
                   config_int("launcher.show", 1) != 0);
    y = row_button(PG_GAME, y, ID_EDIT_CONTROLS, L"Controls", L"Bindings are in dd2recomp.ini, [input]",
                   L"Edit controls...");
    y = card_end(y);
    y = card(PG_GAME, y, L"AI DRIVERS (EXPERIMENTAL)");
    y = row_toggle(PG_GAME, y, ID_CATCH_UP, L"AI catch-up (experimental)",
                   L"Wrecking Racing only: leaders ease off, back markers push",
                   config_int("game.catch_up", 1) != 0);
    y = row_toggle(PG_GAME, y, ID_AI_PITS, L"AI pit stops (experimental)",
                   L"Cars with a flashing damage arrow pit once a race",
                   config_int("game.ai_pits", 1) != 0);
    card_end(y);

    // ---- Video
    y = card(PG_VIDEO, PAGE_Y, L"DISPLAY");
    y = row_choice(PG_VIDEO, y, ID_RES, L"Internal resolution", nullptr,
                   {kRes[0].name, kRes[1].name, kRes[2].name, kRes[3].name, kRes[4].name, kRes[5].name}, res);
    y = row_choice(PG_VIDEO, y, ID_DISPLAY, L"Display mode", L"F11 switches while playing",
                   {L"Window", L"Borderless fullscreen"}, config_int("video.fullscreen", 0) ? 1 : 0);
    y = row_toggle(PG_VIDEO, y, ID_WIDESCREEN, L"Widescreen (16:9)", nullptr, config_int("video.widescreen", 1) != 0);
    y = row_choice(PG_VIDEO, y, ID_HUD, L"Widescreen HUD", nullptr,
                   {L"Stretched", L"4:3, centred", L"4:3, pulled to the screen edges"},
                   std::clamp(config_int("video.hud", 1), 0, 2));
    y = card_end(y);
    y = card(PG_VIDEO, y, L"PICTURE");
    y = row_choice(PG_VIDEO, y, ID_DRAW, L"Draw distance", nullptr,
                   {L"Original (PS1)", L"Extended (2x far clip)", L"Extended (4x far clip)", L"Whole track (no pop-in)"},
                   draw);
    y = row_toggle(PG_VIDEO, y, ID_PGXP, L"Geometry correction", L"Sub-pixel vertices, perspective-correct textures",
                   config_int("video.pgxp", 1) != 0);
    y = row_toggle(PG_VIDEO, y, ID_FILTER, L"Smooth textures", L"Bilinear filtering of the 3D scenery",
                   config_int("video.texture_filter", 1) != 0);
    y = row_choice(PG_VIDEO, y, ID_HUD_STYLE, L"Race HUD", nullptr,
                   {L"Original PS1 artwork", L"HD (redrawn at full resolution)"},
                   std::clamp(config_int("video.hud_style", 1), 0, 1));
    y = row_toggle(PG_VIDEO, y, ID_MENU_HD, L"HD menu text", L"Menus redrawn with a vector font",
                   config_int("video.menu_style", 1) != 0);
    y = row_toggle(PG_VIDEO, y, ID_MENU_ART, L"HD menu artwork",
                   hd_present ? L"Redrawn backgrounds, buttons and loading screens"
                              : L"No hd folder next to the program: no effect",
                   config_int("video.menu_art", 1) != 0);
    card_end(y);

    // ---- System
    y = card(PG_SYSTEM, PAGE_Y, L"UPDATES");
    upd_box = Rf(LABEL_X, y, CTRL_R, y + 124);
    add(K_BUTTON, ID_CHECK, PG_SYSTEM, Rf(CTRL_R - 196, y + 6, CTRL_R, y + 38), L"Check now");
    add(K_PRIMARY, ID_INSTALL, PG_SYSTEM, Rf(CTRL_R - 196, y + 46, CTRL_R, y + 78), L"Download and install");
    y += 128;
    y = row_toggle(PG_SYSTEM, y, ID_AUTOCHECK, L"Check for updates at startup",
                   L"Nothing is downloaded until you choose to",
                   config_int("update.check", 1) != 0);
    y = card_end(y);
    y = card(PG_SYSTEM, y, L"FILES");
    y = row_button(PG_SYSTEM, y, ID_OPEN_FOLDER, L"Program folder", L"Saves, screenshots and the hd artwork",
                   L"Open folder");
    y = row_button(PG_SYSTEM, y, ID_OPEN_INI, L"Settings file", L"Every option, also those not shown here",
                   L"Open dd2recomp.ini");
    card_end(y);

    // ---- footer
    add(K_LINK, ID_ABOUT, PG_ALL, Rf(CARD_X + 14, PLAY_T + 8, CARD_X + 14 + text_width(L"About", f_link) + 4, PLAY_B - 8),
        L"About");
    float px = CARD_X + 14 + text_width(L"About", f_link) + 28;
    add(K_LINK, ID_PROJECT, PG_ALL, Rf(px, PLAY_T + 8, px + text_width(L"Project page", f_link) + 4, PLAY_B - 8),
        L"Project page");
    add(K_PLAY, ID_PLAY, PG_ALL, Rf(W - 24 - 232, PLAY_T, W - 24, PLAY_B), L"Play");

    find(ID_PLAY)->enabled = disc_state == DISC_OK;
    find(ID_HUD)->enabled = val(ID_WIDESCREEN);
    focus = (int)(find(disc_state == DISC_OK ? ID_PLAY : ID_BROWSE) - ws.data());
}

void refresh_enabled() {
    find(ID_HUD)->enabled = val(ID_WIDESCREEN);
    Widget* inst = find(ID_INSTALL);
    inst->enabled = (ustate == U_CHECKED && uinfo.newer) || ustate == U_DL_FAILED || ustate == U_DOWNLOADING;
    inst->text = ustate == U_DOWNLOADING ? L"Cancel"
                 : (ustate == U_CHECKED || ustate == U_DL_FAILED) && uinfo.newer &&
                         (!app_is_installed() || uinfo.asset_url.empty())
                     ? L"Open release page"
                 : ustate == U_DL_FAILED ? L"Try again"
                                         : L"Download and install";
    find(ID_CHECK)->enabled = ustate != U_CHECKING && ustate != U_DOWNLOADING;
    if (managed_by_recomplauncher()) inst->enabled = find(ID_CHECK)->enabled = find(ID_AUTOCHECK)->enabled = false;
}

// ------------------------------------------------------------------ painting
void paint_header() {
    ID2D1LinearGradientBrush* g = gradient({0, 0}, {W, 0}, C::HEAD_A, C::HEAD_B);
    rt->FillRectangle(Rf(0, 0, W, HEADER_H - 8), g);
    g->Release();
    // the darker right panel behind the status, cut on a slant
    const float sx = W - 236;
    fill_poly({{sx, 0}, {W, 0}, {W, HEADER_H - 8}, {sx - 30, HEADER_H - 8}}, B(C::HEAD_R, 0.85f));
    rt->DrawLine({sx, 0}, {sx - 30, HEADER_H - 8}, B(C::AMBER), 2.0f);
    // hazard stripes along the bottom edge
    rt->FillRectangle(Rf(0, HEADER_H - 8, W, HEADER_H), B(0x15181e));
    rt->PushAxisAlignedClip(Rf(0, HEADER_H - 8, W, HEADER_H), D2D1_ANTIALIAS_MODE_ALIASED);
    for (float x = -16; x < W + 16; x += 18)
        fill_poly({{x, HEADER_H}, {x + 9, HEADER_H}, {x + 17, HEADER_H - 8}, {x + 8, HEADER_H - 8}}, B(C::AMBER, 0.8f));
    rt->PopAxisAlignedClip();

    if (icon_bmp) rt->DrawBitmap(icon_bmp, Rf(22, 14, 94, 86), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    text(L"Destruction Derby 2", f_title, Rf(108, 14, sx - 30, 58), C::LIT);
    text(L"Recompiled for Windows. The game's data comes from your own disc.", f_sub, Rf(110, 56, sx - 44, 80), C::DIM);

    std::wstring st = ustate == U_DOWNLOADING ? L"UPDATING" : disc_state == DISC_OK ? L"READY TO RACE" : L"DISC NEEDED";
    UINT32 sc = ustate == U_DOWNLOADING ? C::EDGE : disc_state == DISC_OK ? C::LIT : C::AMBER;
    text(st, f_state, Rf(sx - 20, 18, W - 24, 50), sc, RIGHT);
    text(L"version " + utf8w(app_version()), f_ver, Rf(sx - 20, 50, W - 24, 68), C::DIM, RIGHT);
    if (uinfo.ok && uinfo.newer)
        text(L"version " + utf8w(uinfo.version) + L" is available", f_ver, Rf(sx - 20, 68, W - 24, 86), C::AMBER, RIGHT);
}

void paint_tabs() {
    rt->FillRectangle(Rf(CARD_X, TABS_Y + TABS_H, CARD_R, TABS_Y + TABS_H + 1), B(C::RULE));
    for (int i = 0; i < (int)ws.size(); i++) {
        const Widget& w = ws[i];
        if (w.kind != K_TAB) continue;
        int pg = w.id - ID_TAB0;
        bool on = pg == page, hv = i == hover;
        if (hv && !on) round_rect(Rf(w.r.left, w.r.top + 2, w.r.right, w.r.bottom - 2), 5, C::CTRL, 0, 1, 0.6f);
        text(w.text, f_tab, w.r, on ? C::LIT : hv ? C::TEXT : C::DIM, CENTER);
        if (on) fill_poly({{w.r.left + 10, w.r.bottom - 3}, {w.r.right - 6, w.r.bottom - 3}, {w.r.right - 10, w.r.bottom + 1},
                           {w.r.left + 6, w.r.bottom + 1}}, B(C::AMBER));
        if (pg == PG_SYSTEM && uinfo.ok && uinfo.newer)
            rt->FillEllipse(D2D1::Ellipse({w.r.right - 12, w.r.top + 11}, 3.5f, 3.5f), B(C::AMBER));
    }
}

void paint_card(const Card& c) {
    round_rect(c.r, 8, C::CARD, C::CARD_EDGE);
    text(c.title, f_card, Rf(c.r.left + 24, c.r.top + 12, c.r.right - 24, c.r.top + 40), C::TEXT);
}

void paint_rows() {
    for (const Row& r : rows) {
        if (r.page != page) continue;
        const Widget* w = find(r.id);
        bool en = w && w->enabled;
        UINT32 lc = en ? C::TEXT : C::OFF;
        float right = (w && w->kind == K_TOGGLE) ? CTRL_X - 16 : CTRL_X - 16;
        if (r.hint.empty()) {
            text(r.label, f_body, Rf(LABEL_X, r.y, right, r.y + ROW_H), lc);
        } else {
            bool warn = r.id == ID_MENU_ART && !hd_present;
            text(r.label, f_body, Rf(LABEL_X, r.y + 3, right, r.y + 22), lc);
            text(r.hint, f_hint, Rf(LABEL_X, r.y + 21, right, r.y + 38), warn ? C::WARN : en ? C::DIM : C::OFF);
        }
    }
}

void paint_disc_box() {
    const D2D1_RECT_F& b = disc_box;
    UINT32 wash = disc_state == DISC_OK ? C::GOOD_WASH : disc_state == DISC_NONE ? C::PANEL : C::BAD_WASH;
    UINT32 edge = disc_state == DISC_OK ? C::GOOD_EDGE : disc_state == DISC_NONE ? C::CTRL_EDGE : C::BAD_EDGE;
    round_rect(b, 6, wash, edge);
    float tx = b.left + 48, tr = b.right - 196;
    if (disc_state == DISC_OK) check_mark(b.left + 18, b.top + 15, 16, C::GOOD);
    else if (disc_state == DISC_BAD) cross_mark(b.left + 20, b.top + 18, 12, C::BAD);
    else {
        // a disc
        rt->DrawEllipse(D2D1::Ellipse({b.left + 26, b.top + 24}, 9, 9), B(C::DIM), 1.8f);
        rt->FillEllipse(D2D1::Ellipse({b.left + 26, b.top + 24}, 2.5f, 2.5f), B(C::DIM));
    }
    std::wstring head = disc_state == DISC_OK ? L"Destruction Derby 2 (USA, Canada), SCUS-94350, found."
                        : disc_state == DISC_NONE ? L"No disc image chosen."
                                                  : L"This disc image cannot be used.";
    text(head, f_bodyb, Rf(tx, b.top + 10, tr, b.top + 31), C::LIT);
    text(disc_msg, f_body, Rf(tx, b.top + 31, tr, b.top + 51), disc_state == DISC_BAD ? C::BAD : C::TEXT);
    text(disc_detail, f_hint, Rf(tx, b.top + 53, tr, b.top + 73), C::DIM);
    // Where "Search again" looks (find_disc in main.cpp: the exe's folder and the folders inside it).
    text(L"Place your SCUS-94350 rom in its own folder and put that folder in the same folder as this launcher. "
         L"Alternatively click 'Choose image' and select your rom from any location on this PC.",
         f_hint, search_note, C::DIM, LEFT, true);
}

void paint_update_box() {
    const D2D1_RECT_F& b = upd_box;
    float tr = b.right - 212;
    std::wstring head, line;
    UINT32 lc = C::TEXT;
    bool ok_mark = false;
    if (managed_by_recomplauncher()) {
        text(L"Installed: version " + utf8w(app_version()), f_bodyb, Rf(b.left, b.top + 8, tr, b.top + 30), C::LIT);
        text(L"RecompLauncher keeps this up to date.", f_body, Rf(b.left, b.top + 32, tr, b.top + 74), C::TEXT, LEFT, true);
        return;
    }
    switch (ustate) {
    case U_IDLE:
        head = L"Installed: version " + utf8w(app_version());
        line = L"Press Check now to look for a newer release.";
        break;
    case U_CHECKING:
        head = L"Installed: version " + utf8w(app_version());
        line = L"Asking GitHub for the latest release...";
        break;
    case U_CHECKED:
    case U_DL_FAILED:
        if (!uinfo.ok) {
            head = L"Installed: version " + utf8w(app_version());
            line = uerror, lc = C::WARN;
        } else if (uinfo.newer) {
            head = L"Version " + utf8w(uinfo.version) + L" is available";
            line = L"Installed: version " + utf8w(app_version());
            if (uinfo.asset_size) line += L"  ·  download " + fmt_mb(uinfo.asset_size);
            if (ustate == U_DL_FAILED) line = uerror, lc = C::BAD;
            else if (!app_is_installed()) line = L"This copy was not installed with the setup: get the new one from the release page.", lc = C::DIM;
        } else {
            head = L"Up to date: version " + utf8w(app_version());
            line = L"The latest release is " + utf8w(uinfo.version) + L".";
            ok_mark = true;
        }
        break;
    case U_DOWNLOADING: {
        head = L"Downloading version " + utf8w(uinfo.version);
        uint64_t d = dl_done, t = dl_total;
        line = fmt_mb(d) + (t ? L" of " + fmt_mb(t) : L"") + L". The game restarts when the update is installed.";
        break;
    }
    }
    float tx = b.left;
    if (ok_mark) { check_mark(b.left, b.top + 14, 14, C::GOOD); tx += 26; }
    text(head, f_bodyb, Rf(tx, b.top + 8, tr, b.top + 30), uinfo.ok && uinfo.newer ? C::AMBER : C::LIT);
    text(line, f_body, Rf(b.left, b.top + 32, tr, b.top + 74), lc, LEFT, true);
    if (uinfo.ok && uinfo.newer && !uinfo.notes.empty() && ustate != U_DOWNLOADING) {
        std::wstring n = notes_excerpt(uinfo.notes, 3);
        text(n, f_hint, Rf(b.left, b.top + 76, b.right, b.top + 124), C::DIM, LEFT, true);
    } else if (ustate != U_DOWNLOADING) {
        std::string repo = update_repo();
        text(repo.empty() ? L"No update source is set for this build."
                          : L"Releases come from github.com/" + utf8w(repo),
             f_hint, Rf(b.left, b.top + 80, b.right, b.top + 100), C::DIM);
    }
}

void paint_widget(int i) {
    const Widget& w = ws[i];
    bool hv = i == hover && w.enabled, pr = i == pressed && hv, en = w.enabled;
    switch (w.kind) {
    case K_TAB: break;
    case K_BUTTON:
        round_rect(w.r, 6, !en ? C::PANEL : pr ? C::CTRL_PRESS : hv ? C::CTRL_HOVER : C::CTRL,
                   !en ? C::RULE : hv ? C::EDGE : C::CTRL_EDGE);
        text(w.text, f_btn, w.r, en ? C::TEXT : C::OFF, CENTER);
        break;
    case K_PRIMARY:
        round_rect(w.r, 6, !en ? C::PANEL : pr ? C::CRIMSON_LO : hv ? C::CRIMSON_HI : C::CRIMSON,
                   !en ? C::RULE : C::CRIMSON_HI);
        text(w.text, f_btn, w.r, en ? C::LIT : C::OFF, CENTER);
        break;
    case K_PLAY: {
        round_rect(w.r, 7, !en ? C::PANEL : pr ? C::CRIMSON_LO : hv ? C::CRIMSON_HI : C::CRIMSON,
                   !en ? C::RULE : C::CRIMSON_HI);
        if (en) {  // a faint sheen on the upper half
            ID2D1LinearGradientBrush* g = gradient({0, w.r.top}, {0, w.r.bottom}, C::LIT, C::LIT, 0.12f, 0.0f);
            rt->FillRoundedRectangle({w.r, 7, 7}, g);
            g->Release();
        }
        text(w.text, f_play, w.r, en ? C::LIT : C::OFF, CENTER);
        break;
    }
    case K_LINK:
        text(w.text, f_link, w.r, hv ? C::TEXT : C::DIM);
        if (hv) rt->FillRectangle(Rf(w.r.left, w.r.bottom - 8, w.r.right - 4, w.r.bottom - 7), B(C::TEXT, 0.6f));
        break;
    case K_TOGGLE: {
        if (hv) round_rect(w.r, 6, C::CTRL, 0, 1, 0.55f);
        D2D1_RECT_F s = Rf(CTRL_X, (w.r.top + w.r.bottom) / 2 - 12, CTRL_X + 46, (w.r.top + w.r.bottom) / 2 + 12);
        UINT32 fill = !en ? C::PANEL : w.val ? C::AMBER : C::CTRL;
        round_rect(s, 12, fill, w.val && en ? C::AMBER : hv ? C::EDGE : C::CTRL_EDGE);
        float kx = w.val ? s.right - 12 : s.left + 12;
        rt->FillEllipse(D2D1::Ellipse({kx, (s.top + s.bottom) / 2}, 8, 8), B(!en ? C::OFF : w.val ? 0x1a1206 : C::TEXT));
        text(w.val ? L"On" : L"Off", f_body, Rf(s.right + 12, w.r.top, s.right + 80, w.r.bottom),
             !en ? C::OFF : w.val ? C::LIT : C::DIM);
        break;
    }
    case K_CHOICE: {
        bool open = dd.w == i;
        round_rect(w.r, 6, !en ? C::PANEL : hv || open ? C::CTRL_HOVER : C::CTRL,
                   !en ? C::RULE : hv || open ? C::EDGE : C::CTRL_EDGE);
        text(w.opts[w.val], f_body, Rf(w.r.left + 14, w.r.top, w.r.right - 36, w.r.bottom), en ? C::TEXT : C::OFF);
        chevron(w.r.right - 20, (w.r.top + w.r.bottom) / 2, 5, en ? C::DIM : C::OFF, open);
        break;
    }
    }
}

void paint_focus() {
    if (!kb_nav || focus < 0 || focus >= (int)ws.size() || !usable(ws[focus]) || dd.w >= 0) return;
    const Widget& w = ws[focus];
    D2D1_RECT_F r = w.r;
    float rad = 7, wd = 2;
    if (w.kind == K_PLAY || w.kind == K_PRIMARY) wd = 3, r = Rf(r.left - 3, r.top - 3, r.right + 3, r.bottom + 3), rad = 9;
    else if (w.kind == K_LINK) r = Rf(r.left - 6, r.top + 2, r.right + 2, r.bottom - 2);
    else r = Rf(r.left - 2, r.top - 2, r.right + 2, r.bottom + 2);
    rt->DrawRoundedRectangle({r, rad, rad}, B(w.kind == K_PLAY ? 0xe8eef8 : C::EDGE), wd);
}

std::wstring status_line(UINT32& tone) {
    tone = 0;
    if (ustate == U_DOWNLOADING) {
        uint64_t d = dl_done, t = dl_total;
        wchar_t s[128];
        swprintf(s, 128, L"Downloading version %ls... %d%%", utf8w(uinfo.version).c_str(), t ? (int)(d * 100 / t) : 0);
        return s;
    }
    if (!flash.empty()) { tone = flash_tone; return flash; }
    if (disc_state != DISC_OK) {
        tone = disc_state == DISC_BAD ? C::BAD_WASH : 0;
        return disc_state == DISC_NONE ? L"Choose your disc image to begin." : L"Choose another disc image.";
    }
    if (uinfo.ok && uinfo.newer) return L"Version " + utf8w(uinfo.version) + L" is available: see System.";
    return L"Ready. Press Play to start the game.";
}

void paint_footer() {
    // progress / readiness bar, slanted at both ends
    float l = CARD_X + 8, r = CARD_R - 8, t = BAR_Y, b = BAR_Y + 8;
    fill_poly({{l + 8, t}, {r + 8, t}, {r, b}, {l, b}}, B(C::CTRL));
    float frac = 0;
    if (ustate == U_DOWNLOADING) frac = dl_total ? std::min(1.0f, (float)dl_done / (float)dl_total) : 0;
    else if (disc_state == DISC_OK) frac = 1;
    if (frac > 0) {
        float e = l + (r - l) * frac;
        ID2D1LinearGradientBrush* g = gradient({l, 0}, {r, 0}, 0x4a5568, ustate == U_DOWNLOADING ? C::EDGE : C::AMBER);
        fill_poly({{l + 8, t}, {e + 8, t}, {e, b}, {l, b}}, g);
        g->Release();
    }
    UINT32 tone;
    std::wstring s = status_line(tone);
    float pw = std::max(420.0f, text_width(s, f_body) + 48);
    D2D1_RECT_F pill = Rf(W / 2 - pw / 2, PILL_T, W / 2 + pw / 2, PILL_B);
    round_rect(pill, 6, tone ? tone : C::PANEL, tone == C::BAD_WASH ? C::BAD_EDGE : tone == C::GOOD_WASH ? C::GOOD_EDGE : 0);
    text(s, f_body, pill, tone ? C::LIT : C::TEXT, CENTER);
}

void paint_dropdown() {
    if (dd.w < 0) return;
    const Widget& w = ws[dd.w];
    D2D1_RECT_F r = dd.r;
    for (int k = 4; k >= 1; k--)
        rt->FillRoundedRectangle({Rf(r.left - k, r.top - k + 4, r.right + k, r.bottom + k + 4), 8, 8}, B(0, 0.08f));
    round_rect(r, 6, 0x1a2130, C::EDGE);
    for (int k = 0; k < (int)w.opts.size(); k++) {
        D2D1_RECT_F ir = Rf(r.left + 4, r.top + 4 + k * 32, r.right - 4, r.top + 4 + (k + 1) * 32);
        if (k == dd.hl) round_rect(ir, 4, C::CTRL_HOVER);
        if (k == w.val) check_mark(ir.left + 10, ir.top + 9, 12, C::AMBER, 2);
        text(w.opts[k], k == w.val ? f_bodyb : f_body, Rf(ir.left + 32, ir.top, ir.right - 8, ir.bottom),
             k == dd.hl ? C::LIT : C::TEXT);
    }
}

void paint() {
    if (!make_target()) return;
    refresh_enabled();
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->Clear(col(C::BG));
    paint_header();
    paint_tabs();
    for (const Card& c : cards)
        if (c.page == page) paint_card(c);
    if (page == PG_GAME) paint_disc_box();
    if (page == PG_SYSTEM) paint_update_box();
    paint_rows();
    for (int i = 0; i < (int)ws.size(); i++)
        if (visible(ws[i])) paint_widget(i);
    paint_footer();
    paint_focus();
    paint_dropdown();
    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) drop_target();
}

// ------------------------------------------------------------------ behaviour
void set_page(int p) {
    page = (p + PG_COUNT) % PG_COUNT;
    dd.w = -1;
    if (focus >= 0 && !visible(ws[focus])) focus = (int)(find(ID_TAB0 + page) - ws.data());
    redraw();
}

void open_dropdown(int i) {
    const Widget& w = ws[i];
    float h = (float)w.opts.size() * 32 + 8;
    float top = w.r.bottom + 4;
    if (top + h > H - 8) top = w.r.top - 4 - h;
    dd.w = i;
    dd.hl = w.val;
    dd.r = Rf(w.r.left, top, w.r.right, top + h);
    redraw();
}

void about() {
    std::wstring repo = utf8w(update_repo());
    std::wstring s =
        L"Destruction Derby 2 - Recompiled\nversion " + utf8w(app_version()) +
        L"\n\nAn unofficial static recompilation of Destruction Derby 2 (PlayStation, 1996) for Windows.\n\n"
        L"A fan project. It is not made, endorsed or supported by Sony Interactive Entertainment or "
        L"Reflections Interactive and has no connection with them. Destruction Derby is a trademark of its owners.\n\n"
        L"Bring your own disc: this program contains no game data. It reads the data from your own copy of the "
        L"North American disc (SCUS-94350), as a .cue/.bin or .chd image.";
    if (!repo.empty()) s += L"\n\nProject page: https://github.com/" + repo;
    MessageBoxW(wnd, s.c_str(), L"About", MB_OK | MB_ICONINFORMATION);
}

void launch_play() {
    if (disc_state != DISC_OK) {
        set_page(PG_GAME);
        flash = L"Choose your disc image first.", flash_tone = C::BAD_WASH;
        return;
    }
    if (ustate == U_DOWNLOADING) dl_cancel = true;
    save();
    play = true;
    DestroyWindow(wnd);
}

void command(int id) {
    flash.clear();
    switch (id) {
    case ID_TAB0: case ID_TAB1: case ID_TAB2: set_page(id - ID_TAB0); break;
    case ID_BROWSE: browse(); break;
    case ID_FIND: {
        std::string d = find_disc();
        if (d.empty()) flash = L"No disc image found next to the program. Choose it instead.", flash_tone = C::BAD_WASH;
        else set_disc(d), flash = L"Found " + widen(d.substr(d.find_last_of("\\/") + 1)), flash_tone = C::GOOD_WASH;
        break;
    }
    case ID_EDIT_CONTROLS:
    case ID_OPEN_INI:
        save();
        ShellExecuteA(wnd, "open", g_ini.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case ID_OPEN_FOLDER: {
        char cwd[MAX_PATH];
        GetCurrentDirectoryA(MAX_PATH, cwd);
        ShellExecuteA(wnd, "explore", cwd, nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    case ID_CHECK: start_check(); break;
    case ID_INSTALL:
        if (ustate == U_DOWNLOADING) dl_cancel = true;
        else start_download();
        break;
    case ID_ABOUT: about(); break;
    case ID_PROJECT: {
        std::string repo = update_repo();
        if (!repo.empty())
            ShellExecuteA(wnd, "open", ("https://github.com/" + repo + "/releases").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    case ID_PLAY: launch_play(); return;
    }
    redraw();
}

void activate(int i, bool from_mouse) {
    if (i < 0 || i >= (int)ws.size() || !usable(ws[i])) return;
    Widget& w = ws[i];
    focus = i;
    if (w.kind == K_TOGGLE) {
        w.val ^= 1;
        flash.clear();
        redraw();
        return;
    }
    if (w.kind == K_CHOICE) {
        (void)from_mouse;
        open_dropdown(i);
        return;
    }
    command(w.id);
}

std::vector<int> focus_order() {
    std::vector<int> o;
    for (int i = 0; i < (int)ws.size(); i++)
        if (usable(ws[i]) && ws[i].kind != K_TAB && ws[i].page != PG_ALL) o.push_back(i);
    for (int i = 0; i < (int)ws.size(); i++)
        if (usable(ws[i]) && ws[i].page == PG_ALL && ws[i].kind != K_TAB) o.push_back(i);
    o.insert(o.begin(), (int)(find(ID_TAB0 + page) - ws.data()));  // the strip is one stop
    return o;
}

void move_focus(int d) {
    std::vector<int> o = focus_order();
    auto it = std::find(o.begin(), o.end(), focus);
    int k = it == o.end() ? (d > 0 ? -1 : 0) : (int)(it - o.begin());
    k = (k + d + (int)o.size()) % (int)o.size();
    focus = o[k];
    redraw();
}

enum { KEY_BACK = 0x10000, KEY_TAB_PREV, KEY_TAB_NEXT, KEY_START };

void key(int k, bool shift = false) {
    kb_nav = true;
    if (dd.w >= 0) {
        Widget& w = ws[dd.w];
        int n = (int)w.opts.size();
        switch (k) {
        case VK_UP: dd.hl = (dd.hl + n - 1) % n; break;
        case VK_DOWN: dd.hl = (dd.hl + 1) % n; break;
        case VK_RETURN: case VK_SPACE: w.val = dd.hl; dd.w = -1; break;
        case VK_ESCAPE: case KEY_BACK: dd.w = -1; break;
        }
        redraw();
        return;
    }
    Widget* f = focus >= 0 && focus < (int)ws.size() ? &ws[focus] : nullptr;
    switch (k) {
    case VK_TAB: move_focus(shift ? -1 : 1); break;
    case VK_UP: move_focus(-1); break;
    case VK_DOWN: move_focus(1); break;
    case VK_LEFT:
    case VK_RIGHT: {
        int d = k == VK_LEFT ? -1 : 1;
        if (f && f->kind == K_TAB) { set_page(page + d); focus = (int)(find(ID_TAB0 + page) - ws.data()); }
        else if (f && f->kind == K_CHOICE && f->enabled) f->val = std::clamp(f->val + d, 0, (int)f->opts.size() - 1);
        else if (f && f->kind == K_TOGGLE && f->enabled) f->val = d > 0;
        else move_focus(d);
        break;
    }
    case VK_RETURN:
    case VK_SPACE:
        if (f) activate(focus, false);
        break;
    case KEY_TAB_PREV: set_page(page - 1); break;
    case KEY_TAB_NEXT: set_page(page + 1); break;
    case KEY_START: launch_play(); return;
    case VK_ESCAPE: DestroyWindow(wnd); return;
    }
    redraw();
}

// Controller: D-pad / left stick move, A select, B back, LB / RB tabs, Start plays.
void poll_pad() {
    static WORD prev;
    static DWORD held_since, last_repeat;
    XINPUT_STATE s{};
    WORD b = 0;
    for (DWORD i = 0; i < 4; i++) {
        if (XInputGetState(i, &s) != ERROR_SUCCESS) continue;
        b = s.Gamepad.wButtons;
        const SHORT dz = 16000;
        if (s.Gamepad.sThumbLY > dz) b |= XINPUT_GAMEPAD_DPAD_UP;
        if (s.Gamepad.sThumbLY < -dz) b |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (s.Gamepad.sThumbLX < -dz) b |= XINPUT_GAMEPAD_DPAD_LEFT;
        if (s.Gamepad.sThumbLX > dz) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
        if (b) break;
    }
    if (GetForegroundWindow() != wnd) { prev = b; return; }
    WORD down = b & ~prev;
    DWORD now = GetTickCount();
    const WORD dirs = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT;
    if (down & dirs) held_since = last_repeat = now;
    else if ((b & dirs) && now - held_since > 400 && now - last_repeat > 110) { down |= b & dirs; last_repeat = now; }
    prev = b;
    if (down & XINPUT_GAMEPAD_DPAD_UP) key(VK_UP);
    if (down & XINPUT_GAMEPAD_DPAD_DOWN) key(VK_DOWN);
    if (down & XINPUT_GAMEPAD_DPAD_LEFT) key(VK_LEFT);
    if (down & XINPUT_GAMEPAD_DPAD_RIGHT) key(VK_RIGHT);
    if (down & XINPUT_GAMEPAD_A) key(VK_RETURN);
    if (down & XINPUT_GAMEPAD_B) key(KEY_BACK);
    if (down & XINPUT_GAMEPAD_LEFT_SHOULDER) key(KEY_TAB_PREV);
    if (down & XINPUT_GAMEPAD_RIGHT_SHOULDER) key(KEY_TAB_NEXT);
    if (IsWindow(wnd) && (down & XINPUT_GAMEPAD_START)) key(KEY_START);
}

int hit(float x, float y) {
    for (int i = (int)ws.size() - 1; i >= 0; i--)
        if (visible(ws[i]) && inside(ws[i].r, x, y)) return i;
    return -1;
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    float mx = GET_X_LPARAM(lp) / scale, my = GET_Y_LPARAM(lp) / scale;
    switch (msg) {
    case WM_PAINT:
        paint();
        ValidateRect(h, nullptr);
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        if (dd.w >= 0) {
            int k = inside(dd.r, mx, my) ? (int)((my - dd.r.top - 4) / 32) : -1;
            if (k >= 0 && k < (int)ws[dd.w].opts.size() && k != dd.hl) dd.hl = k, redraw();
            return 0;
        }
        int nh = hit(mx, my);
        if (nh != hover) hover = nh, redraw();
        return 0;
    }
    case WM_MOUSELEAVE:
        if (hover != -1) hover = -1, redraw();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            bool hand = dd.w >= 0 || (hover >= 0 && ws[hover].enabled);
            SetCursor(LoadCursor(nullptr, hand ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
        kb_nav = false;
        if (dd.w >= 0) {
            if (inside(dd.r, mx, my)) {
                int k = (int)((my - dd.r.top - 4) / 32);
                if (k >= 0 && k < (int)ws[dd.w].opts.size()) ws[dd.w].val = k;
            }
            dd.w = -1;
            redraw();
            return 0;
        }
        pressed = hit(mx, my);
        SetCapture(h);
        redraw();
        return 0;
    case WM_LBUTTONUP: {
        ReleaseCapture();
        int p = pressed;
        pressed = -1;
        if (p >= 0 && p == hit(mx, my)) activate(p, true);
        redraw();
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (dd.w < 0 && hover >= 0 && ws[hover].kind == K_CHOICE && ws[hover].enabled) {
            Widget& w = ws[hover];
            w.val = std::clamp(w.val + (GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1), 0, (int)w.opts.size() - 1);
            redraw();
        }
        return 0;
    case WM_KEYDOWN: {
        bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        if (ctrl && wp == VK_TAB) key(shift ? KEY_TAB_PREV : KEY_TAB_NEXT);
        else if (ctrl && (wp == VK_NEXT || wp == VK_PRIOR)) key(wp == VK_PRIOR ? KEY_TAB_PREV : KEY_TAB_NEXT);
        else key((int)wp, shift);
        return 0;
    }
    case WM_DROPFILES: {
        char p[MAX_PATH];
        if (DragQueryFileA((HDROP)wp, 0, p, MAX_PATH)) {
            std::string s = p;
            set_page(PG_GAME);
            if ((s.size() > 4 && _stricmp(s.c_str() + s.size() - 4, ".cue") == 0) || is_chd_path(s)) set_disc(s);
            else flash = L"That is not a .cue or .chd file. Drop the .cue or .chd of your disc image.", flash_tone = C::BAD_WASH;
        }
        DragFinish((HDROP)wp);
        redraw();
        return 0;
    }
    case WM_TIMER: poll_pad(); return 0;
    case WM_APP_CHECKED: {
        std::unique_ptr<UpdateInfo> u((UpdateInfo*)lp);
        bool manual = ustate == U_CHECKING;
        uinfo = *u;
        uerror = utf8w(u->error);
        ustate = U_CHECKED;
        (void)manual;
        redraw();
        return 0;
    }
    case WM_APP_PROGRESS: redraw(); return 0;
    case WM_APP_DOWNLOADED: {
        std::unique_ptr<std::string> err((std::string*)lp);
        if (!wp) {
            ustate = dl_cancel ? U_CHECKED : U_DL_FAILED;
            uerror = dl_cancel ? L"" : utf8w(*err);
            if (dl_cancel) flash = L"Download cancelled.", flash_tone = 0;
            redraw();
            return 0;
        }
        save();
        if (!update_run_installer(dl_path)) {
            ustate = U_DL_FAILED;
            uerror = L"The installer could not be started.";
            redraw();
            return 0;
        }
        quit_for_update = true;
        DestroyWindow(h);
        return 0;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY:
        KillTimer(h, 1);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

// Returns false if the user closed the launcher instead of starting the game
// (or an update is being installed).
bool run_launcher(const std::string& ini_path) {
    g_ini = ini_path;
    play = quit_for_update = false;
    ws.clear(), cards.clear(), rows.clear();
    hover = pressed = focus = -1;
    page = PG_GAME;
    ustate = U_IDLE;
    uinfo = UpdateInfo{};

    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2f)) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&dwf))) {
        MessageBoxA(nullptr, "Direct2D is not available on this system.", "Destruction Derby 2", MB_ICONERROR);
        return false;
    }
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));

    const wchar_t* disp = L"Bahnschrift";
    const wchar_t* ui = L"Segoe UI";
    f_title = make_font(disp, 31, DWRITE_FONT_WEIGHT_BOLD, true);
    f_sub = make_font(ui, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, false);
    f_state = make_font(disp, 21, DWRITE_FONT_WEIGHT_BOLD, true);
    f_ver = make_font(ui, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, false);
    f_tab = make_font(disp, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
    f_card = make_font(disp, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
    f_body = make_font(ui, 13, DWRITE_FONT_WEIGHT_NORMAL, false);
    f_bodyb = make_font(ui, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, false);
    f_hint = make_font(ui, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, false);
    f_btn = make_font(ui, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, false);
    f_play = make_font(disp, 22, DWRITE_FONT_WEIGHT_BOLD, true);
    f_link = make_font(disp, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);

    // size: the DPI scale, shrunk if the screen is too short for it
    HDC sdc = GetDC(nullptr);
    scale = GetDeviceCaps(sdc, LOGPIXELSY) / 96.0f;
    ReleaseDC(nullptr, sdc);
    RECT work;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &work, 0);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT fr{0, 0, 100, 100};
    AdjustWindowRect(&fr, style, FALSE);
    float avail = (float)(work.bottom - work.top - (fr.bottom - fr.top - 100) - 8);
    if (H * scale > avail) scale = std::max(0.6f, avail / H);

    WNDCLASSW wc{};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIcon(wc.hInstance, MAKEINTRESOURCE(1));
    wc.lpszClassName = L"DD2RecompLauncher";
    RegisterClassW(&wc);

    RECT r{0, 0, (LONG)std::ceil(W * scale), (LONG)std::ceil(H * scale)};
    AdjustWindowRect(&r, style, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    wnd = CreateWindowW(L"DD2RecompLauncher", L"Destruction Derby 2 - Recompiled", style,
                        work.left + (work.right - work.left - ww) / 2, work.top + (work.bottom - work.top - wh) / 2, ww,
                        wh, nullptr, nullptr, wc.hInstance, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(wnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    COLORREF cap = RGB(0x1e, 0x26, 0x35);
    DwmSetWindowAttribute(wnd, 35 /* DWMWA_CAPTION_COLOR */, &cap, sizeof cap);
    DragAcceptFiles(wnd, TRUE);

    build();
    ShowWindow(wnd, SW_SHOW);
    SetTimer(wnd, 1, 33, nullptr);
    if (config_int("update.check", 1) && !managed_by_recomplauncher()) start_check();

    MSG m;
    while (GetMessage(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    dl_cancel = true;  // a download still running stops (its result goes nowhere)
    drop_target();
    for (IDWriteTextFormat** f : {&f_title, &f_sub, &f_state, &f_ver, &f_tab, &f_card, &f_body, &f_bodyb, &f_hint, &f_btn,
                                  &f_play, &f_link})
        release(*f);
    release(wic);
    release(dwf);
    release(d2f);
    UnregisterClassW(L"DD2RecompLauncher", GetModuleHandle(nullptr));
    if (SUCCEEDED(co)) CoUninitialize();
    return play && !quit_for_update;
}
