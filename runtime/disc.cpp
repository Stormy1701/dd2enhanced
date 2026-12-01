// BIN/CUE disc image reader: one BIN per track (Redump) or one combined BIN
// holding every track.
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
    close();
    std::ifstream in(cue_path);
    if (!in) return false;
    fs::path dir = fs::path(cue_path).parent_path();

    // Per track as the cue sheet gives it; offsets in sectors from the start
    // of the track's file.
    struct Raw { int file = 0; bool audio = false; uint32_t pregap = 0; int64_t idx0 = -1, idx1 = -1; };
    std::vector<Raw> raw;
    std::vector<std::string> names;
    std::vector<uint32_t> file_sectors;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string kw;
        ls >> kw;
        for (auto& ch : kw) ch = (char)toupper((unsigned char)ch);
        if (kw == "FILE") {
            size_t q1 = line.find('"'), q2 = line.rfind('"');
            std::string name;
            if (q1 != std::string::npos && q2 > q1) name = line.substr(q1 + 1, q2 - q1 - 1);
            else ls >> name;
            std::string path = (dir / name).string();
            std::error_code ec;
            uint64_t size = fs::file_size(path, ec);
            if (ec) { rt_log(LOG_CD, "missing track file %s", path.c_str()); return false; }
            names.push_back(path);
            file_sectors.push_back((uint32_t)(size / 2352));
        } else if (kw == "TRACK") {
            std::string num, type;
            ls >> num >> type;
            for (auto& ch : type) ch = (char)toupper((unsigned char)ch);
            if (names.empty()) return false;
            Raw r;
            r.file = (int)names.size() - 1;
            r.audio = type == "AUDIO";
            raw.push_back(r);
        } else if (kw == "INDEX" && !raw.empty()) {
            std::string num, msf;
            ls >> num >> msf;
            int n = atoi(num.c_str());
            if (n == 0) raw.back().idx0 = msf_to_frames(msf);
            else if (n == 1) raw.back().idx1 = msf_to_frames(msf);
        } else if (kw == "PREGAP" && !raw.empty()) {
            std::string msf;
            ls >> msf;
            raw.back().pregap = msf_to_frames(msf);
        }
    }
    if (raw.empty()) return false;

    // Lay the tracks out on the disc. A track's data runs from its first INDEX
    // to the next track's first INDEX in the same file, or to the end of the
    // file. A PREGAP comes before that and takes no space in the file.
    std::vector<Track> out;
    uint32_t file_base = 0;   // absolute LBA of the current file's first sector
    int cur_file = -1;
    for (size_t i = 0; i < raw.size(); i++) {
        const Raw& r = raw[i];
        if (r.idx1 < 0) { rt_log(LOG_CD, "track %d has no INDEX 01", (int)i + 1); return false; }
        if (r.file != cur_file) {
            if (cur_file >= 0) file_base = out.back().start + out.back().sectors;
            cur_file = r.file;
        }
        file_base += r.pregap;
        uint32_t first = (uint32_t)(r.idx0 >= 0 ? r.idx0 : r.idx1);
        uint32_t end = file_sectors[r.file];
        if (i + 1 < raw.size() && raw[i + 1].file == r.file) {
            const Raw& n = raw[i + 1];
            end = (uint32_t)(n.idx0 >= 0 ? n.idx0 : n.idx1);
        }
        if (end < first) end = first;
        Track t;
        t.file = r.file;
        t.audio = r.audio;
        t.file_lba = file_base;
        t.data_lba = file_base + first;
        t.start = t.data_lba - r.pregap;
        t.sectors = r.pregap + (end - first);
        t.index1 = file_base + (uint32_t)r.idx1;
        out.push_back(t);
    }

    std::vector<FILE*> fps;
    for (auto& n : names) {
        FILE* fp = fopen(n.c_str(), "rb");
        if (!fp) {
            rt_log(LOG_CD, "cannot open %s", n.c_str());
            for (auto* o : fps) fclose(o);
            return false;
        }
        fps.push_back(fp);
    }
    files = std::move(fps);
    tracks = std::move(out);
    total_sectors = tracks.back().start + tracks.back().sectors;
    rt_log(LOG_CD, "disc: %d tracks in %d file(s), %u sectors",
           (int)tracks.size(), (int)files.size(), total_sectors);
    for (size_t i = 0; i < tracks.size(); i++)
        rt_log(LOG_CD, "  track %02d %s start %u index1 %u sectors %u", (int)i + 1,
               tracks[i].audio ? "audio" : "data", tracks[i].start, tracks[i].index1, tracks[i].sectors);
    return true;
}

uint32_t Disc::track_start(int t) const {
    if (t < 1 || t > (int)tracks.size()) return 0;
    return tracks[t - 1].index1;
}

bool Disc::is_audio_at(uint32_t lba) const {
    for (auto& t : tracks)
        if (lba >= t.start && lba < t.start + t.sectors) return t.audio;
    return false;
}

bool Disc::read_sector(uint32_t lba, uint8_t* out) {
    for (auto& t : tracks) {
        if (lba < t.start || lba >= t.start + t.sectors) continue;
        if (lba < t.data_lba) { memset(out, 0, 2352); return true; }   // PREGAP: silence
        FILE* fp = files[t.file];
        _fseeki64(fp, (int64_t)(lba - t.file_lba) * 2352, SEEK_SET);
        return fread(out, 1, 2352, fp) == 2352;
    }
    memset(out, 0, 2352);
    return false;
}

void Disc::close() {
    for (auto* fp : files) if (fp) fclose(fp);
    files.clear();
    tracks.clear();
    total_sectors = 0;
}
