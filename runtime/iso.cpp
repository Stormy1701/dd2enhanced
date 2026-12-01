// Minimal ISO9660 lookup on a mounted disc (for loading the boot executable),
// and the check that a disc image is the one this build was recompiled from.
#include "rt.h"
#include <cctype>

static bool read_user(Disc& d, uint32_t lba, uint8_t* out2048) {
    uint8_t raw[2352];
    if (!d.read_sector(lba, raw)) return false;
    memcpy(out2048, raw + 24, 2048);
    return true;
}

static bool find_in_dir(Disc& d, uint32_t lba, uint32_t size, const std::string& name, uint32_t* flba, uint32_t* fsize) {
    std::vector<uint8_t> buf((size + 2047) / 2048 * 2048);
    for (uint32_t i = 0; i < buf.size() / 2048; i++)
        if (!read_user(d, lba + i, buf.data() + i * 2048)) return false;
    size_t p = 0;
    while (p < size) {
        uint8_t len = buf[p];
        if (!len) { p = (p / 2048 + 1) * 2048; continue; }
        if (p + 33 > buf.size() || p + 33 + buf[p + 32] > buf.size()) return false;
        uint32_t el, es;
        memcpy(&el, &buf[p + 2], 4);
        memcpy(&es, &buf[p + 10], 4);
        std::string n((const char*)&buf[p + 33], buf[p + 32]);
        size_t semi = n.find(';');
        if (semi != std::string::npos) n.resize(semi);
        std::string a = n, b = name;
        for (auto& ch : a) ch = (char)toupper((unsigned char)ch);
        for (auto& ch : b) ch = (char)toupper((unsigned char)ch);
        if (a == b) { *flba = el; *fsize = es; return true; }
        p += len;
    }
    return false;
}

static bool is_iso(Disc& d, uint32_t* rl, uint32_t* rs) {
    uint8_t pvd[2048];
    if (!read_user(d, 16, pvd) || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) return false;
    memcpy(rl, pvd + 156 + 2, 4);
    memcpy(rs, pvd + 156 + 10, 4);
    return true;
}

static bool read_file(Disc& d, const std::string& name, std::vector<uint8_t>& out, uint32_t max_size = 16u << 20) {
    uint32_t rl, rs, fl, fs;
    if (!is_iso(d, &rl, &rs) || !find_in_dir(d, rl, rs, name, &fl, &fs) || fs > max_size) return false;
    out.resize((fs + 2047) / 2048 * 2048);
    for (uint32_t i = 0; i < out.size() / 2048; i++)
        if (!read_user(d, fl + i, out.data() + i * 2048)) return false;
    out.resize(fs);
    return true;
}

bool iso_read_file(const std::string& name, std::vector<uint8_t>& out) { return read_file(g_disc, name, out); }

bool iso_find(const std::string& name, uint32_t* lba, uint32_t* size) {
    uint32_t rl, rs;
    return is_iso(g_disc, &rl, &rs) && find_in_dir(g_disc, rl, rs, name, lba, size);
}

static uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

// The North American release, Destruction Derby 2 (USA, Canada), SCUS-94350:
// its boot executable, which the recompiled code was generated from.
static const char* const kBootFile = "SCUS_943.50";
static const uint32_t kBootSize = 436224, kBootCrc = 0x31662627;

DiscCheck disc_check_game(const std::string& cue_path, std::string* serial) {
    if (serial) serial->clear();
    Disc d;
    if (!d.open(cue_path)) return DISC_GAME_UNREADABLE;
    DiscCheck r = DISC_GAME_OK;
    uint32_t rl, rs;
    std::vector<uint8_t> cnf, exe;
    if (!is_iso(d, &rl, &rs) || !read_file(d, "SYSTEM.CNF", cnf, 4096)) {
        r = DISC_GAME_NOT_PS1;
    } else {
        // BOOT = cdrom:\SCUS_943.50;1  ->  SCUS_943.50
        std::string text(cnf.begin(), cnf.end()), boot;
        for (size_t p = 0; p < text.size();) {
            size_t e = text.find_first_of("\r\n", p);
            std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
            p = e == std::string::npos ? text.size() : e + 1;
            size_t k = line.find_first_not_of(" \t");
            if (k == std::string::npos || _strnicmp(line.c_str() + k, "BOOT", 4) != 0 || isalnum((unsigned char)line[k + 4]))
                continue;
            size_t eq = line.find('=', k);
            if (eq == std::string::npos) continue;
            boot = line.substr(eq + 1);
            size_t s = boot.find_last_of("\\/:");
            if (s != std::string::npos) boot = boot.substr(s + 1);
            size_t semi = boot.find(';');
            if (semi != std::string::npos) boot.resize(semi);
            while (!boot.empty() && (boot.back() == ' ' || boot.back() == '\t')) boot.pop_back();
            break;
        }
        for (auto& ch : boot) ch = (char)toupper((unsigned char)ch);
        if (serial) {  // SCUS_943.50 -> SCUS-94350
            for (char ch : boot)
                if (ch == '_') *serial += '-';
                else if (ch != '.') *serial += ch;
        }
        if (boot != kBootFile) r = DISC_GAME_OTHER;
        else if (!read_file(d, kBootFile, exe) || exe.size() != kBootSize || crc32(exe.data(), exe.size()) != kBootCrc)
            r = DISC_GAME_OTHER_VERSION;
    }
    d.close();
    return r;
}
