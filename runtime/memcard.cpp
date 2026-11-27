// Memory card: standard 128 KB raw image (compatible with common emulators'
// .mcd files) and the BIOS "bu00:" file layer on top of it.
#include <filesystem>
#include <string>
#include <vector>
#include "rt.h"

namespace {
constexpr int FRAME = 128, BLOCK = 8192, NBLOCKS = 16;
std::vector<uint8_t> img(NBLOCKS * BLOCK);
std::string path;
bool present;

uint8_t* frame(int n) { return &img[(size_t)n * FRAME]; }
void checksum(int n) {
    uint8_t x = 0;
    for (int i = 0; i < 127; i++) x ^= frame(n)[i];
    frame(n)[127] = x;
}
uint32_t dir_state(int b) { uint32_t v; memcpy(&v, frame(b), 4); return v; }
uint32_t dir_size(int b) { uint32_t v; memcpy(&v, frame(b) + 4, 4); return v; }
uint16_t dir_next(int b) { uint16_t v; memcpy(&v, frame(b) + 8, 2); return v; }
std::string dir_name(int b) { return std::string((const char*)frame(b) + 10, strnlen((const char*)frame(b) + 10, 20)); }

void save() {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(img.data(), 1, img.size(), f); fclose(f); }
}

void format_image() {
    std::fill(img.begin(), img.end(), 0);
    frame(0)[0] = 'M'; frame(0)[1] = 'C';
    checksum(0);
    for (int b = 1; b < 16; b++) {
        uint32_t st = 0xA0;
        memcpy(frame(b), &st, 4);
        frame(b)[8] = frame(b)[9] = 0xFF;
        checksum(b);
    }
    for (int f = 16; f < 36; f++) {
        memset(frame(f), 0, FRAME);
        uint32_t bad = 0xFFFFFFFF;
        memcpy(frame(f), &bad, 4);
        frame(f)[8] = frame(f)[9] = 0xFF;
        checksum(f);
    }
    memcpy(frame(63), frame(0), FRAME);
}

// "bu00:NAME" -> NAME; only port 0 has a card.
bool split(const std::string& full, std::string& name) {
    if (full.size() < 5 || full.compare(0, 2, "bu") != 0) return false;
    if (full[2] != '0' || full[3] != '0') return false;   // bu00 = slot 1
    name = full.substr(5);
    return true;
}

bool match(const std::string& pat, const std::string& s) {
    size_t i = 0;
    for (; i < pat.size(); i++) {
        if (pat[i] == '*') return true;
        if (i >= s.size()) return false;
        if (pat[i] != '?' && pat[i] != s[i]) return false;
    }
    return i == s.size();
}

int find_file(const std::string& name) {
    for (int b = 1; b < 16; b++)
        if (dir_state(b) == 0x51 && dir_name(b) == name) return b;
    return -1;
}

std::vector<int> chain(int first) {
    std::vector<int> out;
    for (int b = first; b >= 1 && b < 16 && out.size() < 15;) {
        out.push_back(b);
        uint16_t n = dir_next(b);
        if (n == 0xFFFF) break;
        b = n + 1;
    }
    return out;
}

struct Fd { bool open = false; std::vector<int> blocks; uint32_t pos = 0, size = 0; };
Fd fds[16];

int dir_iter;          // for firstfile/nextfile
std::string dir_pattern;

bool write_dirent(uint32_t addr) {
    for (; dir_iter < 16; dir_iter++) {
        int b = dir_iter;
        if (dir_state(b) != 0x51 || !match(dir_pattern, dir_name(b))) continue;
        std::string n = dir_name(b);
        for (int i = 0; i < 20; i++) mem_w8(addr + i, i < (int)n.size() ? (uint8_t)n[i] : 0);
        mem_w32(addr + 20, 0x50);                // attr
        mem_w32(addr + 24, dir_size(b));
        mem_w32(addr + 28, 0);
        mem_w32(addr + 32, (uint32_t)b);         // head block
        mem_w32(addr + 36, 0);
        dir_iter++;
        return true;
    }
    return false;
}
}  // namespace

void mc_init(const std::string& p) {
    path = p;
    present = true;
    FILE* f = fopen(p.c_str(), "rb");
    if (f) {
        size_t n = fread(img.data(), 1, img.size(), f);
        fclose(f);
        if (n != img.size() || img[0] != 'M' || img[1] != 'C') format_image();
    } else {
        format_image();
        save();
    }
    rt_log(LOG_BIOS, "memory card: %s", p.c_str());
}

bool mc_present(uint32_t port) { return present && (port & 0x10) == 0; }

int mc_open(const std::string& full, uint32_t mode) {
    std::string name;
    if (!present || !split(full, name)) return -1;
    int fd = -1;
    for (int i = 2; i < 16; i++) if (!fds[i].open) { fd = i; break; }
    if (fd < 0) return -1;
    int first = find_file(name);
    if (mode & 0x200) {                         // O_CREAT: allocate (mode >> 16) blocks
        if (first >= 0) return -1;
        int need = std::max(1u, mode >> 16);
        std::vector<int> freeb;
        for (int b = 1; b < 16 && (int)freeb.size() < need; b++)
            if ((dir_state(b) & 0xF0) == 0xA0) freeb.push_back(b);
        if ((int)freeb.size() < need) return -1;
        for (size_t k = 0; k < freeb.size(); k++) {
            int b = freeb[k];
            memset(frame(b), 0, FRAME);
            uint32_t st = k == 0 ? 0x51 : (k + 1 == freeb.size() ? 0x53 : 0x52);
            memcpy(frame(b), &st, 4);
            if (k == 0) {
                uint32_t sz = (uint32_t)need * BLOCK;
                memcpy(frame(b) + 4, &sz, 4);
                memcpy(frame(b) + 10, name.c_str(), std::min<size_t>(name.size(), 20));
            }
            uint16_t nx = k + 1 < freeb.size() ? (uint16_t)(freeb[k + 1] - 1) : 0xFFFF;
            memcpy(frame(b) + 8, &nx, 2);
            checksum(b);
            memset(&img[(size_t)b * BLOCK], 0, BLOCK);
        }
        first = freeb[0];
        save();
    }
    if (first < 0) return -1;
    fds[fd].open = true;
    fds[fd].blocks = chain(first);
    fds[fd].pos = 0;
    fds[fd].size = (uint32_t)fds[fd].blocks.size() * BLOCK;
    return fd;
}

static uint8_t* fd_byte(Fd& f, uint32_t pos) {
    size_t bi = pos / BLOCK;
    if (bi >= f.blocks.size()) return nullptr;
    return &img[(size_t)f.blocks[bi] * BLOCK + pos % BLOCK];
}

int mc_read(int fd, uint32_t buf, uint32_t len) {
    if (fd < 0 || fd >= 16 || !fds[fd].open) return -1;
    Fd& f = fds[fd];
    uint32_t n = 0;
    for (; n < len && f.pos < f.size; n++, f.pos++) mem_w8(buf + n, *fd_byte(f, f.pos));
    return (int)n;
}

int mc_write(int fd, uint32_t buf, uint32_t len) {
    if (fd < 0 || fd >= 16 || !fds[fd].open) return -1;
    Fd& f = fds[fd];
    uint32_t n = 0;
    for (; n < len && f.pos < f.size; n++, f.pos++) *fd_byte(f, f.pos) = (uint8_t)mem_r8(buf + n);
    save();
    return (int)n;
}

int mc_lseek(int fd, int32_t off, int whence) {
    if (fd < 0 || fd >= 16 || !fds[fd].open) return -1;
    Fd& f = fds[fd];
    int64_t p = whence == 0 ? off : whence == 1 ? (int64_t)f.pos + off : (int64_t)f.size + off;
    f.pos = (uint32_t)std::clamp<int64_t>(p, 0, f.size);
    return (int)f.pos;
}

bool mc_is_fd(int fd) { return fd >= 2 && fd < 16 && fds[fd].open; }
int mc_close(int fd) {
    if (!mc_is_fd(fd)) return -1;
    fds[fd].open = false;
    return fd;
}

uint32_t mc_firstfile(const std::string& full, uint32_t dirent) {
    std::string name;
    if (!present || !split(full, name)) return 0;
    dir_pattern = name.empty() ? "*" : name;
    dir_iter = 1;
    return write_dirent(dirent) ? dirent : 0;
}

uint32_t mc_nextfile(uint32_t dirent) { return write_dirent(dirent) ? dirent : 0; }

bool mc_erase(const std::string& full) {
    std::string name;
    if (!present || !split(full, name)) return false;
    int first = find_file(name);
    if (first < 0) return false;
    for (int b : chain(first)) {
        uint32_t st = (dir_state(b) & 0x0F) | 0xA0;
        memcpy(frame(b), &st, 4);
        checksum(b);
    }
    save();
    return true;
}

bool mc_format() {
    if (!present) return false;
    format_image();
    save();
    return true;
}

// ---- host-side file access (autosave) ----
bool mc_host_busy() {
    for (int i = 2; i < 16; i++)
        if (fds[i].open) return true;
    return false;
}

bool mc_host_read(const std::string& name, std::vector<uint8_t>& out) {
    int first = present ? find_file(name) : -1;
    if (first < 0) return false;
    out.clear();
    for (int b : chain(first)) out.insert(out.end(), &img[(size_t)b * BLOCK], &img[(size_t)b * BLOCK] + BLOCK);
    return true;
}

// Create (one block per 8 KB) or overwrite a file; false if the card is full.
bool mc_host_write(const std::string& name, const uint8_t* data, size_t len) {
    if (!present || name.empty() || name.size() > 20) return false;
    int need = (int)std::max<size_t>(1, (len + BLOCK - 1) / BLOCK);
    int first = find_file(name);
    if (first >= 0 && (int)chain(first).size() != need) {
        mc_erase("bu00:" + name);
        first = -1;
    }
    if (first < 0) {
        int fd = mc_open("bu00:" + name, 0x200u | ((uint32_t)need << 16));
        if (fd < 0) return false;
        fds[fd].open = false;
        first = find_file(name);
        if (first < 0) return false;
    }
    std::vector<int> bl = chain(first);
    for (size_t k = 0; k < bl.size(); k++) {
        uint8_t* dst = &img[(size_t)bl[k] * BLOCK];
        size_t off = k * BLOCK, n = off < len ? std::min<size_t>(BLOCK, len - off) : 0;
        memset(dst, 0, BLOCK);
        if (n) memcpy(dst, data + off, n);
    }
    save();
    return true;
}

const std::string& mc_path() { return path; }

void mc_raw_write(uint32_t sector, uint32_t buf) {
    if (sector >= 1024) return;
    for (int i = 0; i < FRAME; i++) frame((int)sector)[i] = (uint8_t)mem_r8(buf + i);
    save();
}

void mc_raw_read(uint32_t sector, uint32_t buf) {
    if (sector >= 1024) return;
    for (int i = 0; i < FRAME; i++) mem_w8(buf + i, frame((int)sector)[i]);
}

// --mc-selftest: exercise the file layer through guest RAM buffers.
int mc_selftest(bool keep) {
    const uint32_t buf = 0x80180000, dirent = 0x80181000;
    const char* name = "bu00:BASCUS-94350TEST";
    int fails = 0;
    auto check = [&](bool ok, const char* what) { rt_log(0, "  %-34s %s", what, ok ? "ok" : "FAIL"); fails += !ok; };
    mc_erase(name);
    int fd = mc_open(name, 0x200 | (1u << 16));
    check(fd >= 0, "create 1-block file");
    for (int i = 0; i < 8192; i++) mem_w8(buf + i, (uint8_t)(i * 7 + 3));
    check(mc_write(fd, buf, 8192) == 8192, "write 8 KB");
    mc_close(fd);
    fd = mc_open(name, 1);
    check(fd >= 0, "reopen for read");
    for (int i = 0; i < 8192; i++) mem_w8(buf + i, 0);
    check(mc_read(fd, buf, 8192) == 8192, "read 8 KB");
    bool same = true;
    for (int i = 0; i < 8192; i++) same &= mem_r8(buf + i) == (uint8_t)(i * 7 + 3);
    check(same, "data matches");
    mc_close(fd);
    check(mc_firstfile("bu00:BASCUS*", dirent) == dirent, "firstfile finds it");
    check(mc_open(name, 0x200 | (1u << 16)) < 0, "create existing name fails");
    if (!keep) check(mc_erase(name), "erase");
    if (!keep) check(mc_firstfile("bu00:BASCUS*", dirent) == 0, "gone after erase");
    // reload from disk and verify the directory entry survived
    std::string p = path;
    mc_init(p);
    check((find_file("BASCUS-94350TEST") >= 0) == keep, "persisted to card image");
    return fails;
}
