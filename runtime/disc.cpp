// Multi-file BIN/CUE disc image reader (Redump layout).
#include "rt.h"
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

Disc g_disc;

static uint32_t msf_to_frames(const std::string& s) {
    int m = 0, sec = 0, f = 0;
    sscanf(s.c_str(), "%d:%d:%d", &m, &sec, &f);
    return (uint32_t)((m * 60 + sec) * 75 + f);
}

bool Disc::open(const std::string& cue_path) {
    namespace fs = std::filesystem;
    std::ifstream in(cue_path);
    if (!in) return false;
    fs::path dir = fs::path(cue_path).parent_path();
    std::string line, cur_file;
    uint32_t file_lba = 0;
    uint32_t cur_file_sectors = 0;
    std::vector<Track> out;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string kw;
        ls >> kw;
        for (auto& ch : kw) ch = (char)toupper((unsigned char)ch);
        if (kw == "FILE") {
            size_t q1 = line.find('"'), q2 = line.rfind('"');
            if (!cur_file.empty()) file_lba += cur_file_sectors;
            cur_file = (dir / line.substr(q1 + 1, q2 - q1 - 1)).string();
            std::error_code ec;
            cur_file_sectors = (uint32_t)(fs::file_size(cur_file, ec) / 2352);
            if (ec) { rt_log(LOG_CD, "missing track file %s", cur_file.c_str()); return false; }
        } else if (kw == "TRACK") {
            std::string num, type;
            ls >> num >> type;
            Track t;
            t.file = cur_file;
            t.audio = type == "AUDIO";
            t.file_lba = file_lba;
            t.sectors = cur_file_sectors;
            t.index1 = file_lba;
            out.push_back(t);
        } else if (kw == "INDEX") {
            std::string num, msf;
            ls >> num >> msf;
            if (!out.empty() && num == "01") out.back().index1 = out.back().file_lba + msf_to_frames(msf);
        }
    }
    if (out.empty()) return false;
    for (auto& t : out) {
        t.fp = fopen(t.file.c_str(), "rb");
        if (!t.fp) { rt_log(LOG_CD, "cannot open %s", t.file.c_str()); return false; }
    }
    tracks = std::move(out);
    total_sectors = tracks.back().file_lba + tracks.back().sectors;
    rt_log(LOG_CD, "disc: %d tracks, %u sectors", (int)tracks.size(), total_sectors);
    return true;
}

uint32_t Disc::track_start(int t) const {
    if (t < 1 || t > (int)tracks.size()) return 0;
    return tracks[t - 1].index1;
}

bool Disc::is_audio_at(uint32_t lba) const {
    for (auto& t : tracks)
        if (lba >= t.file_lba && lba < t.file_lba + t.sectors) return t.audio;
    return false;
}

bool Disc::read_sector(uint32_t lba, uint8_t* out) {
    for (auto& t : tracks) {
        if (lba < t.file_lba || lba >= t.file_lba + t.sectors) continue;
        _fseeki64(t.fp, (int64_t)(lba - t.file_lba) * 2352, SEEK_SET);
        return fread(out, 1, 2352, t.fp) == 2352;
    }
    memset(out, 0, 2352);
    return false;
}
