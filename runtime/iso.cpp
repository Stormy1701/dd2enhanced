// Minimal ISO9660 lookup on the mounted disc (for loading the boot executable).
#include "rt.h"
#include <cctype>

static bool read_user(uint32_t lba, uint8_t* out2048) {
    uint8_t raw[2352];
    if (!g_disc.read_sector(lba, raw)) return false;
    memcpy(out2048, raw + 24, 2048);
    return true;
}

static bool find_in_dir(uint32_t lba, uint32_t size, const std::string& name, uint32_t* flba, uint32_t* fsize) {
    std::vector<uint8_t> buf((size + 2047) / 2048 * 2048);
    for (uint32_t i = 0; i < buf.size() / 2048; i++)
        if (!read_user(lba + i, buf.data() + i * 2048)) return false;
    size_t p = 0;
    while (p < size) {
        uint8_t len = buf[p];
        if (!len) { p = (p / 2048 + 1) * 2048; continue; }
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

bool iso_read_file(const std::string& name, std::vector<uint8_t>& out) {
    uint8_t pvd[2048];
    if (!read_user(16, pvd) || memcmp(pvd + 1, "CD001", 5) != 0) return false;
    uint32_t rl, rs;
    memcpy(&rl, pvd + 156 + 2, 4);
    memcpy(&rs, pvd + 156 + 10, 4);
    uint32_t fl, fs;
    if (!find_in_dir(rl, rs, name, &fl, &fs)) return false;
    out.resize((fs + 2047) / 2048 * 2048);
    for (uint32_t i = 0; i < out.size() / 2048; i++)
        if (!read_user(fl + i, out.data() + i * 2048)) return false;
    out.resize(fs);
    return true;
}

bool iso_find(const std::string& name, uint32_t* lba, uint32_t* size) {
    uint8_t pvd[2048];
    if (!read_user(16, pvd) || memcmp(pvd + 1, "CD001", 5) != 0) return false;
    uint32_t rl, rs;
    memcpy(&rl, pvd + 156 + 2, 4);
    memcpy(&rs, pvd + 156 + 10, 4);
    return find_in_dir(rl, rs, name, lba, size);
}
