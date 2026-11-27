// Native FMV playback for the intro/outro movies (replaces the NTSCINTR /
// NTSCXTRO player programs). Frames are assembled from the STR file on the
// user's disc, bit-decoded by the game's own recompiled DecDCTvlc, then
// decoded by the MDEC model in 24-bit colour. XA audio is decoded alongside.
#include <algorithm>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>
#include "render.h"
#include "rt.h"

bool iso_find(const std::string& name, uint32_t* lba, uint32_t* size);
std::vector<uint8_t> mdec_decode_frame(const uint32_t* rle, size_t words);
void mdec_set_default_tables();
extern DisplayInfo g_last_display;

namespace {

constexpr uint32_t VLC_DECODE = 0x80107D6C;   // DecDCTvlc inside the player EXE
constexpr uint32_t BUF_IN = 0x80140000;       // player arena (free while it runs)
constexpr uint32_t BUF_OUT = 0x80160000;

// ---- XA ADPCM -----------------------------------------------------------
struct XaState {
    int32_t old[2] = {0, 0}, older[2] = {0, 0};
    double phase = 0;
    int16_t last[2] = {0, 0};
};
const int K0[4] = {0, 60, 115, 98}, K1[4] = {0, 0, -52, -55};

void xa_decode(const uint8_t* raw, XaState& st, std::deque<int16_t>& out44) {
    uint8_t ci = raw[19];
    bool stereo = ci & 1, half = ci & 4, eight = ci & 0x10;
    std::vector<int16_t> l, r;
    for (int g = 0; g < 18; g++) {
        const uint8_t* base = raw + 24 + g * 128;
        int blocks = eight ? 4 : 8;
        for (int blk = 0; blk < blocks; blk++) {
            uint8_t sf = base[4 + blk];
            int range = sf & 0x0F, filt = (sf >> 4) & 3;
            if (range > 12) range = 9;
            int ch = stereo ? (blk & 1) : 0;
            auto& dst = (stereo && (blk & 1)) ? r : l;
            for (int i = 0; i < 28; i++) {
                int32_t s;
                if (eight) s = (int16_t)(base[16 + i * 4 + blk] << 8) >> range;
                else {
                    uint8_t b = base[16 + i * 4 + blk / 2];
                    int nib = (blk & 1) ? (b >> 4) : (b & 15);
                    s = (int16_t)(nib << 12) >> range;
                }
                s += (st.old[ch] * K0[filt] + st.older[ch] * K1[filt] + 32) >> 6;
                s = std::clamp(s, -32768, 32767);
                st.older[ch] = st.old[ch];
                st.old[ch] = s;
                dst.push_back((int16_t)s);
            }
        }
    }
    if (!stereo) r = l;
    double rate = half ? 18900.0 : 37800.0, step = rate / 44100.0;
    size_t n = std::min(l.size(), r.size());
    // linear resample to 44.1 kHz, carrying the fractional phase between sectors
    for (; st.phase < (double)n; st.phase += step) {
        size_t i = (size_t)st.phase;
        double f = st.phase - (double)i;
        int16_t l0 = i == 0 ? st.last[0] : l[i - 1], r0 = i == 0 ? st.last[1] : r[i - 1];
        out44.push_back((int16_t)(l0 + (l[i] - l0) * f));
        out44.push_back((int16_t)(r0 + (r[i] - r0) * f));
    }
    st.phase -= (double)n;
    if (n) { st.last[0] = l[n - 1]; st.last[1] = r[n - 1]; }
}

// ---- video ---------------------------------------------------------------
bool decode_video_frame(const std::vector<uint8_t>& bits, int w, int h, std::vector<uint8_t>& rgb) {
    RecompFunc vlc = dispatch_lookup(VLC_DECODE, nullptr);
    if (!vlc) return false;
    for (size_t i = 0; i < bits.size(); i++) mem_w8(BUF_IN + (uint32_t)i, bits[i]);
    CPU* c = &g_cpu;
    CPU saved = *c;
    c->r[4] = BUF_IN;
    c->r[5] = BUF_OUT;
    c->r[29] = 0x801EFF00;
    c->r[31] = 0;
    uint64_t ev = saved.next_event;
    c->next_event = ~0ull;                       // no interrupts inside the decoder
    vlc(c);
    // The movie runs outside the game's timeline: discard the decoder's
    // cycles so no VBlank backlog builds up for the game.
    *c = saved;
    c->next_event = ev;
    uint32_t hdr = mem_r32(BUF_OUT);
    size_t words = 1 + (hdr & 0xFFFF);
    if ((hdr >> 16) != 0x3800 || words > 0x10000) return false;
    std::vector<uint32_t> rle(words);
    for (size_t i = 0; i < words; i++) rle[i] = mem_r32(BUF_OUT + 4 * (uint32_t)i);
    std::vector<uint8_t> mb = mdec_decode_frame(rle.data(), words);
    int mbw = (w + 15) / 16, mbh = (h + 15) / 16;
    rgb.assign((size_t)mbw * 16 * mbh * 16 * 3, 0);
    // STR macroblocks run top-to-bottom, then left-to-right.
    size_t k = 0;
    for (int mx = 0; mx < mbw; mx++)
        for (int my = 0; my < mbh; my++, k++) {
            if ((k + 1) * 768 > mb.size()) return true;
            for (int py = 0; py < 16; py++)
                memcpy(&rgb[(((size_t)my * 16 + py) * mbw * 16 + (size_t)mx * 16) * 3], &mb[k * 768 + py * 48], 48);
        }
    return true;
}

void show_frame(const std::vector<uint8_t>& rgb, int w, int h) {
    // 24-bit image centred in a 320x240 display at VRAM (0,0).
    const int dw = 320, dh = 240;
    int stride = (w + 15) / 16 * 16;
    std::vector<uint16_t> vram((size_t)dw * 3 / 2 * dh, 0);
    int x0 = std::max(0, (dw - w) / 2), y0 = std::max(0, (dh - h) / 2);
    uint8_t* bytes = (uint8_t*)vram.data();
    for (int y = 0; y < std::min(h, dh); y++)
        for (int x = 0; x < std::min(w, dw); x++)
            memcpy(bytes + ((size_t)(y0 + y) * dw + x0 + x) * 3, &rgb[((size_t)y * stride + x) * 3], 3);
    g_renderer->vram_write(0, 0, dw * 3 / 2, dh, vram.data(), false, false);
}

bool skip_pressed() {
    uint8_t pad[34];
    int len = 0;
    host_pad_read(0, pad, sizeof pad, &len);
    if (len < 4 || pad[0] != 0) return false;
    uint16_t b = (uint16_t)(pad[2] | (pad[3] << 8));
    if (!(b & (1u << 3))) return true;                       // Start
    if (pad[1] == 0x41 && !(b & (1u << 14))) return true;    // Cross
    if (pad[1] == 0x23 && len >= 6 && pad[5] > 0xC0) return true;   // NeGcon I
    return false;
}

}  // namespace

void fmv_play(const std::string& file) {
    uint32_t lba, size;
    if (!iso_find(file, &lba, &size)) { rt_log(LOG_MDEC, "fmv: %s not found", file.c_str()); return; }
    mdec_set_default_tables();
    uint32_t nsect = (size + 2047) / 2048;
    rt_log(LOG_MDEC, "fmv: playing %s (%u sectors)", file.c_str(), nsect);

    std::vector<uint8_t> bits, rgb;
    int cur_frame = -1, fw = 320, fh = 240;
    bool have_frame = false;
    XaState xa;
    std::deque<int16_t> audio;
    int xa_file = -1, xa_chan = -1;
    double vblanks_due = 0;
    uint64_t vblanks_done = 0;
    const double vblank_hz = (double)CPU_HZ / (double)CYCLES_PER_FRAME;
    uint8_t raw[2352];
    bool released = !skip_pressed(), skipped = false;

    for (uint32_t s = 0; s < nsect && !skipped; s++) {
        if (!g_disc.read_sector(lba + s, raw)) break;
        uint8_t sub = raw[18];
        if ((sub & 0x04) && (sub & 0x20)) {                  // XA audio (form 2)
            if (xa_file < 0) { xa_file = raw[16]; xa_chan = raw[17]; }
            if (raw[16] == xa_file && raw[17] == xa_chan) xa_decode(raw, xa, audio);
        } else {
            const uint8_t* d = raw + 24;
            uint16_t magic, type, chunk, nch, w, h;
            memcpy(&magic, d, 2); memcpy(&type, d + 2, 2); memcpy(&chunk, d + 4, 2); memcpy(&nch, d + 6, 2);
            uint32_t frame;
            memcpy(&frame, d + 8, 4); memcpy(&w, d + 16, 2); memcpy(&h, d + 18, 2);
            if (magic == 0x0160 && type == 0x8001) {
                if ((int)frame != cur_frame) { bits.clear(); cur_frame = (int)frame; }
                bits.resize((size_t)(chunk + 1) * 2016, 0);
                memcpy(&bits[(size_t)chunk * 2016], d + 32, 2016);
                if (chunk + 1 == nch) {
                    fw = w; fh = h;
                    static const char* dbg = getenv("DD2_FMV_DEBUG");   // "novram" / "nodecode"
                    bool dec = !(dbg && dbg[2] == 'd');
                    if (dec && decode_video_frame(bits, w, h, rgb)) {
                        if (!(dbg && dbg[2] == 'v')) show_frame(rgb, fw, fh);
                        have_frame = true;
                    }
                    else LOG(LOG_MDEC, "fmv: frame %u failed to decode", frame);
                }
            }
        }
        // Double-speed drive: 150 sectors per second.
        vblanks_due += vblank_hz / 150.0;
        while ((double)vblanks_done + 1 <= vblanks_due) {
            vblanks_done++;
            DisplayInfo di{0, 0, 320, 240, true, have_frame, false};
            g_last_display = di;
            g_renderer->present(di);
            size_t want = (size_t)(44100.0 / vblank_hz) * 2;
            std::vector<int16_t> chunk_out(want, 0);
            for (size_t i = 0; i < want && !audio.empty(); i++) { chunk_out[i] = audio.front(); audio.pop_front(); }
            host_audio_push(chunk_out.data(), (int)(want / 2));
            host_frame(true);
            if (host_quit_requested()) exit(0);
            bool p = skip_pressed();
            if (p && released) { skipped = true; break; }
            if (!p) released = true;
        }
    }
    rt_log(LOG_MDEC, "fmv: %s %s after %llu vblanks", file.c_str(), skipped ? "skipped" : "finished",
           (unsigned long long)vblanks_done);
}
